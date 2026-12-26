#pragma once

/**
 * @file qbuem/core/ticks.hpp
 * @brief The counter of the processor: a time that takes a few nanoseconds to read. And times that do not overflow.
 * @ingroup qbuem_core
 */

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <type_traits>

#if defined(__x86_64__)
#  include <cpuid.h>
#  include <x86intrin.h>
#endif

namespace qbuem::detail {

/// The fastest clock there is, in some unit. The same for all threads.
struct Ticks {
#if defined(__x86_64__)
  static bool steady() noexcept {
    static const bool yes = [] {
      unsigned a = 0, b = 0, c = 0, d = 0;
      return __get_cpuid(0x80000007U, &a, &b, &c, &d) != 0 && (d & 0x100U) != 0;
    }();
    return yes;
  }
  static uint64_t now() noexcept {
    if (steady()) [[likely]] return __rdtsc();
    return of_steady_clock();
  }
#elif defined(__aarch64__)
  static uint64_t now() noexcept {
    uint64_t t = 0;
    __asm__ volatile("mrs %0, cntvct_el0" : "=r"(t));
    return t;
  }
#else
  static uint64_t now() noexcept { return of_steady_clock(); }
#endif
  /// About how long that is, for decisions that need no more: an x86 counter is taken for one of 3 GHz.
  static uint64_t rough_ns(uint64_t ticks) noexcept {
#if defined(__x86_64__)
    return steady() ? ticks / 3 : ticks;
#elif defined(__aarch64__)
    static const uint64_t frequency = [] {
      uint64_t f = 0;
      __asm__("mrs %0, cntfrq_el0" : "=r"(f));
      return f == 0 ? uint64_t{1'000'000'000} : f;
    }();
    return ticks * 1000 / (frequency / 1'000'000);
#else
    return ticks;
#endif
  }
  static uint64_t of_steady_clock() noexcept {
    return static_cast<uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
  }
};

/// The longest there is instead of an overflow.
template <typename Rep, typename Period>
std::chrono::nanoseconds in_nanoseconds(std::chrono::duration<Rep, Period> d) noexcept {
  using Ns = std::chrono::nanoseconds;
  if constexpr (std::is_same_v<decltype(d), Ns>) return d;
  const std::chrono::duration<double> s(d);
  if (s >= std::chrono::duration<double>(Ns::max())) return Ns::max();
  if (s <= std::chrono::duration<double>(Ns::min())) return Ns::min();
  return std::chrono::duration_cast<Ns>(d);
}
/// `now + d`, or the end of all times if there is no such time. So the longest duration of any unit is for ever.
template <typename Clock, typename D, typename Rep, typename Period>
std::chrono::time_point<Clock, D> later(std::chrono::time_point<Clock, D> now, std::chrono::duration<Rep, Period> d) noexcept {
  using Time = std::chrono::time_point<Clock, D>;
  const std::chrono::nanoseconds ns = in_nanoseconds(d);
  const std::chrono::nanoseconds at = now.time_since_epoch();
  if (at.count() > 0 && ns > std::chrono::nanoseconds::max() - at) return Time::max();
  return now + std::chrono::duration_cast<D>(ns);
}
/// For a condition variable that waits for something else as well: it may look once an hour, but must not overflow.
template <typename Rep, typename Period>
std::chrono::nanoseconds at_most_an_hour(std::chrono::duration<Rep, Period> d) noexcept {
  return std::min(in_nanoseconds(d), std::chrono::nanoseconds(std::chrono::hours(1)));
}

} // namespace qbuem::detail
