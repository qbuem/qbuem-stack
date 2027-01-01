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

#include <qbuem/core/awaiters.hpp>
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
  ItemErrorFn on_error{}; ///< A function threw: the item, or the result of a key in a window, is lost. The others go on.
  /**
   * @brief For tests, see ManualClock. Null: the real time.
   *
   * Items without an event time belong to its time then, counted from its own beginning and not from 1970.
   */
  std::shared_ptr<TimeSource> time{};
  /// The time of items without an event time, instead of `system_clock::now()` or that of `time`.
  std::function<system_clock::time_point()> wall_clock{};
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
    this->runs_on(dispatcher);
    this->state_->start_workers(dispatcher, 1, [this](size_t) { return run(this->state_); });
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

    /// How many have ended at or before `t`. So often take() gives one of them, the earliest first. Needs no memory.
    size_t ended(Time t) {
      const auto done = std::ranges::stable_partition(open, [&](const Window &w) { return w.desc.end > t; });
      std::ranges::reverse(done);
      std::ranges::stable_sort(done, std::ranges::greater{}, [](const Window &w) { return w.desc.start; });
      return done.size();
    }
    Window take() {
      Window w = std::move(open.back());
      open.pop_back();
      return w;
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

  static std::optional<ContextualItem<Out>> result_of(const Config &cfg, const Window &w, const Key &key, Acc &acc) {
    try {
      return ContextualItem<Out>{cfg.emit_fn(key, std::move(acc), w.desc.start), {}};
    } catch (...) {
      detail::tell(cfg.on_error, detail::error_of(std::current_exception()), {});
      return std::nullopt;
    }
  }

  static Task<void> run(std::shared_ptr<State> st) {
    const Config &cfg = st->cfg;
    const auto clock = [&cfg] { return cfg.time ? cfg.time->now() : std::chrono::steady_clock::now(); };
    const auto today = [&cfg] {
      if (cfg.wall_clock) return cfg.wall_clock();
      return cfg.time ? Time(std::chrono::duration_cast<Time::duration>(cfg.time->now().time_since_epoch())) : system_clock::now();
    };
    const milliseconds interval = cfg.type == WindowType::Tumbling  ? cfg.size
                                  : cfg.type == WindowType::Sliding ? cfg.step
                                                                    : SessionWindow{cfg.gap}.tick_interval();
    Windows windows(cfg);
    Time watermark = Time::min();
    Time last_today = Time::min();
    bool by_clock = false; // the last item had no event time
    bool no_timer = false;
    auto next_look = clock() + interval;
    for (;;) {
      auto item = st->in->receiver_goes_on_too_long() ? std::nullopt : st->in->try_recv(); // what follows lets the others go first
      if (!item) {
        if (windows.empty()) {
          item = co_await st->in->recv();
          next_look = std::max(next_look, clock()); // an item may have waited for nothing long
        } else {
          try {
            if (cfg.time) item = co_await detail::recv_until(*st->in, *cfg.time, next_look);
            else item = co_await st->in->recv_until(next_look);
          } catch (const std::bad_alloc &) { // no timer: look again soon
            no_timer = true;
          }
          if (std::exchange(no_timer, false)) co_await sleep(1);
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
        try {
          windows.add(item->value, at);
        } catch (...) {
          detail::tell(cfg.on_error, detail::error_of(std::current_exception()), item->ctx);
        }
        watermark = std::max(watermark, at);
      }
      if (clock() < next_look) continue;
      next_look = clock() + interval;
      bool is_back = false;
      if (by_clock) {
        // If somebody has set the clock back, windows must not end before their time until it is as late again, and those of
        // before not wait for it. All that is there ends now, and it begins anew.
        const Time now = today();
        is_back = now < last_today && last_today - now > interval;
        watermark = is_back ? Time::max() : std::max(watermark, now);
        last_today = now;
      }
      watermark = std::max(watermark, Time(Time::duration(st->watermark.load(std::memory_order_relaxed))));
      for (size_t n = windows.ended(watermark); n > 0; --n) {
        Window w = windows.take();
        if (!st->out) continue;
        for (auto &[key, acc] : w.values)
          if (auto r = result_of(cfg, w, key, acc)) (void)co_await st->out->send(std::move(*r));
      }
      if (is_back) watermark = last_today;
    }
    for (size_t n = st->stop.stop_requested() || !st->out ? 0 : windows.ended(Time::max()); n > 0; --n) {
      Window w = windows.take();
      for (auto &[key, acc] : w.values)
        if (auto r = result_of(cfg, w, key, acc)) (void)co_await st->out->send(std::move(*r));
    }
    st->leave();
  }
};

} // namespace qbuem

/** @} */
