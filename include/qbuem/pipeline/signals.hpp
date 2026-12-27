#pragma once

/**
 * @file qbuem/pipeline/signals.hpp
 * @brief Signals that come at rates of their own: what belongs to the same moment, what has fallen silent, and all of it once more.
 * @ingroup qbuem_pipeline
 *
 * | | does |
 * |-|------|
 * | stream_align(), Align | for each value of one signal, those of the others at the same time |
 * | SignalWatch | tells when a signal is silent for too long, and when it is back |
 * | Replay | gives a recording at the pace at which it was made, faster, or at once |
 *
 * Every value carries the time at which it was measured, see `Timed`. `Align` goes by these times only and never looks at a
 * clock: the same values in the same order give the same result, live, in a test and from a recording.
 */

#include <qbuem/common.hpp>
#include <qbuem/core/cancel.hpp>
#include <qbuem/core/task.hpp>
#include <qbuem/core/time_source.hpp>
#include <qbuem/pipeline/stream.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <tuple>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace qbuem {

/** @brief A value, and when it was measured. Can go through shared memory and into files if `T` can. */
template <typename T>
struct Timed {
  /// When it was measured.
  std::chrono::steady_clock::time_point at;
  /// What was measured.
  T value;
};

// ─── What belongs together ────────────────────────────────────────────────────

/** @brief Which value of a signal belongs to a moment. */
enum class Pick : uint8_t {
  Nearest, ///< The one closest in time, before or after.
  Before,  ///< The last one that was known then. For what stays as it is until the next value: a switch, a mode.
  Between  ///< Computed from the one before and the one after. For types that cannot do that, see `Interpolates`: Nearest.
};

/** @brief Numbers with a point, and types with `T interpolate(const T &a, const T &b, double part)` beside them; part 0 is a, 1 is b. */
template <typename T>
concept Interpolates = std::floating_point<T> || requires(const T &a, const T &b) {
  { interpolate(a, b, 0.5) } -> std::convertible_to<T>;
};

/// Settings of an Align.
struct AlignOptions {
  /// Which value of the others belongs to a value of the lead.
  Pick pick = Pick::Nearest;
  /** @brief A value that is further away than this does not belong to the moment: that signal is missing there. */
  std::chrono::nanoseconds most_apart = std::chrono::milliseconds(50);
  /**
   * @brief How long to wait for a signal that has not got that far yet, in the time of the values.
   *
   * So a value may come so much later than one of another signal that was measured at the same time. A signal that is silent for longer
   * is not waited for any more until it is back. `kNoLimit`: always wait, until its stream ends. That is for recordings which are read
   * faster than they were made, where one stream may run far ahead of another.
   */
  std::chrono::nanoseconds most_wait = std::chrono::milliseconds(100);
  /**
   * @brief For signals whose own values do not come in the order of their times: so much older than one that has come already may
   *        the next one be.
   *
   * The nearest value is then really the nearest, for which every moment waits so much longer. With 0 a value that comes after a newer
   * one is used only for the moments that have not been given yet.
   */
  std::chrono::nanoseconds out_of_order{0};
  /// For `most_apart`: any distance.
  static constexpr std::chrono::nanoseconds kNoLimit = std::chrono::nanoseconds::max();
};

/** @brief One moment: a value of the leading signal, and what the others were then. */
template <typename Lead, typename... Others>
struct Aligned {
  /// The time of `lead`.
  std::chrono::steady_clock::time_point at;
  /// The value that the others were chosen for.
  Lead lead;
  /** @brief With the time of each, so its age is `at - other<0>()->at`. With Pick::Between that is `at`. */
  std::tuple<std::optional<Timed<Others>>...> others;

  /** @brief The other signal with that number, from 0. Nothing if it had no value near that moment. */
  template <std::size_t I>
  [[nodiscard]] const auto &other() const noexcept {
    return std::get<I>(others);
  }
  /** @brief Is none missing? */
  [[nodiscard]] bool is_complete() const noexcept {
    return std::apply([](const auto &...o) { return (o.has_value() && ...); }, others);
  }
};

namespace detail {

using SignalTime = std::chrono::steady_clock::time_point;

/// a - b, without an overflow for times that somebody has made up.
[[nodiscard]] constexpr std::chrono::nanoseconds time_between(SignalTime a, SignalTime b) noexcept {
  int64_t d = 0;
  const auto x = std::chrono::nanoseconds(a.time_since_epoch()).count();
  const auto y = std::chrono::nanoseconds(b.time_since_epoch()).count();
  if (__builtin_sub_overflow(x, y, &d)) return x < y ? std::chrono::nanoseconds::min() : std::chrono::nanoseconds::max();
  return std::chrono::nanoseconds(d);
}

/// Values in the order of their times. Grows until it is large enough, and takes no memory after that.
template <typename T>
class History {
public:
  [[nodiscard]] std::size_t size() const noexcept { return all_.size() - first_; }
  [[nodiscard]] bool empty() const noexcept { return size() == 0; }
  [[nodiscard]] Timed<T> &operator[](std::size_t i) noexcept { return all_[first_ + i]; }
  [[nodiscard]] const Timed<T> &operator[](std::size_t i) const noexcept { return all_[first_ + i]; }

  void add(Timed<T> v) {
    if (all_.size() == all_.capacity() && first_ >= all_.size() - first_) {
      all_.erase(all_.begin(), all_.begin() + static_cast<std::ptrdiff_t>(first_));
      first_ = 0;
    }
    all_.push_back(std::move(v));
    // Mostly it belongs there already.
    for (std::size_t i = all_.size() - 1; i > first_ && all_[i].at < all_[i - 1].at; --i) std::swap(all_[i], all_[i - 1]);
  }
  void drop_first() {
    ++first_;
    if (first_ == all_.size()) {
      all_.clear();
      first_ = 0;
    }
  }
  /// The number of the first one that is later than that.
  [[nodiscard]] std::size_t after(SignalTime t) const noexcept {
    const auto begin = all_.begin() + static_cast<std::ptrdiff_t>(first_);
    return static_cast<std::size_t>(std::upper_bound(begin, all_.end(), t, [](SignalTime x, const Timed<T> &v) { return x < v.at; }) - begin);
  }

private:
  std::vector<Timed<T>> all_;
  std::size_t first_ = 0; ///< Those before are over.
};

template <typename T>
[[nodiscard]] T in_between(const T &a, const T &b, double part) {
  if constexpr (std::floating_point<T>) return static_cast<T>(std::lerp(static_cast<double>(a), static_cast<double>(b), part));
  else return interpolate(a, b, part);
}

} // namespace detail

/**
 * @brief For each value of a leading signal finds those that the others had at the same time.
 *
 * @code
 * Align<Picture, Speed, Position> align({.most_apart = 20ms});
 * align.lead({.at = t0, .value = picture});
 * align.other<0>({.at = t1, .value = speed});
 * while (auto moment = align.take()) judge(*moment);
 * @endcode
 *
 * That is for one thread, or a stage with one worker. For streams there is stream_align(), which does all of it.
 *
 * A moment is given as soon as every other signal has got as far as that, or was waited for long enough: see `AlignOptions::most_wait`.
 * They come in the order of their times. If the values of a signal do not, see `AlignOptions::out_of_order`. What is kept are the values of the last
 * `most_wait`, so memory depends on the rates only; without a limit all since the last moment.
 *
 * All times must be of the same clock. One that is far in the future makes the others look silent.
 */
template <typename Lead, typename... Others>
class Align {
  static_assert(sizeof...(Others) > 0, "a signal alone needs no Align");
  using Time = detail::SignalTime;

public:
  /// What it gives.
  using Moment = Aligned<Lead, Others...>;

  /// Nothing has arrived yet.
  explicit Align(AlignOptions options = {}) : options_(options) {}

  /** @brief A value of the leading signal. */
  void lead(Timed<Lead> v) {
    if (given_ && v.at < *given_) {
      ++late_;
      return;
    }
    saw(v.at);
    if (!last_lead_ || v.at > *last_lead_) last_lead_ = v.at;
    leads_.add(std::move(v));
  }
  /** @brief A value of the other signal with that number, from 0. */
  template <std::size_t I>
  void other(Timed<std::tuple_element_t<I, std::tuple<Others...>>> v) {
    saw(v.at);
    Side &s = sides_[I];
    if (!s.last || v.at > *s.last) s.last = v.at;
    auto &all = std::get<I>(histories_);
    all.add(std::move(v));
    forget(all);
  }
  /** @brief Nothing more will come from that signal: it is not waited for. */
  template <std::size_t I>
  void other_ended() noexcept {
    sides_[I].ended = true;
  }
  /** @brief Nothing more will come from the leading signal. What waits is given with what there is, unless there is no limit for waiting. */
  void lead_ended() noexcept { lead_ended_ = true; }

  /** @brief The next moment, if there is one that needs no more waiting. */
  [[nodiscard]] std::optional<Moment> take() {
    if (leads_.empty() || !is_ready(leads_[0].at)) return std::nullopt;
    std::optional<Moment> m;
    [&]<std::size_t... I>(std::index_sequence<I...>) {
      const Time at = leads_[0].at;
      std::tuple<std::optional<Timed<Others>>...> others{pick(std::get<I>(histories_), at)...}; // may throw, and then the lead is still there
      m.emplace(Moment{at, std::move(leads_[0].value), std::move(others)});
    }(std::index_sequence_for<Others...>{});
    given_ = m->at;
    leads_.drop_first();
    std::apply([this](auto &...all) { (this->forget(all), ...); }, histories_);
    if (!m->is_complete()) ++incomplete_;
    return m;
  }

  /** @brief How many wait for other signals. */
  [[nodiscard]] std::size_t waiting() const noexcept { return leads_.size(); }
  /** @brief Moments that were given without one of the others. */
  [[nodiscard]] uint64_t incomplete() const noexcept { return incomplete_; }
  /** @brief Values of the leading signal that came when a later one had been given already. They are dropped. */
  [[nodiscard]] uint64_t late() const noexcept { return late_; }

private:
  struct Side {
    std::optional<Time> last;
    bool ended = false;
  };

  void saw(Time at) noexcept {
    if (!now_) begin_ = at;
    now_ = now_ ? std::max(*now_, at) : at;
  }
  [[nodiscard]] bool is_ready(Time at) const noexcept {
    const bool limited = options_.most_wait != AlignOptions::kNoLimit;
    if (limited && (lead_ended_ || detail::time_between(*now_, at) >= options_.most_wait)) return true;
    if (!lead_ended_ && detail::time_between(*last_lead_, at) < options_.out_of_order) return false;
    return [&]<std::size_t... I>(std::index_sequence<I...>) {
      return (((limited && detail::time_between(*now_, sides_[I].last.value_or(begin_)) > options_.most_wait) || has_got_to(at, sides_[I], std::get<I>(histories_))) && ...);
    }(std::index_sequence_for<Others...>{});
  }
  /// Will nothing come from that signal any more that belongs to this moment?
  template <typename T>
  [[nodiscard]] bool has_got_to(Time at, const Side &s, const detail::History<T> &all) const noexcept {
    if (s.ended) return true;
    if (!s.last || *s.last < at) return false;
    if (options_.out_of_order.count() <= 0) return true;
    // Between the moment and the first value after it there may be a nearer one on its way.
    std::chrono::nanoseconds open{0};
    if (options_.pick != Pick::Before)
      if (const std::size_t after = all.after(at); after < all.size()) open = std::min(detail::time_between(all[after].at, at), options_.most_apart);
    return detail::time_between(*s.last, at) - open >= options_.out_of_order;
  }

  template <typename T>
  [[nodiscard]] std::optional<Timed<T>> pick(const detail::History<T> &all, Time at) const {
    const std::size_t after = all.after(at);
    const Timed<T> *const a = after > 0 ? &all[after - 1] : nullptr;
    const Timed<T> *const b = after < all.size() ? &all[after] : nullptr;
    const auto near = [&](const Timed<T> *v) { return v != nullptr && detail::time_between(std::max(v->at, at), std::min(v->at, at)) <= options_.most_apart; };
    const bool has_a = near(a);
    if (options_.pick == Pick::Before) return has_a ? std::optional(*a) : std::nullopt;
    const bool has_b = near(b);
    if (!has_a || !has_b) return has_a ? std::optional(*a) : has_b ? std::optional(*b) : std::nullopt;
    const auto to_a = detail::time_between(at, a->at);
    const auto to_b = detail::time_between(b->at, at);
    if constexpr (Interpolates<T>)
      if (options_.pick == Pick::Between)
        return Timed<T>{at, detail::in_between(a->value, b->value, static_cast<double>(to_a.count()) / static_cast<double>((to_a + to_b).count()))};
    return to_b < to_a ? *b : *a;
  }

  /// Keep what a moment that is still to come may need, and one value before that.
  template <typename T>
  void forget(detail::History<T> &all) {
    const auto is_over = [this](Time at) {
      if (!leads_.empty() && at > leads_[0].at) return false;
      return (given_ && at <= *given_) || (options_.most_wait != AlignOptions::kNoLimit && detail::time_between(*now_, at) >= options_.most_wait);
    };
    while (all.size() > 1 && is_over(all[1].at)) all.drop_first();
  }

  AlignOptions options_;
  detail::History<Lead> leads_;
  std::tuple<detail::History<Others>...> histories_;
  std::array<Side, sizeof...(Others)> sides_{};
  Time begin_{};
  std::optional<Time> now_;   ///< The latest time that any value had.
  std::optional<Time> last_lead_;
  std::optional<Time> given_; ///< Of the last moment.
  bool lead_ended_ = false;
  uint64_t incomplete_ = 0;
  uint64_t late_ = 0;
};

/**
 * @brief A moment for each value of `lead`, with what the other signals were then. Ends with `lead`.
 *
 * @code
 * auto moments = stream_align({.pick = Pick::Between}, std::move(pictures), std::move(speed), std::move(position));
 * while (auto m = co_await moments.next()) {
 *   if (const auto &speed = m->other<0>()) drive(m->lead, speed->value);
 *   else slow_down();                                    // no speed within `most_apart`
 * }
 * @endcode
 *
 * Each signal is a Stream<Timed<T>> with a type of its own. Who reads slowly holds up all of them, like in any stream. See `Align`.
 */
template <typename Lead, typename... Others>
[[nodiscard]] Stream<Aligned<Lead, Others...>> stream_align(AlignOptions options, Stream<Timed<Lead>> lead, Stream<Timed<Others>>... others) {
  struct Ended {
    std::size_t who;
  };
  // Into one channel, so that one coroutine sees them in the order in which they come.
  using Any = std::variant<Ended, Timed<Lead>, Timed<Others>...>;
  auto [all, channel] = make_stream<Any>();
  const auto forward = [&]<std::size_t I, typename T>(std::integral_constant<std::size_t, I> /*who*/, Stream<T> from) {
    detail::start_here([](Stream<T> in, std::shared_ptr<AsyncChannel<Any>> to) -> Task<void> {
      try {
        while (auto v = co_await in.next())
          if (!co_await to->send(Any(std::in_place_index<I + 1>, std::move(*v)))) co_return;
      } catch (...) { // over, and the others must not wait for it
        detail::report_exception();
      }
      (void)co_await to->send(Any(Ended{I}));
    }(std::move(from), channel));
  };
  forward(std::integral_constant<std::size_t, 0>{}, std::move(lead));
  [&]<std::size_t... I>(std::index_sequence<I...>) {
    (forward(std::integral_constant<std::size_t, I + 1>{}, std::move(others)), ...);
  }(std::index_sequence_for<Others...>{});

  using Moment = Aligned<Lead, Others...>;
  return detail::transformed<Moment>(std::move(all), [align = Align<Lead, Others...>(options)](Stream<Any> &in, AsyncChannel<Moment> &out) mutable -> Task<void> {
    bool ended = false;
    while (!ended || align.waiting() > 0) {
      auto next = co_await in.next();
      if (!next) co_return;
      [&]<std::size_t... I>(std::index_sequence<I...>) {
        const auto other = [&]<std::size_t N>(std::integral_constant<std::size_t, N> /*who*/) {
          if (next->index() == N + 2) align.template other<N>(std::move(std::get<N + 2>(*next)));
          else if (const auto *e = std::get_if<0>(&*next); e != nullptr && e->who == N + 1) align.template other_ended<N>();
        };
        (other(std::integral_constant<std::size_t, I>{}), ...);
      }(std::index_sequence_for<Others...>{});
      if (next->index() == 1) align.lead(std::move(std::get<1>(*next)));
      if (const auto *e = std::get_if<0>(&*next); e != nullptr && e->who == 0) {
        align.lead_ended();
        ended = true;
      }
      while (auto m = align.take())
        if (!co_await out.send(std::move(*m))) co_return;
    }
  });
}

// ─── Is it still there? ───────────────────────────────────────────────────────

/// Settings of a SignalWatch.
struct SignalWatchOptions {
  std::shared_ptr<TimeSource> time{}; ///< Null: system_time().
  /** @brief The silence before the first value counts from here. Nothing: from now. For a recording, the time at which it begins. */
  std::optional<std::chrono::steady_clock::time_point> begin{};
};

/**
 * @brief Notices when a signal is silent for longer than it should be, and when it is back.
 *
 * @code
 * SignalWatch watch({20ms, 200ms, 1s}, [&](const SignalWatch::Change &c) {       // a limit for each
 *   println("signal {} {}", c.signal, c.lost ? "lost" : "is back");
 * });
 * threads.spawn(watch.run(stop));                 // looks when a limit is over, and sleeps meanwhile
 * watch.seen(kGps, sample.at);                    // for each value, from any thread
 * @endcode
 *
 * The function is told once for each change, in turn: lost, back, lost. When it is lost it is called by run(), when it is back by seen(),
 * and never twice at the same time. It must not call the watch itself. A signal that never comes is lost after its limit, too.
 *
 * With a recording do not use run() but call look() with the time of the values, and set SignalWatchOptions::begin.
 */
class SignalWatch {
public:
  /// Of steady_clock, or of the clock in the options.
  using TimePoint = std::chrono::steady_clock::time_point;
  /// Something that look() has found.
  struct Change {
    /// Its number, as watch() has given it.
    std::size_t signal;
    /// It has been lost; otherwise it is back.
    bool lost;
    TimePoint last; ///< When it was last seen: before the silence, or now that it is back.
  };
  /// Gets each change.
  using Told = std::function<void(const Change &)>;

  /** @param limits For each signal, how long it may be silent. */
  SignalWatch(const std::vector<std::chrono::nanoseconds> &limits, Told told, SignalWatchOptions options = {})
      : time_(options.time ? std::move(options.time) : system_time()), told_(std::move(told)), all_(limits.size()) {
    const auto begin = to_number(options.begin ? *options.begin : time_->now());
    for (std::size_t i = 0; i < limits.size(); ++i) {
      all_[i].limit = std::max<int64_t>(limits[i].count(), 1);
      all_[i].last.store(begin, std::memory_order_relaxed);
    }
  }
  SignalWatch(const SignalWatch &) = delete;
  SignalWatch &operator=(const SignalWatch &) = delete;
  ~SignalWatch() = default;

  /** @brief There is a value of that signal, measured then. An older one than the last changes nothing. */
  void seen(std::size_t signal, TimePoint at) {
    One &s = all_.at(signal);
    const int64_t t = to_number(at);
    int64_t last = s.last.load(std::memory_order_relaxed);
    while (last < t && !s.last.compare_exchange_weak(last, t)) {}
    if (last >= t) return;
    // Either this sees that it is lost, or look() sees the new time.
    if (s.lost.load()) [[unlikely]] back(signal);
  }
  /** @brief The same, for now. */
  void seen(std::size_t signal) { seen(signal, time_->now()); }

  /** @brief Tell what is lost at that time. */
  void look(TimePoint now) {
    const int64_t t = to_number(now);
    for (std::size_t i = 0; i < all_.size(); ++i) {
      One &s = all_[i];
      if (s.lost.load(std::memory_order_relaxed) || !is_over(s, s.last.load(), t)) continue;
      const std::scoped_lock lock(mutex_);
      if (s.lost.exchange(true)) continue;
      const int64_t last = s.last.load(); // once more: seen() may just have come, and not have seen that it is lost
      if (!is_over(s, last, t)) s.lost.store(false);
      else tell({.signal = i, .lost = true, .last = to_time(last)});
    }
  }

  /** @brief look() whenever a limit may be over, until `stop`. The watch has to outlive it. */
  Task<void> run(std::stop_token stop) {
    while (!stop.stop_requested()) {
      const TimePoint now = time_->now();
      look(now);
      // One that is lost cannot be lost again before it is back, and then its whole limit is left.
      int64_t next = std::numeric_limits<int64_t>::max();
      for (const One &s : all_) {
        const int64_t from = s.lost.load() ? to_number(now) : s.last.load();
        next = std::min(next, from > std::numeric_limits<int64_t>::max() - s.limit - 1 ? next : from + s.limit + 1);
      }
      if (next == std::numeric_limits<int64_t>::max()) next = to_number(now) + std::chrono::nanoseconds(std::chrono::seconds(1)).count();
      bool no_memory = false;
      try {
        if (!co_await with_stop(time_->sleep_until(to_time(next)), stop)) co_return;
      } catch (const std::bad_alloc &) { // nobody else would notice that a signal is lost
        no_memory = true;
      }
      if (no_memory) co_await sleep(1);
    }
  }

  /** @brief Is that signal lost at the moment? */
  [[nodiscard]] bool is_lost(std::size_t signal) const { return all_.at(signal).lost.load(); }
  /** @brief How many are. */
  [[nodiscard]] std::size_t lost() const noexcept {
    return static_cast<std::size_t>(std::ranges::count_if(all_, [](const One &s) { return s.lost.load(); }));
  }

private:
  struct alignas(64) One { // each has a thread of its own that writes
    std::atomic<int64_t> last{0};
    std::atomic<bool> lost{false};
    int64_t limit = 1;
  };
  static int64_t to_number(TimePoint t) noexcept { return std::chrono::nanoseconds(t.time_since_epoch()).count(); }
  static TimePoint to_time(int64_t n) noexcept { return TimePoint(std::chrono::duration_cast<TimePoint::duration>(std::chrono::nanoseconds(n))); }
  static bool is_over(const One &s, int64_t last, int64_t now) noexcept { return detail::time_between(to_time(now), to_time(last)).count() > s.limit; }

  void tell(const Change &c) const noexcept { (void)detail::guarded([&] { told_(c); }); }
  void back(std::size_t signal) {
    One &s = all_[signal];
    const std::scoped_lock lock(mutex_); // so that this comes after `lost` has been told
    if (s.lost.exchange(false)) tell({.signal = signal, .lost = false, .last = to_time(s.last.load())});
  }

  std::shared_ptr<TimeSource> time_;
  Told told_;
  std::vector<One> all_;
  std::mutex mutex_; ///< Of the changes.
};

// ─── Once more ────────────────────────────────────────────────────────────────

/// Settings of a Replay.
struct ReplayOptions {
  double speed = 1; ///< 2: twice as fast. 0 or less: without waiting.
  /** @brief A longer pause in the recording is made so short. */
  std::chrono::nanoseconds most_pause = std::chrono::nanoseconds::max();
  std::shared_ptr<TimeSource> time{}; ///< Null: system_time().
};

namespace detail {
/// What `co_await a` gives.
template <typename A>
struct GivenBy {
  using type = decltype(std::declval<A &>().await_resume());
};
template <typename A>
  requires requires(A a) { std::move(a).operator co_await(); }
struct GivenBy<A> {
  using type = decltype(std::declval<A>().operator co_await().await_resume());
};
} // namespace detail

/**
 * @brief A source of a pipeline that gives the items of another one at the pace at which they were recorded.
 *
 * @code
 * // recorded with .with_sink(FileSink<Timed<Speed>>("speed.bin"))
 * auto again = PipelineBuilder<Timed<Speed>>{}
 *                  .with_source(Replay(FileSource<Timed<Speed>>("speed.bin"), [](const Timed<Speed> &s) { return s.at; }, {.speed = 10}))
 *                  .add(judge).build();
 * @endcode
 *
 * Between two items it waits as long as there was between their times, divided by `speed`. What the pipeline takes for its work does
 * not add up: each item is due at a time that counts from the first one. The times in the items stay as they were recorded.
 *
 * @tparam Source What `PipelineBuilder::with_source()` takes.
 * @tparam TimeFn `(const T &)` gives a time point, or a duration since any beginning.
 */
template <typename Source, typename TimeFn>
class Replay {
  using Item = std::remove_cvref_t<typename detail::GivenBy<std::remove_cvref_t<decltype(std::declval<Source &>().next())>>::type>;

public:
  /// @param source A source for with_source().
  /// @param time_of When a value was taken: `time_of(const T &)`.
  Replay(Source source, TimeFn time_of, ReplayOptions options = {})
      : source_(std::move(source)), time_of_(std::move(time_of)), options_(std::move(options)) {
    if (!options_.time) options_.time = system_time();
  }

  /// Starts the source. The pipeline calls it.
  Result<void> init() {
    before_.reset();
    return source_.init();
  }
  /** @brief The next item, when its time has come. */
  Step<Item> next() {
    auto &&item = source_.next();
    if constexpr (requires { item.await_ready(); item.await_resume(); }) {
      if (item.await_ready()) {
        Item i = item.await_resume();
        const auto at = due(i);
        if (!at || *at <= options_.time->now()) return i;
        return wait(std::move(i), *at);
      }
    }
    return [](Replay *self, std::remove_cvref_t<decltype(item)> from) -> Task<Item> {
      Item i = co_await std::move(from);
      if (const auto at = self->due(i)) (void)co_await with_stop(self->options_.time->sleep_until(*at), self->closing_.get_token());
      co_return i;
    }(this, std::forward<decltype(item)>(item));
  }
  /** @brief Wait no longer. */
  void close() {
    closing_.request_stop();
    if constexpr (requires(Source &s) { s.close(); }) source_.close();
  }

private:
  using TimePoint = TimeSource::TimePoint;

  Task<Item> wait(Item item, TimePoint until) {
    (void)co_await with_stop(options_.time->sleep_until(until), closing_.get_token());
    co_return item;
  }
  /// Nothing: at once.
  std::optional<TimePoint> due(const Item &item) {
    if (!item || !(options_.speed > 0)) return std::nullopt;
    const auto recorded = [&] {
      const auto t = [&] {
        if constexpr (std::is_pointer_v<std::remove_cvref_t<decltype(*item)>>) {
          return *item != nullptr ? std::optional(time_of_(std::as_const(**item))) : std::nullopt;
        } else {
          return std::optional(time_of_(std::as_const(*item)));
        }
      }();
      if constexpr (requires { t->time_since_epoch(); }) {
        return t ? std::optional(std::chrono::nanoseconds(t->time_since_epoch())) : std::nullopt;
      } else {
        return t ? std::optional(std::chrono::nanoseconds(*t)) : std::nullopt;
      }
    }();
    if (!recorded) return std::nullopt; // the end
    if (!before_) {
      due_ = options_.time->now();
    } else {
      const auto pause = std::clamp(*recorded - *before_, std::chrono::nanoseconds(0), options_.most_pause);
      const double scaled = static_cast<double>(pause.count()) / options_.speed;
      constexpr double kYears = 3e18; // about a hundred: not more than a time point can hold
      due_ += std::chrono::duration_cast<TimePoint::duration>(std::chrono::nanoseconds(static_cast<int64_t>(std::min(scaled, kYears))));
    }
    before_ = before_ ? std::max(*before_, *recorded) : *recorded;
    return due_;
  }

  Source source_;
  TimeFn time_of_;
  ReplayOptions options_;
  std::stop_source closing_;
  std::optional<std::chrono::nanoseconds> before_; ///< The time of the last item.
  TimePoint due_{};
};

} // namespace qbuem
