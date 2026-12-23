/**
 * @file bench/bench_more.cpp
 * @brief `bench_more [uring] [busy]`: giving up, transports, fixed ticks, spans in shared memory, settings.
 */
#include "bench_loop.hpp"

#include <qbuem/config/config_manager.hpp>
#include <qbuem/core/cancel.hpp>
#include <qbuem/core/tick_loop.hpp>
#include <qbuem/io/iovec.hpp>
#include <qbuem/io/scattered_span.hpp>
#include <qbuem/net/tcp_stream.hpp>
#include <qbuem/tracing/lifecycle_tracer.hpp>
#include <qbuem/transport/plain_transport.hpp>

#include <fcntl.h>
#include <stop_token>
#include <string>
#include <sys/socket.h>
#include <unistd.h>

using namespace qbuem;

namespace {

std::chrono::nanoseconds g_busy{0};

/// The time of one call from many of them, for what is shorter than reading the clock.
template <typename F>
void each(const char *name, F f, uint64_t n = 300'000) {
  for (uint64_t i = 0; i < n / 10; ++i) f();
  const uint64_t before = g_allocations;
  const uint64_t t = bench::now_ns();
  for (uint64_t i = 0; i < n; ++i) f();
  report_stream(name, bench::now_ns() - t, n, g_allocations - before);
}
template <typename F>
Task<void> each_later(const char *name, F f, uint64_t n = 100'000) {
  for (uint64_t i = 0; i < n / 10; ++i) co_await f();
  const uint64_t before = g_allocations;
  const uint64_t t = bench::now_ns();
  for (uint64_t i = 0; i < n; ++i) co_await f();
  report_stream(name, bench::now_ns() - t, n, g_allocations - before);
}

/// Goes on in the next round of the reactor.
struct NextRound {
  bool await_ready() const noexcept { return false; }
  void await_suspend(std::coroutine_handle<> h) const { Reactor::current()->post([h] { h.resume(); }); }
  void await_resume() const noexcept {}
};
Task<int> now() { co_return 1; }
Task<int> soon() {
  co_await NextRound{};
  co_return 1;
}

void giving_up() {
  bench::section("Giving up: what a limit costs a task that ends in time");
  Loop loop(1, g_busy);
  std::stop_source stop;
  run_on(loop.dispatcher, [](std::stop_token token) -> Task<void> {
    using namespace std::chrono_literals;
    co_await each_later("a task that is ready", []() -> Task<void> { (void)co_await now(); });
    co_await each_later("  with_timeout()", []() -> Task<void> { (void)co_await with_timeout(now(), 1s); });
    co_await each_later("  with_timeout() of a Step that is ready", []() -> Task<void> { (void)co_await with_timeout(Step<int>(1), 1s); });
    co_await each_later("a task that waits a round of the reactor", []() -> Task<void> { (void)co_await soon(); });
    co_await each_later("  with_timeout()", []() -> Task<void> { (void)co_await with_timeout(soon(), 1s); });
    co_await each_later("  with_stop()", [&]() -> Task<void> { (void)co_await with_stop(soon(), token); });
    co_await each_later("  both", [&]() -> Task<void> { (void)co_await with_timeout(with_stop(soon(), token), 1s); });
  }(stop.get_token()));
}

template <typename S>
Task<void> echo(S &s) {
  std::array<std::byte, 64> buffer;
  for (;;) {
    const auto n = co_await s.read(buffer);
    if (!n || *n == 0 || !co_await s.write(std::span(buffer).first(*n))) co_return;
  }
}

void transports() {
  bench::section("64 bytes there and back between two coroutines of one thread");
  std::array<int, 2> fds{};
  if (socketpair(AF_UNIX, SOCK_STREAM, 0, fds.data()) != 0) return std::println("  no socket");
  for (const int fd : fds) (void)fcntl(fd, F_SETFL, O_NONBLOCK);
  Loop loop(1, g_busy);
  PlainTransport far(fds[1]);
  loop.dispatcher.spawn(echo(far));
  run_on(loop.dispatcher, [](int fd) -> Task<void> {
    PlainTransport near(fd);
    ITransport &t = near; // as those see it that take any transport
    std::vector<uint64_t> ns;
    std::array<std::byte, 64> message{};
    uint64_t before = 0;
    for (size_t i = 0; i < 110'000; ++i) {
      if (i == 10'000) {
        ns.clear();
        ns.reserve(100'000);
        before = g_allocations;
      }
      const uint64_t start = bench::now_ns();
      if (!co_await t.write(message)) co_return;
      const auto n = co_await t.read(message);
      if (!n || *n != message.size()) co_return std::println("  failed");
      ns.push_back(bench::now_ns() - start);
    }
    report("ITransport, PlainTransport", ns, g_allocations - before);
    (void)co_await t.close();
  }(fds[0]));

  std::array<std::byte, 32> head{};
  std::array<std::byte, 1000> body{};
  each("scattered_span: size of two parts", [&] {
    IOVec<2> v;
    v.push(head.data(), head.size());
    v.push(body.data(), body.size());
    const scattered_span s{v};
    size_t n = 0;
    for (const auto part : s) n += part.size();
    bench::do_not_optimize(n);
  });
}

void late(const char *name, std::vector<uint64_t> &ns, uint64_t allocations) { report(name, ns, allocations); }

void ticks() {
  bench::section("TickLoop: how late ticks are");
  using namespace std::chrono_literals;
  {
    TickLoop loop({.interval = 1ns, .max_catchup = 0});
    auto t = TickLoop::Clock::now();
    each("advance(), one tick that does nothing", [&] { bench::do_not_optimize(loop.advance(t += 1ns, [](TickInfo) {})); });
  }
  constexpr size_t kTicks = 4'000;
  const auto pinned = [&](const char *name, std::chrono::nanoseconds interval, std::chrono::nanoseconds spin) {
    std::vector<uint64_t> ns;
    ns.reserve(kTicks + 1);
    uint64_t allocations = 0;
    std::thread([&] {
      take_next_cpu();
      TickLoop loop({.interval = interval, .spin_window = spin});
      const uint64_t before = g_allocations;
      loop.run_pinned([&](TickInfo t) {
        ns.push_back(t.lateness_ns);
        if (ns.size() == kTicks) loop.stop();
      });
      allocations = g_allocations - before;
    }).join();
    late(name, ns, allocations);
  };
  pinned("a thread of its own, every 250 us, spins 50 us", 250us, 50us);
  pinned("a thread of its own, every 250 us, never spins", 250us, 0us);
  pinned("a thread of its own, every 250 us, always spins", 250us, 250us);
  Loop loop(1, g_busy);
  run_on(loop.dispatcher, []() -> Task<void> {
    TickLoop ticks({.interval = 1ms});
    std::vector<uint64_t> ns;
    ns.reserve(2'010);
    const uint64_t before = g_allocations;
    while (ns.size() < 2'000) {
      ticks.advance([&](TickInfo t) { ns.push_back(t.lateness_ns); });
      co_await sleep(ticks.next_sleep());
    }
    late("a coroutine, every 1 ms", ns, g_allocations - before);
  }());
}

void spans() {
  bench::section("LifecycleTracer and ConfigManager");
  const std::string name = "bench.spans." + std::to_string(getpid());
  auto tracer = tracing::LifecycleTracer::create(name, "bench", 1024);
  if (tracer) {
    auto &t = **tracer;
    const tracing::TraceContext parent = tracing::TraceContext::generate();
    const auto take = [&] { t.drain([](const tracing::SpanRecord &r) { return bench::do_not_optimize(r.status), true; }); };
    each("a span, started, sent and taken out", [&] {
      { auto span = t.start_span("GET /orders", parent); }
      take();
    });
    const tracing::TraceContext not_recorded{parent.trace_id, parent.parent_span_id, 0};
    each("a span of a trace that is not recorded", [&] { auto span = t.start_span("GET /orders", not_recorded); });
  }
  config::ConfigManager c;
  for (int i = 0; i < 100; ++i) c.set("server.option_number_" + std::to_string(i), i);
  c.set("server.port", "8080");
  c.set("server.name", "a name that is not that short");
  each("get<int>(), kept as a number", [&] { bench::do_not_optimize(c.get<int>("server.option_number_42")); });
  each("get<int>(), kept as text", [&] { bench::do_not_optimize(c.get<int>("server.port")); });
  each("get<std::string_view>()", [&] { bench::do_not_optimize(c.get<std::string_view>("server.name")); });
}

} // namespace

int main(int argc, char **argv) {
  const auto has = [&](std::string_view word) { return std::find(argv + 1, argv + argc, word) != argv + argc; };
  if (has("uring")) g_kind = ReactorKind::IoUring;
  if (has("busy")) g_busy = std::chrono::milliseconds(1);
  giving_up();
  transports();
  ticks();
  spans();
}
