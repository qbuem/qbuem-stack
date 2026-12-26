#pragma once

/**
 * @file qbuem/core/cpus.hpp
 * @brief Which CPUs there are: fast and slow ones, which share a cache, and on which chip and memory they are.
 * @defgroup qbuem_cpus Kinds of CPUs
 * @ingroup qbuem_core
 *
 * Many processors have CPUs of two or three kinds. A thread that computes on a slow one takes two to four times as long, and one
 * that only waits for a disk keeps a fast one from others. Two threads that exchange data do it faster if their CPUs share a cache.
 *
 * @code
 * for (const CpuGroup &g : cpu_groups())
 *   std::println("{} CPUs, {}", g.count, g.kind == CpuKind::Fast ? "fast" : "slow");
 *
 * Thread log([&] {
 *   (void)prefer_cpus(CpuKind::Slow); // it has time
 *   ...
 * });
 * @endcode
 * @{
 */

#include <qbuem/common.hpp>
#include <qbuem/core/numa.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <string>
#include <system_error>
#include <thread>
#include <tuple>
#include <vector>

#ifdef __APPLE__
#include <pthread/qos.h>
#include <sys/sysctl.h>
#endif

namespace qbuem {

/** @brief Made for speed, or for saving energy. If all are the same they are `Fast`. */
enum class CpuKind : uint8_t { Fast, Slow };

/** @brief CPUs of the same kind that share their largest cache. */
struct CpuGroup {
  CpuKind kind = CpuKind::Fast; ///< Of all of them.
  size_t count = 0;             ///< How many.
  std::vector<int> cpus{}; ///< Their numbers. Empty on macOS, where a thread cannot choose one.
  unsigned speed = 1024;   ///< Compared with the fastest, which have 1024. A rough number, and 512 for slow ones if the system has none.
  size_t cache = 0;        ///< Bytes of the cache that they share. 0: unknown.
  int chip = 0;            ///< Of machines with several processors.
  int node = 0;            ///< With memory of its own, see numa.hpp.
};

namespace detail {

inline long read_number(const std::string &path, long otherwise) {
  std::ifstream f(path);
  long n = 0;
  return f >> n ? n : otherwise;
}

/// "12288K"
inline size_t read_size(const std::string &path) {
  std::ifstream f(path);
  size_t n = 0;
  char unit = 0;
  if (!(f >> n)) return 0;
  f >> unit;
  return unit == 'K' ? n << 10U : unit == 'M' ? n << 20U : n;
}

inline std::vector<int> read_cpus(const std::string &path) {
  std::ifstream f(path);
  std::string line;
  return f && std::getline(f, line) ? parse_cpu_list(line) : std::vector<int>{};
}

/// From the files of Linux, for these CPUs.
inline std::vector<CpuGroup> read_cpu_groups(const std::string &devices, const std::vector<int> &cpus) {
  struct One {
    int cpu;
    CpuKind kind;
    unsigned speed;
    int chip, node, cache_of;
    size_t cache;
    [[nodiscard]] auto key() const noexcept { return std::tuple(-static_cast<int>(speed), chip, node, cache_of); }
  };
  std::vector<One> all;
  const std::vector<int> atoms = read_cpus(devices + "/cpu_atom/cpus"); // x86 with two kinds
  std::vector<std::vector<int>> nodes;
  for (const int n : read_cpus(devices + "/system/node/online")) {
    if (static_cast<size_t>(n) >= nodes.size()) nodes.resize(static_cast<size_t>(n) + 1);
    nodes[static_cast<size_t>(n)] = read_cpus(devices + "/system/node/node" + std::to_string(n) + "/cpulist");
  }
  long most = 0;
  std::vector<long> capacity;
  for (const int cpu : cpus) {
    capacity.push_back(read_number(devices + "/system/cpu/cpu" + std::to_string(cpu) + "/cpu_capacity", 0)); // ARM
    most = std::max(most, capacity.back());
  }
  for (size_t i = 0; i < cpus.size(); ++i) {
    const int cpu = cpus[i];
    const std::string at = devices + "/system/cpu/cpu" + std::to_string(cpu);
    One one{.cpu = cpu, .kind = CpuKind::Fast, .speed = 1024, .chip = static_cast<int>(std::max(0L, read_number(at + "/topology/physical_package_id", 0))), .node = 0, .cache_of = cpu, .cache = 0};
    if (most > 0 && capacity[i] > 0) one.speed = static_cast<unsigned>(capacity[i] * 1024 / most);
    else if (std::ranges::find(atoms, cpu) != atoms.end()) one.speed = 512;
    if (one.speed < 614) one.kind = CpuKind::Slow; // 60 %: the middle ones of three kinds are nearer to the fast ones
    for (size_t n = 0; n < nodes.size(); ++n)
      if (std::ranges::find(nodes[n], cpu) != nodes[n].end()) one.node = static_cast<int>(n);
    long level = 0;
    for (int c = 0; c < 8; ++c) {
      const std::string cache = at + "/cache/index" + std::to_string(c);
      const long l = read_number(cache + "/level", 0);
      if (l == 0) break;
      const std::vector<int> shared = read_cpus(cache + "/shared_cpu_list");
      if (l < level || shared.empty()) continue;
      level = l;
      one.cache_of = shared.front();
      one.cache = read_size(cache + "/size");
    }
    if (level == 0) one.cache_of = -1; // it does not say: all the same
    all.push_back(one);
  }
  std::ranges::stable_sort(all, {}, &One::key);
  std::vector<CpuGroup> groups;
  for (size_t i = 0; i < all.size(); ++i) {
    const One &o = all[i];
    if (i == 0 || o.key() != all[i - 1].key())
      groups.push_back({.kind = o.kind, .speed = o.speed, .cache = o.cache, .chip = o.chip, .node = o.node});
    ++groups.back().count;
    groups.back().cpus.push_back(o.cpu);
  }
  return groups;
}

#ifdef __APPLE__
inline size_t sysctl_number(const std::string &name) {
  int64_t n = 0;
  size_t size = sizeof(n);
  return ::sysctlbyname(name.c_str(), &n, &size, nullptr, 0) == 0 && n > 0 ? static_cast<size_t>(n) : 0;
}
#endif

} // namespace detail

/** @brief The CPUs that this thread may use, the fastest first. At least one group. Reads files: ask once, at the start. */
inline std::vector<CpuGroup> cpu_groups() {
  std::vector<CpuGroup> groups;
#ifdef __APPLE__
  const size_t kinds = detail::sysctl_number("hw.nperflevels");
  for (size_t k = 0; k < kinds; ++k) {
    const std::string at = "hw.perflevel" + std::to_string(k);
    const size_t all = detail::sysctl_number(at + ".logicalcpu");
    const size_t together = std::max<size_t>(detail::sysctl_number(at + ".cpusperl2"), 1);
    for (size_t n = 0; n < all; n += together)
      groups.push_back({.kind = k == 0 ? CpuKind::Fast : CpuKind::Slow,
                        .count = std::min(together, all - n),
                        .speed = k == 0 ? 1024U : 512U,
                        .cache = detail::sysctl_number(at + ".l2cachesize")});
  }
#else
  groups = detail::read_cpu_groups("/sys/devices", allowed_cpus());
#endif
  if (groups.empty()) groups.push_back({.count = std::max(1U, std::thread::hardware_concurrency())});
  return groups;
}

/** @brief How many of that kind this thread may use. */
inline size_t cpu_count(CpuKind kind) {
  size_t n = 0;
  for (const CpuGroup &g : cpu_groups()) n += g.kind == kind ? g.count : 0;
  return n;
}

/**
 * @brief Let the calling thread run on CPUs of that kind.
 *
 * Linux: on no others from now on, as far as it may use them. If there is only one kind nothing changes.
 * macOS: a wish, by the quality of service of the thread. `Slow` leaves the fast ones to others, but takes one that nobody needs.
 * `Fast` takes a slow one if no other is free. Not after `Thread::set_current_realtime()`.
 */
inline Result<void> prefer_cpus(CpuKind kind) {
#ifdef __APPLE__
  const int e = ::pthread_set_qos_class_self_np(kind == CpuKind::Fast ? QOS_CLASS_USER_INTERACTIVE : QOS_CLASS_BACKGROUND, 0);
  if (e != 0) return std::unexpected(std::error_code(e, std::system_category()));
  return {};
#elif defined(__linux__)
  cpu_set_t set;
  CPU_ZERO(&set);
  size_t wanted = 0;
  size_t others = 0;
  for (const CpuGroup &g : cpu_groups())
    for (const int cpu : g.cpus) {
      if (g.kind != kind || cpu >= CPU_SETSIZE) ++others;
      else {
        CPU_SET(static_cast<size_t>(cpu), &set);
        ++wanted;
      }
    }
  if (wanted == 0 || others == 0) return {};
  if (::sched_setaffinity(0, sizeof(set), &set) != 0) return std::unexpected(std::error_code(errno, std::system_category()));
  return {};
#else
  (void)kind;
  return std::unexpected(std::make_error_code(std::errc::not_supported));
#endif
}

} // namespace qbuem

/** @} */
