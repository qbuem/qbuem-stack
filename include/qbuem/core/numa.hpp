#pragma once

/**
 * @file qbuem/core/numa.hpp
 * @brief Keeping threads on certain CPUs, and which CPU is near which memory.
 * @defgroup qbuem_numa NUMA Scheduling
 * @ingroup qbuem_core
 *
 * A pinned thread is never moved, which keeps its caches warm, but it also has to wait if something
 * else runs on its CPU. That pays if the machine is reserved for the program and otherwise often
 * makes the worst case worse.
 *
 * On macOS a thread cannot be pinned: there these functions do nothing and say so.
 * @{
 */

#include <qbuem/common.hpp>
#include <qbuem/core/dispatcher.hpp>

#include <cerrno>
#include <charconv>
#include <cstddef>
#include <fstream>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#ifdef __linux__
#include <sched.h>
#endif

namespace qbuem {

namespace detail {

/// Numbers as in "0-3,8,10-11". What is not understood is left out.
inline std::vector<int> parse_cpu_list(std::string_view s) {
  constexpr int kMost = 1 << 16;
  std::vector<int> out;
  while (!s.empty()) {
    const std::string_view part = s.substr(0, s.find(','));
    s.remove_prefix(std::min(s.size(), part.size() + 1));
    int from = -1;
    const char *const end = part.data() + part.size();
    auto [p, e] = std::from_chars(part.data(), end, from);
    if (e != std::errc{} || from < 0 || from >= kMost) continue;
    int to = from;
    if (p != end && *p == '-' && (std::from_chars(p + 1, end, to).ec != std::errc{} || to >= kMost)) continue;
    for (int i = from; i <= to; ++i) out.push_back(i);
  }
  return out;
}

inline std::vector<int> read_cpu_list([[maybe_unused]] const std::string &path) {
#ifdef __linux__
  std::ifstream f(path);
  std::string line;
  if (f && std::getline(f, line)) return parse_cpu_list(line);
#endif
  return {};
}

} // namespace detail

/**
 * @brief Keep the calling thread on a CPU.
 * @returns `errc::invalid_argument` if there is no such CPU or the process may not use it (cgroup),
 *          `errc::not_supported` on macOS.
 */
inline Result<void> pin_thread_to_cpu([[maybe_unused]] int cpu) noexcept {
#ifdef __linux__
  if (cpu < 0 || cpu >= CPU_SETSIZE) return std::unexpected(std::make_error_code(std::errc::invalid_argument));
  cpu_set_t set;
  CPU_ZERO(&set);
  CPU_SET(static_cast<size_t>(cpu), &set);
  if (::sched_setaffinity(0, sizeof(set), &set) != 0) return std::unexpected(std::error_code(errno, std::system_category()));
  return {};
#else
  return std::unexpected(std::make_error_code(std::errc::not_supported));
#endif
}

/** @brief The CPUs on which the calling thread may run. Empty on macOS. */
inline std::vector<int> allowed_cpus() {
  std::vector<int> out;
#ifdef __linux__
  cpu_set_t set;
  CPU_ZERO(&set);
  if (::sched_getaffinity(0, sizeof(set), &set) == 0)
    for (int i = 0; i < CPU_SETSIZE; ++i)
      if (CPU_ISSET(static_cast<size_t>(i), &set)) out.push_back(i);
#endif
  return out;
}

/**
 * @brief Keep a worker of a dispatcher on a CPU. The worker does it as soon as it runs.
 * @returns False if there is no such worker, or the calling thread may not use that CPU.
 */
inline bool pin_reactor_to_cpu(Dispatcher &dispatcher, size_t worker, int cpu) {
  if (worker >= dispatcher.thread_count()) return false;
  for (const int c : allowed_cpus()) {
    if (c != cpu) continue;
    dispatcher.post_to(worker, [cpu] { (void)pin_thread_to_cpu(cpu); });
    return true;
  }
  return false;
}

/** @brief How many groups of CPUs with memory of their own there are. At least 1. */
inline int numa_node_count(const std::string &nodes_at = "/sys/devices/system/node") {
  int most = 0;
  for (const int n : detail::read_cpu_list(nodes_at + "/online")) most = std::max(most, n);
  return most + 1;
}

/** @brief The node of every CPU, by its number. All 0 if the system does not tell. */
inline std::vector<int> cpu_to_numa_map(const std::string &nodes_at = "/sys/devices/system/node") {
  std::vector<int> map(std::max(1U, std::thread::hardware_concurrency()), 0);
  const int nodes = numa_node_count(nodes_at);
  for (int node = 0; node < nodes; ++node)
    for (const int cpu : detail::read_cpu_list(nodes_at + "/node" + std::to_string(node) + "/cpulist")) {
      if (static_cast<size_t>(cpu) >= map.size()) map.resize(static_cast<size_t>(cpu) + 1, 0);
      map[static_cast<size_t>(cpu)] = node;
    }
  return map;
}

/**
 * @brief Pin every worker of a dispatcher to a CPU of its own, one node after the other: with two
 *        nodes, worker 0 goes to node 0, worker 1 to node 1, worker 2 to node 0.
 *
 * Only CPUs that the calling thread may use. Workers for which there is none left are not pinned.
 * Memory comes from the node of the thread that first writes to it, so what workers allocate after
 * this is near them.
 * @returns How many are pinned. 0 on macOS.
 */
inline size_t auto_numa_bind(Dispatcher &dispatcher) {
  const std::vector<int> node_of = cpu_to_numa_map();
  std::vector<std::vector<int>> nodes;
  for (const int cpu : allowed_cpus()) {
    const auto node = static_cast<size_t>(static_cast<size_t>(cpu) < node_of.size() ? node_of[static_cast<size_t>(cpu)] : 0);
    if (node >= nodes.size()) nodes.resize(node + 1);
    nodes[node].push_back(cpu);
  }
  size_t worker = 0;
  for (size_t k = 0; worker < dispatcher.thread_count(); ++k) {
    const size_t before = worker;
    for (const auto &cpus : nodes)
      if (k < cpus.size() && worker < dispatcher.thread_count()) {
        dispatcher.post_to(worker++, [cpu = cpus[k]] { (void)pin_thread_to_cpu(cpu); });
      }
    if (worker == before) break; // no CPUs left
  }
  return worker;
}

} // namespace qbuem

/** @} */
