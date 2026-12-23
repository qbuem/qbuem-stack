#pragma once

/**
 * @file qbuem/core/exact_sleep.hpp
 * @brief Sleep in a thread and wake up close to the time, on every system.
 * @ingroup qbuem_core
 *
 * `std::this_thread::sleep_for()` is late by what the system adds so that it can wake several
 * threads at once: 50 µs on Linux, and on macOS a quarter to a half of the time asked for. Both
 * have ways to do without it.
 */

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <thread>

#if defined(__APPLE__)
#include <mach/mach_time.h>
#include <sys/event.h>
#include <unistd.h>
#elif defined(__linux__)
#include <sys/prctl.h>
#endif

namespace qbuem {

#if defined(__APPLE__)
namespace detail {
/// When it will be so many nanoseconds from now, in the units of the machine.
inline uint64_t mach_time_in(int64_t ns) noexcept {
  static const mach_timebase_info_data_t base = [] {
    mach_timebase_info_data_t b{};
    mach_timebase_info(&b);
    return b;
  }();
  const auto wide = static_cast<unsigned __int128>(ns) * base.denom / base.numer;
  return mach_absolute_time() + static_cast<uint64_t>(wide);
}
/// A timer that the system may not put off to join it with others.
inline kevent64_s critical_timer(uint64_t at) noexcept {
  kevent64_s ev{};
  EV_SET64(&ev, 1, EVFILT_TIMER, EV_ADD | EV_ONESHOT, NOTE_ABSOLUTE | NOTE_MACHTIME | NOTE_CRITICAL, static_cast<int64_t>(at), 0, 0, 0);
  return ev;
}
} // namespace detail
#endif

/**
 * @brief For threads that sleep again and again. Not for a reactor's: use `co_await sleep()` there.
 *
 * Belongs to the thread that made it. On Linux the thread's timer slack is 1 ns as long as this
 * exists; on macOS it has a file descriptor.
 */
class ExactSleep {
public:
#if defined(__APPLE__)
  ExactSleep() noexcept : kq_(::kqueue()) {}
  ~ExactSleep() {
    if (kq_ >= 0) ::close(kq_);
  }
#elif defined(__linux__)
  ExactSleep() noexcept : slack_(::prctl(PR_GET_TIMERSLACK, 0UL, 0UL, 0UL, 0UL)) { ::prctl(PR_SET_TIMERSLACK, 1UL, 0UL, 0UL, 0UL); }
  ~ExactSleep() {
    if (slack_ > 0) ::prctl(PR_SET_TIMERSLACK, static_cast<unsigned long>(slack_), 0UL, 0UL, 0UL);
  }
#else
  ExactSleep() = default;
  ~ExactSleep() = default;
#endif
  ExactSleep(const ExactSleep &) = delete;
  ExactSleep &operator=(const ExactSleep &) = delete;

  /** @brief May return early if a signal arrives. */
  void operator()(std::chrono::nanoseconds time) const {
    if (time.count() <= 0) return;
#if defined(__APPLE__)
    if (kq_ >= 0) {
      const kevent64_s timer = detail::critical_timer(detail::mach_time_in(time.count()));
      kevent64_s fired{};
      if (::kevent64(kq_, &timer, 1, &fired, 1, 0, nullptr) >= 0) return;
    }
#endif
    std::this_thread::sleep_for(time);
  }

private:
#if defined(__APPLE__)
  int kq_;
#elif defined(__linux__)
  int slack_;
#endif
};

} // namespace qbuem
