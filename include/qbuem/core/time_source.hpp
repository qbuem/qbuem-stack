#pragma once

/**
 * @file qbuem/core/time_source.hpp
 * @brief The time as something that a test can move by hand.
 * @ingroup qbuem_core
 *
 * @code
 * auto time = std::make_shared<ManualClock>();
 * SignalWatch watch(3, 200ms, {.time = time});     // whatever takes a TimeSource
 * time->advance(1s);                               // a second has passed, without waiting for it
 * @endcode
 */

#include <qbuem/core/awaiters.hpp>
#include <qbuem/core/task.hpp>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>

namespace qbuem {

/** @brief Tells the time, and waits. */
class TimeSource {
public:
  /// The same clock as `Timed`, timers and channels have.
  using TimePoint = std::chrono::steady_clock::time_point;
  TimeSource() = default;
  TimeSource(const TimeSource &) = delete;
  TimeSource &operator=(const TimeSource &) = delete;
  virtual ~TimeSource() = default;
  /** @brief What time it is here. */
  [[nodiscard]] virtual TimePoint now() const = 0;
  /** @brief Wait until then; not at all if that is over. Needs a reactor in this thread. */
  virtual Step<void> sleep_until(TimePoint t) = 0;
};

namespace detail {
class SystemTime final : public TimeSource {
public:
  [[nodiscard]] TimePoint now() const override { return std::chrono::steady_clock::now(); }
  Step<void> sleep_until(TimePoint t) override {
    const auto left = t - now();
    if (left.count() <= 0) return {};
    return wait(left);
  }

private:
  static Task<void> wait(std::chrono::nanoseconds d) { co_await sleep(d); }
};
} // namespace detail

/** @brief The real time: `std::chrono::steady_clock`, and `sleep()`. */
[[nodiscard]] inline std::shared_ptr<TimeSource> system_time() {
  static const std::shared_ptr<TimeSource> time = std::make_shared<detail::SystemTime>();
  return time;
}

/** @brief For tests: time that passes only when `advance()` is called. From any thread. */
class ManualClock final : public TimeSource {
public:
  [[nodiscard]] TimePoint now() const override { return TimePoint(std::chrono::nanoseconds(now_.load())); }
  Step<void> sleep_until(TimePoint t) override {
    if (t <= now()) return {};
    return wait(t);
  }
  /** @brief Let so much time pass. Those who wait notice within a fraction of a real millisecond. */
  void advance(std::chrono::nanoseconds d) noexcept { now_.fetch_add(d.count()); }
  /** @brief How many coroutines wait, so that a test knows when to go on. */
  [[nodiscard]] int sleepers() const noexcept { return sleepers_.load(); }

private:
  Task<void> wait(TimePoint t) {
    struct Counted {
      std::atomic<int> &n;
      explicit Counted(std::atomic<int> &a) : n(a) { ++n; }
      Counted(const Counted &) = delete;
      Counted &operator=(const Counted &) = delete;
      ~Counted() { --n; }
    } const counted(sleepers_);
    while (now() < t) co_await sleep(std::chrono::microseconds(100));
  }
  std::atomic<int64_t> now_{std::chrono::nanoseconds(std::chrono::hours(1)).count()};
  std::atomic<int> sleepers_{0};
};

} // namespace qbuem
