#pragma once

/**
 * @file qbuem/core/micro_ticker.hpp
 * @brief Calls a function at a fixed interval, more exactly than the system's timers.
 * @defgroup qbuem_reactor_ticker MicroTicker
 * @ingroup qbuem_core
 *
 * @code
 * MicroTicker ticker(100us);
 * ticker.run([&](uint64_t tick) {
 *   reactor->poll(0);
 *   update(tick);
 * });
 * @endcode
 *
 * Sleeps until shortly before the time and then waits actively, so the thread uses its CPU for
 * that part of every interval. If the system lets it sleep longer than asked, or runs something
 * else on the CPU, a tick is late all the same.
 *
 * Ticks that are missed are left out. If each has to happen, use `TickLoop`.
 * @{
 */

#include <qbuem/core/cpu_hints.hpp>
#include <qbuem/core/ticks.hpp>
#include <qbuem/core/exact_sleep.hpp>

#include <atomic>
#include <chrono>
#include <concepts>
#include <cstdint>
#include <thread>

namespace qbuem {

namespace detail {

/// Whether a loop goes on. A stop() before the loop has begun counts too.
class LoopSwitch {
public:
  void stop() noexcept { stop_.store(true, std::memory_order_relaxed); }
  [[nodiscard]] bool stopped() const noexcept { return stop_.load(std::memory_order_relaxed); }
  [[nodiscard]] bool running() const noexcept { return running_.load(std::memory_order_relaxed) && !stopped(); }

  /// For the time of the loop.
  class Run {
  public:
    explicit Run(LoopSwitch &s) noexcept : s_(s) { s_.running_.store(true, std::memory_order_relaxed); }
    ~Run() {
      s_.running_.store(false, std::memory_order_relaxed);
      s_.stop_.store(false, std::memory_order_relaxed);
    }
    Run(const Run &) = delete;
    Run &operator=(const Run &) = delete;

    /// Sleep, but be awake `spin` before `deadline`. @returns False if stopped.
    bool wait(std::chrono::steady_clock::time_point deadline, std::chrono::nanoseconds spin) const {
      // In parts, so that stop() has an effect soon.
      static constexpr std::chrono::milliseconds kMost{50};
      for (;;) {
        if (s_.stopped()) return false;
        const auto left = deadline - spin - std::chrono::steady_clock::now();
        if (left <= std::chrono::nanoseconds::zero()) break;
        sleep_(std::min<std::chrono::nanoseconds>(left, kMost));
      }
      while (std::chrono::steady_clock::now() < deadline) {
        if (s_.stopped()) return false;
        cpu_pause();
      }
      return true;
    }

  private:
    LoopSwitch &s_;
    ExactSleep sleep_;
  };

private:
  std::atomic<bool> stop_{false};
  std::atomic<bool> running_{false};
};

} // namespace detail

/// Calls a function at a fixed rate, on the thread that calls run(). See the top of this file.
class MicroTicker {
public:
  /// The clock it goes by.
  using Clock = std::chrono::steady_clock;
  /// For intervals.
  using Duration = std::chrono::nanoseconds;

  /** @param spin How long before a tick to stop sleeping: about what the system takes to wake a thread. */
  explicit MicroTicker(Duration interval, Duration spin = std::chrono::microseconds{60}) noexcept
      : interval_(std::max(interval, Duration{1})), spin_(spin) {}

  /** @brief Call `callback(0)`, `callback(1)`, ... until `stop()`. The first after one interval. */
  template <std::invocable<uint64_t> F>
  void run(F &&callback) {
    const detail::LoopSwitch::Run running(switch_);
    auto deadline = detail::later(Clock::now(), interval_);
    for (uint64_t tick = 0; running.wait(deadline, spin_); ++tick) {
      callback(tick);
      deadline = detail::later(deadline, interval_);
      if (const auto now = Clock::now(); now > deadline) deadline = detail::later(now, interval_);
    }
  }

  /** @brief From any thread or signal handler. If `run()` has not begun yet, it will return at once. */
  void stop() noexcept { switch_.stop(); }
  /// Is run() under way?
  [[nodiscard]] bool running() const noexcept { return switch_.running(); }
  /// From one tick to the next.
  [[nodiscard]] Duration interval() const noexcept { return interval_; }

private:
  Duration interval_;
  Duration spin_;
  detail::LoopSwitch switch_;
};

} // namespace qbuem

/** @} */
