#pragma once

/**
 * @file qbuem/pipeline/windowed_action.hpp
 * @brief A stage that groups items by time and key, and gives one result per window and key.
 * @defgroup qbuem_windowed_action WindowedAction
 * @ingroup qbuem_pipeline
 *
 * - Tumbling: windows of `size` that follow each other.
 * - Sliding: windows of `size` that begin every `step`; an item belongs to several.
 * - Session: per key, until nothing has come for `gap`.
 *
 * An item belongs to the time in its context's `EventTime`, or to the time it arrives if it has
 * none. The watermark is the latest event time seen so far; without event times it is the clock.
 * Windows that ended before it are given out, looking once per `size` (`step`, half a `gap`).
 * An item that comes later than that opens its window again, which gives a second result.
 *
 * drain() gives out all windows.
 * @{
 */

#include <qbuem/pipeline/stage.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <unordered_map>
#include <utility>
#include <vector>

namespace qbuem {

using std::chrono::milliseconds;
using std::chrono::system_clock;

/// All events up to `ts` have arrived.
struct Watermark {
  /// The time.
  system_clock::time_point ts;
};

/// Tumbling: one after the other. Sliding: they overlap. Session: as long as items follow each other closely.
enum class WindowType { Tumbling, Sliding, Session };

/// From `start` up to but not including `end`.
struct WindowDesc {
  /// Its beginning.
  system_clock::time_point start;
  system_clock::time_point end;
  bool operator==(const WindowDesc &) const = default;
};

namespace detail {
/// The latest multiple of `step` that is not after `t`.
inline system_clock::time_point floor_to(system_clock::time_point t, milliseconds step) {
  const auto ms = std::chrono::floor<milliseconds>(t.time_since_epoch()).count();
  const auto n = std::max<int64_t>(step.count(), 1);
  return system_clock::time_point(milliseconds(ms - ((ms % n) + n) % n));
}
} // namespace detail

/// Windows of the same size, one after the other.
struct TumblingWindow {
  /// Of each.
  milliseconds size;

  /// The one that a time belongs to.
  [[nodiscard]] WindowDesc window_for(system_clock::time_point event_time) const {
    const auto start = detail::floor_to(event_time, size);
    return {start, start + size};
  }
  /// How often to look whether one is over.
  [[nodiscard]] milliseconds tick_interval() const { return size; }
};

/// Windows of the same size that begin at regular intervals.
struct SlidingWindow {
  /// Of each.
  milliseconds size;
  /// From the beginning of one to that of the next.
  milliseconds step;

  /// Earliest first.
  [[nodiscard]] std::vector<WindowDesc> windows_for(system_clock::time_point event_time) const {
    std::vector<WindowDesc> result;
    for (auto start = detail::floor_to(event_time, step); start + size > event_time; start -= step)
      result.push_back({start, start + size});
    std::ranges::reverse(result);
    return result;
  }
  /// How often to look whether one is over.
  [[nodiscard]] milliseconds tick_interval() const { return step; }
};

/// Windows that end when nothing has come for a while.
struct SessionWindow {
  /// How long that is.
  milliseconds gap;
  /// How often to look whether one is over.
  [[nodiscard]] milliseconds tick_interval() const { return std::max(gap / 2, milliseconds{1}); }
};

/// Settings of a WindowedAction.
template <typename T, typename Key, typename Acc, typename Out>
struct WindowedActionConfig {
  /// What kind of windows.
  WindowType type = WindowType::Tumbling;
  milliseconds size{1000}; ///< Tumbling and sliding. At least 1 ms, like the others.
  milliseconds step{500};  ///< Sliding.
  milliseconds gap{5000};  ///< Session.
  std::function<Key(const T &)> key_fn; ///< Each key has windows of its own.
  std::function<void(Acc &, const T &)> acc_fn;                      ///< Add an item.
  std::function<Out(Key, Acc, system_clock::time_point)> emit_fn; ///< The result; the time is the window's start.
  Acc init_acc{}; ///< What each window begins with.
  size_t channel_cap = 256; ///< Items that the input has room for.
  /**
   * @brief For tests, see ManualClock. Null: the real time.
   *
   * Items without an event time belong to its time then, counted from its own beginning and not from 1970.
   */
  std::shared_ptr<TimeSource> time{};
};

/// What a WindowedAction shares with its worker.
template <typename T, typename Key, typename Acc, typename Out>
struct WindowedActionState : detail::StageState<T, Out> {
  /// The settings.
  WindowedActionConfig<T, Key, Acc, Out> cfg;
  std::atomic<int64_t> watermark{INT64_MIN}; ///< Of advance_watermark(), as a system_clock count.
};

/// One worker does all the work, so the functions need no locks.
template <typename T, typename Key, typename Acc, typename Out>
class WindowedAction
    : public detail::StageHandle<WindowedActionState<T, Key, Acc, Out>, T, Out> {
  using State = WindowedActionState<T, Key, Acc, Out>;
  using Handle = detail::StageHandle<State, T, Out>;
  using Time = system_clock::time_point;

public:
  /// See the settings.
  using KeyFn = std::function<Key(const T &)>;
  /// See the settings.
  using AccFn = std::function<void(Acc &, const T &)>;
  /// See the settings.
  using EmitFn = std::function<Out(Key, Acc, Time)>;
  /// Its settings.
  using Config = WindowedActionConfig<T, Key, Acc, Out>;

  /// Does nothing before start().
  explicit WindowedAction(Config cfg) : Handle(std::make_shared<State>()) {
    State &st = *this->state_;
    st.cfg = std::move(cfg);
    for (milliseconds *ms : {&st.cfg.size, &st.cfg.step, &st.cfg.gap}) *ms = std::max(*ms, milliseconds{1});
    st.in = std::make_shared<AsyncChannel<ContextualItem<T>>>(st.cfg.channel_cap);
  }

  /// Begin.
  /// @param out Gets the results; null: nobody does.
  void start(Dispatcher &dispatcher, std::shared_ptr<AsyncChannel<ContextualItem<Out>>> out = nullptr) {
    this->state_->out = std::move(out);
    this->state_->enter();
    dispatcher.spawn(run(this->state_));
  }

  /// For event times: nothing earlier will come. Has no effect if it is not later than what is known.
  void advance_watermark(Watermark wm) {
    const int64_t to = wm.ts.time_since_epoch().count();
    int64_t now = this->state_->watermark.load(std::memory_order_relaxed);
    while (now < to && !this->state_->watermark.compare_exchange_weak(now, to, std::memory_order_relaxed)) {}
  }

private:
  struct Window {
    WindowDesc desc;
    std::unordered_map<Key, Acc> values;
  };

  class Windows {
  public:
    explicit Windows(const Config &c) : cfg(c) {}

    void add(const T &item, Time at) {
      const Key key = cfg.key_fn(item);
      switch (cfg.type) {
      case WindowType::Tumbling: add_to(at_window(TumblingWindow{cfg.size}.window_for(at)), key, item); break;
      case WindowType::Sliding:
        for (auto start = detail::floor_to(at, cfg.step); start + cfg.size > at; start -= cfg.step)
          add_to(at_window({start, start + cfg.size}), key, item);
        break;
      case WindowType::Session: add_to(session(key, at), key, item); break;
      }
    }

    [[nodiscard]] bool empty() const noexcept { return open.empty(); }

    /// Those that ended at or before `t`, the earliest first.
    std::vector<Window> take_until(Time t) {
      const auto done = std::ranges::stable_partition(open, [&](const Window &w) { return w.desc.end > t; });
      std::vector<Window> out(std::make_move_iterator(done.begin()), std::make_move_iterator(done.end()));
      open.erase(done.begin(), done.end());
      std::ranges::stable_sort(out, {}, [](const Window &w) { return w.desc.start; });
      return out;
    }

  private:
    void add_to(Window &w, const Key &key, const T &item) {
      cfg.acc_fn(w.values.try_emplace(key, cfg.init_acc).first->second, item);
    }

    Window &at_window(const WindowDesc &desc) {
      // The latest are at the end, and nearly always meant.
      for (auto w = open.rbegin(); w != open.rend(); ++w)
        if (w->desc == desc) return *w;
      return open.emplace_back(Window{desc, {}});
    }

    /// An item that would connect two sessions is added to one; they are not joined.
    Window &session(const Key &key, Time at) {
      for (auto w = open.rbegin(); w != open.rend(); ++w) {
        if (at > w->desc.end || at + cfg.gap < w->desc.start || !w->values.contains(key)) continue;
        w->desc.start = std::min(w->desc.start, at);
        w->desc.end = std::max(w->desc.end, at + cfg.gap);
        return *w;
      }
      return open.emplace_back(Window{{at, at + cfg.gap}, {}});
    }

    const Config &cfg;
    std::vector<Window> open;
  };

  static Task<void> emit(State &st, std::vector<Window> done) {
    if (!st.out) co_return;
    for (Window &w : done)
      for (auto &[key, acc] : w.values)
        (void)co_await st.out->send(ContextualItem<Out>{st.cfg.emit_fn(key, std::move(acc), w.desc.start), {}});
  }

  static Task<void> run(std::shared_ptr<State> st) {
    const Config &cfg = st->cfg;
    const auto clock = [&cfg] { return cfg.time ? cfg.time->now() : std::chrono::steady_clock::now(); };
    const auto today = [&cfg] {
      return cfg.time ? Time(std::chrono::duration_cast<Time::duration>(cfg.time->now().time_since_epoch())) : system_clock::now();
    };
    const milliseconds interval = cfg.type == WindowType::Tumbling  ? cfg.size
                                  : cfg.type == WindowType::Sliding ? cfg.step
                                                                    : SessionWindow{cfg.gap}.tick_interval();
    Windows windows(cfg);
    Time watermark = Time::min();
    bool by_clock = false; // the last item had no event time
    auto next_look = clock() + interval;
    for (;;) {
      auto item = st->in->receiver_goes_on_too_long() ? std::nullopt : st->in->try_recv(); // what follows lets the others go first
      if (!item) {
        if (windows.empty()) {
          item = co_await st->in->recv();
          next_look = std::max(next_look, clock()); // an item may have waited for nothing long
        } else if (cfg.time) {
          item = co_await detail::recv_until(*st->in, *cfg.time, next_look);
        } else {
          item = co_await st->in->recv_until(next_look);
        }
        if (!item && st->in->is_closed()) {
          item = st->in->try_recv(); // closed at the moment the time was over
          if (!item) break;
        }
      }
      if (st->stop.stop_requested()) break;
      if (item) {
        const auto *event = item->ctx.template get_ptr<EventTime>();
        by_clock = event == nullptr;
        const Time at = by_clock ? today() : event->at;
        windows.add(item->value, at);
        watermark = std::max(watermark, at);
      }
      if (clock() < next_look) continue;
      next_look = clock() + interval;
      if (by_clock) watermark = std::max(watermark, today());
      watermark = std::max(watermark, Time(Time::duration(st->watermark.load(std::memory_order_relaxed))));
      if (auto done = windows.take_until(watermark); !done.empty()) co_await emit(*st, std::move(done));
    }
    if (!st->stop.stop_requested()) co_await emit(*st, windows.take_until(Time::max()));
    st->leave();
  }
};

} // namespace qbuem

/** @} */
