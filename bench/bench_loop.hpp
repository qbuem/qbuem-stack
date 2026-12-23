#pragma once

/**
 * @file bench/bench_loop.hpp
 * @brief For the benchmarks that measure latency: a dispatcher in a thread, percentiles, and a count of allocations.
 *
 * Replaces `operator new`: include it in the one source file of a program.
 */
#include "bench_common.hpp"

#include <qbuem/core/dispatcher.hpp>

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

struct Loop {
  explicit Loop(size_t threads = 1, std::chrono::nanoseconds busy = {})
      : dispatcher(threads, g_kind), thread([this, busy] {
          dispatcher.set_busy_poll(busy);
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
