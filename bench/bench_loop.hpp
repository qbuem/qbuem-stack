#pragma once

/**
 * @file bench/bench_loop.hpp
 * @brief For the benchmarks that measure latency: a dispatcher in a thread, percentiles, and a count of allocations.
 *
 * Replaces `operator new`: include it in the one source file of a program.
 *
 * On Linux, where threads run decides what a message between them costs: on the same CPU it is a
 * change of threads, on another one that sleeps it has to be woken first, which can take ten times
 * as long, and the system chooses. So say it: `QBUEM_BENCH_CPUS=0,1 bench_latency` gives the
 * threads these CPUs in turn. Compare only runs with the same ones.
 */
#include "bench_common.hpp"

#include <qbuem/core/dispatcher.hpp>
#include <qbuem/core/numa.hpp>

#include <atomic>
#include <cstdlib>
#include <latch>
#include <new>
#include <thread>
#include <vector>

inline std::atomic<uint64_t> g_allocations{0};

void *operator new(size_t n) {
  g_allocations.fetch_add(1, std::memory_order_relaxed);
  if (void *p = std::malloc(n)) return p;
  throw std::bad_alloc();
}
void operator delete(void *p) noexcept { std::free(p); }
void operator delete(void *p, size_t) noexcept { std::free(p); }

/// Runs a coroutine on the dispatcher and waits for its end.
inline void run_on(qbuem::Dispatcher &d, qbuem::Task<void> work) {
  std::latch done(1);
  d.spawn([](qbuem::Task<void> w, std::latch &l) -> qbuem::Task<void> {
    co_await w;
    l.count_down();
  }(std::move(work), done));
  done.wait();
}

inline qbuem::ReactorKind g_kind = qbuem::ReactorKind::Default;

/// The CPU for the next thread, or -1 if the system is to choose.
inline int next_cpu() {
  static const std::vector<int> cpus = [] {
    std::vector<int> all;
    if (const char *s = std::getenv("QBUEM_BENCH_CPUS"))
      for (char *end = nullptr; *s != '\0'; s = *end == ',' ? end + 1 : end) {
        all.push_back(static_cast<int>(std::strtol(s, &end, 10)));
        if (end == s) break;
      }
    std::println("  CPUs of the threads: {}", all.empty() ? "as the system likes" : std::getenv("QBUEM_BENCH_CPUS"));
    return all;
  }();
  static std::atomic<size_t> next{0};
  return cpus.empty() ? -1 : cpus[next++ % cpus.size()];
}
/// For a thread that is a client.
inline void take_next_cpu() {
  if (const int cpu = next_cpu(); cpu >= 0) (void)qbuem::pin_thread_to_cpu(cpu);
}

struct Loop {
  explicit Loop(size_t threads = 1, std::chrono::nanoseconds busy = {})
      : dispatcher(threads, g_kind), thread([this, busy, threads] {
          dispatcher.set_busy_poll(busy);
          for (size_t i = 0; i < threads; ++i)
            if (const int cpu = next_cpu(); cpu >= 0) // also one that the thread that made this may not use
              dispatcher.post_to(i, [cpu] { (void)qbuem::pin_thread_to_cpu(cpu); });
          dispatcher.run();
        }) {}
  ~Loop() {
    dispatcher.stop();
    thread.join();
  }
  qbuem::Dispatcher dispatcher;
  std::thread thread;
};

inline void report(const char *name, std::vector<uint64_t> &ns, uint64_t allocations) {
  std::sort(ns.begin(), ns.end());
  const auto at = [&](double q) { return static_cast<double>(ns[static_cast<size_t>(q * static_cast<double>(ns.size() - 1))]) / 1000; };
  std::println("  {:<52} p50 {:8.2f} us  p99 {:8.2f}  p99.9 {:8.2f}  {:5.2f} allocations", name, at(0.5), at(0.99),
               at(0.999), static_cast<double>(allocations) / static_cast<double>(ns.size()));
}
inline void report_stream(const char *name, uint64_t ns, uint64_t items, uint64_t allocations) {
  std::println("  {:<52} {:8.1f} ns per item  {:11.0f} items/s  {:5.2f} allocations", name,
               static_cast<double>(ns) / static_cast<double>(items),
               static_cast<double>(items) * 1e9 / static_cast<double>(ns),
               static_cast<double>(allocations) / static_cast<double>(items));
}
