/**
 * @file bench_parallel.cpp
 * @brief One computation on several CPUs: `Team`, and what the system or the standard library offers for it.
 */
#include "bench_common.hpp"

#include <qbuem/core/dispatcher.hpp>
#include <qbuem/core/team.hpp>
#include <qbuem/msg/inbox.hpp>
#include <qbuem/msg/spread.hpp>
#include <qbuem/pipeline/action.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <functional>
#include <future>
#include <thread>
#include <vector>

#ifdef __APPLE__
#include <dispatch/dispatch.h>
#endif

using namespace qbuem;
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

namespace {

double us(Clock::duration d) { return std::chrono::duration<double, std::micro>(d).count(); }

/// One after the other: each needs the sum before it.
double work(size_t from, size_t to) {
  asm volatile("" : "+r"(from), "+r"(to)); // so that it is really computed each time
  double s = 0;
  for (size_t i = from; i < to; ++i) s += std::sqrt(static_cast<double>(i) + s * 1e-9);
  bench::do_not_optimize(s); // and not left out because nobody reads it
  return s;
}

struct Times {
  double p50, p99;
};
template <typename F>
Times measure(F f, std::chrono::nanoseconds pause = 0ns, std::chrono::milliseconds total = 400ms) {
  std::vector<double> all;
  for (const auto end = Clock::now() + total; Clock::now() < end || all.size() < 20;) {
    if (pause > 0ns) std::this_thread::sleep_for(pause);
    const auto begun = Clock::now();
    f();
    all.push_back(us(Clock::now() - begun));
  }
  std::ranges::sort(all);
  return {all[all.size() / 2], all[all.size() * 99 / 100]};
}

void with_threads(size_t threads, size_t n, const std::function<void(size_t, size_t)> &f) {
  std::vector<std::thread> all;
  for (size_t t = 0; t < threads; ++t) all.emplace_back([&, t] { f(n * t / threads, n * (t + 1) / threads); });
  for (auto &t : all) t.join();
}

struct Ping {
  using Answer = int;
  int n;
};
struct Echo {
  static int on(Ping &p) { return p.n; }
};

} // namespace

int main() {
  const size_t cpus = cpu_count(CpuKind::Fast);
  std::printf("%zu fast CPUs, %zu slow ones\n\n", cpus, cpu_count(CpuKind::Slow));

  Team team;
  std::printf("%-44s %12s %12s   p50 us, p99 us\n", "a loop, one after the other", "awake", "after 1 ms");
  for (const size_t n : {size_t{0}, size_t{1'000}, size_t{10'000}, size_t{100'000}, size_t{1'000'000}}) {
    const auto row = [&](const char *name, auto f) {
      const Times a = measure(f), b = measure(f, 1ms);
      std::printf("  %-42s %6.1f %6.1f %6.1f %6.1f\n", name, a.p50, a.p99, b.p50, b.p99);
    };
    std::printf("%zu square roots\n", n);
    row("one thread", [&] { (void)work(0, n); });
    row("Team::for_ranges", [&] { team.for_ranges(std::max(n, team.threads()), [&](size_t from, size_t to) { if (n != 0) (void)work(from, to); }, n == 0 ? 1 : 200); });
#ifdef __APPLE__
    row("dispatch_apply, as many parts as 4 per CPU", [&] {
      const size_t parts = 4 * cpus;
      dispatch_apply(parts, DISPATCH_APPLY_AUTO, ^(size_t i) { (void)work(n * i / parts, n * (i + 1) / parts); });
    });
#endif
    if (n != 0) row("std::thread, new ones each time", [&] { with_threads(cpus, n, [](size_t from, size_t to) { (void)work(from, to); }); });
  }

  std::printf("\na stage of a pipeline, 20 us of work for each item\n");
  for (const auto &[workers, order] : {std::pair{1, false}, {4, false}, {4, true}, {8, false}, {8, true}}) {
    Dispatcher d(8);
    std::thread t([&] { d.run(); });
    Action<int, int> a([](int i) {
      const auto end = Clock::now() + 20us;
      while (Clock::now() < end) {}
      return i;
    }, {.min_workers = static_cast<size_t>(workers), .max_workers = 8, .keep_order = order});
    const auto out = std::make_shared<AsyncChannel<ContextualItem<int>>>(256);
    a.start(d, out);
    std::promise<double> took;
    d.spawn([](auto from) -> Task<void> { while (co_await from->recv()) {} }(out));
    d.spawn([](auto &to, std::promise<double> &p) -> Task<void> {
      const auto begun = Clock::now();
      for (int i = 0; i < 20'000; ++i) (void)co_await to.push(i);
      co_await to.drain();
      p.set_value(us(Clock::now() - begun) / 20'000);
    }(a, took));
    std::printf("  %d workers%-24s %6.2f us per item\n", workers, order ? ", keep_order" : "", took.get_future().get());
    out->close();
    (void)d.drain(2s);
    d.stop();
    t.join();
  }

  std::printf("\na question in one thread\n");
  {
    Dispatcher d(1);
    std::thread t([&] { d.run(); });
    std::array<Inbox<Protocol<Ping>>, 3> boxes;
    Echo echo;
    Spread<Protocol<Ping>> spread;
    for (size_t i = 0; i < 3; ++i) {
      d.spawn(boxes[i].serve(echo));
      spread.add("m" + std::to_string(i), boxes[i].address());
    }
    for (const auto &[name, to] : {std::pair{"Address", boxes[0].address()}, {"Spread, 3 members", spread.address()}}) {
      std::promise<double> took;
      d.spawn([](auto a, std::promise<double> &p) -> Task<void> {
        const auto begun = Clock::now();
        for (int i = 0; i < 200'000; ++i) (void)co_await a.ask(Ping{i}, 1s);
        p.set_value(us(Clock::now() - begun) * 1000 / 200'000);
      }(to, took));
      std::printf("  %-32s %6.0f ns\n", name, took.get_future().get());
    }
    for (auto &b : boxes) b.close();
    (void)d.drain(2s);
    d.stop();
    t.join();
  }
}
