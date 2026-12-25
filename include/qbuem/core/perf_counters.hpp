#pragma once

/**
 * @file qbuem/core/perf_counters.hpp
 * @brief What the CPU counts while a piece of code runs. (Linux)
 * @ingroup qbuem_core
 *
 * @code
 * PerfCounters perf;
 * perf.start();
 * work();
 * const auto s = perf.stop();
 * if (perf.available()) println("{} cycles, {:.2f} instructions per cycle", s.cycles, s.ipc());
 * @endcode
 *
 * Counts the calling thread in user mode only. Needs `kernel.perf_event_paranoid` to be at most 2,
 * and a CPU that has counters: virtual machines often have none, and containers forbid it.
 */

#include <array>
#include <cstddef>
#include <cstdint>
#include <utility>

#ifdef __linux__
#include <linux/perf_event.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

namespace qbuem {

/// What the CPU has done for a piece of code, on Linux. See the top of this file.
class PerfCounters {
public:
  /** @brief A counter that is not available is 0. */
  struct Snapshot {
    /// Of the CPU.
    uint64_t cycles = 0;
    /// That were finished.
    uint64_t instructions = 0;
    uint64_t llc_misses = 0; ///< Of the last cache before memory
    uint64_t branch_misses = 0; ///< Jumps that the CPU had expected to go elsewhere.
    uint64_t cpu_time_ns = 0; ///< Counted by the kernel, so it is there even without a hardware counter

    /// Instructions per cycle, 0 if it is not known.
    [[nodiscard]] double ipc() const noexcept {
      return cycles == 0 ? 0.0 : static_cast<double>(instructions) / static_cast<double>(cycles);
    }
  };

  PerfCounters() noexcept {
    fds_.fill(-1);
#ifdef __linux__
    static constexpr std::array<std::pair<uint32_t, uint64_t>, kCount> kEvents{{
        {PERF_TYPE_HARDWARE, PERF_COUNT_HW_CPU_CYCLES},
        {PERF_TYPE_HARDWARE, PERF_COUNT_HW_INSTRUCTIONS},
        {PERF_TYPE_HARDWARE, PERF_COUNT_HW_CACHE_MISSES},
        {PERF_TYPE_HARDWARE, PERF_COUNT_HW_BRANCH_MISSES},
        {PERF_TYPE_SOFTWARE, PERF_COUNT_SW_TASK_CLOCK},
    }};
    for (size_t i = 0; i < kCount; ++i) {
      perf_event_attr a{};
      a.size = sizeof(a);
      a.type = kEvents[i].first;
      a.config = kEvents[i].second;
      a.disabled = 1;
      a.exclude_kernel = 1;
      a.exclude_hv = 1;
      a.read_format = PERF_FORMAT_TOTAL_TIME_ENABLED | PERF_FORMAT_TOTAL_TIME_RUNNING;
      fds_[i] = static_cast<int>(::syscall(SYS_perf_event_open, &a, 0, -1, -1, PERF_FLAG_FD_CLOEXEC));
    }
#endif
  }
  ~PerfCounters() {
#ifdef __linux__
    for (const int fd : fds_)
      if (fd >= 0) ::close(fd);
#endif
  }
  PerfCounters(const PerfCounters &) = delete;
  PerfCounters &operator=(const PerfCounters &) = delete;

  /** @brief Begin at 0. By the thread that has made this object. */
  void start() noexcept {
#ifdef __linux__
    for (size_t i = 0; i < kCount; ++i) before_[i] = read(fds_[i]);
    for (const int fd : fds_)
      if (fd >= 0) ::ioctl(fd, PERF_EVENT_IOC_ENABLE, 0);
#endif
  }
  /// End, and give what was counted since start().
  [[nodiscard]] Snapshot stop() noexcept {
    std::array<uint64_t, kCount> v{};
#ifdef __linux__
    for (const int fd : fds_)
      if (fd >= 0) ::ioctl(fd, PERF_EVENT_IOC_DISABLE, 0);
    for (size_t i = 0; i < kCount; ++i) {
      const Reading now = read(fds_[i]);
      const uint64_t count = now.count - before_[i].count;
      const uint64_t enabled = now.enabled - before_[i].enabled;
      const uint64_t running = now.running - before_[i].running;
      // With more events than counters the kernel lets them take turns.
      v[i] = running == 0 || running >= enabled
                 ? count
                 : static_cast<uint64_t>(static_cast<double>(count) * static_cast<double>(enabled) / static_cast<double>(running));
    }
#endif
    return {.cycles = v[0], .instructions = v[1], .llc_misses = v[2], .branch_misses = v[3], .cpu_time_ns = v[4]};
  }

  /** @brief Are there counters of the CPU? */
  [[nodiscard]] bool available() const noexcept { return fds_[0] >= 0 && fds_[1] >= 0; }

private:
  static constexpr size_t kCount = 5;
  struct Reading {
    uint64_t count = 0;
    uint64_t enabled = 0;
    uint64_t running = 0;
  };
#ifdef __linux__
  static Reading read(int fd) noexcept {
    Reading r;
    if (fd < 0 || ::read(fd, &r, sizeof(r)) != static_cast<ssize_t>(sizeof(r))) return {};
    return r;
  }
  std::array<Reading, kCount> before_{};
#endif
  std::array<int, kCount> fds_{};
};

} // namespace qbuem
