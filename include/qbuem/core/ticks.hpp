#pragma once

/**
 * @file qbuem/core/ticks.hpp
 * @brief The counter of the processor: a time that takes a few nanoseconds to read.
 * @ingroup qbuem_core
 */

#include <chrono>
#include <cstdint>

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

} // namespace qbuem::detail
