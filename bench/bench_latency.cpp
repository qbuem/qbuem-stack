/**
 * @file bench/bench_latency.cpp
 * @brief `bench_latency [uring]`: how long an item takes through pipelines, buses and channels, and how often memory is allocated for it.
 *
 * "alone": the next item is sent when the one before has arrived. "stream": as many as fit are on the way.
 */
#include "bench_common.hpp"

#include <qbuem/core/dispatcher.hpp>
#include <qbuem/core/timer_wheel.hpp>
#include <qbuem/pipeline/dynamic_pipeline.hpp>
#include <qbuem/pipeline/message_bus.hpp>
#include <qbuem/pipeline/priority_channel.hpp>
#include <qbuem/pipeline/spsc_channel.hpp>
#include <qbuem/pipeline/static_pipeline.hpp>
#include <qbuem/shm/shm_channel.hpp>

#include <atomic>
#include <cstdlib>
#include <latch>
#include <new>
#include <thread>
#include <vector>

namespace {
std::atomic<uint64_t> g_allocations{0};
} // namespace

void *operator new(size_t n) {
  g_allocations.fetch_add(1, std::memory_order_relaxed);
  if (void *p = std::malloc(n)) return p;
  throw std::bad_alloc();
}
void operator delete(void *p) noexcept { std::free(p); }
void operator delete(void *p, size_t) noexcept { std::free(p); }

using namespace qbuem;

namespace {

/// Runs a coroutine on the dispatcher and waits for its end.
void run_on(Dispatcher &d, Task<void> work) {
  std::latch done(1);
  d.spawn([](Task<void> w, std::latch &l) -> Task<void> {
    co_await w;
    l.count_down();
  }(std::move(work), done));
  done.wait();
}

ReactorKind g_kind = ReactorKind::Default;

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
  Dispatcher dispatcher;
  std::thread thread;
};

void report(const char *name, std::vector<uint64_t> &ns, uint64_t allocations) {
  std::sort(ns.begin(), ns.end());
  const auto at = [&](double q) { return static_cast<double>(ns[static_cast<size_t>(q * static_cast<double>(ns.size() - 1))]) / 1000; };
  std::println("  {:<52} p50 {:8.2f} us  p99 {:8.2f}  p99.9 {:8.2f}  {:5.2f} allocations", name, at(0.5), at(0.99),
               at(0.999), static_cast<double>(allocations) / static_cast<double>(ns.size()));
}
void report_stream(const char *name, uint64_t ns, uint64_t items, uint64_t allocations) {
  std::println("  {:<52} {:8.1f} ns per item  {:11.0f} items/s  {:5.2f} allocations", name,
               static_cast<double>(ns) / static_cast<double>(items),
               static_cast<double>(items) * 1e9 / static_cast<double>(ns),
               static_cast<double>(allocations) / static_cast<double>(items));
}

constexpr size_t kAlone = 100'000;
constexpr size_t kStream = 1'000'000;

Task<Result<uint64_t>> add_one(uint64_t v) { co_return v + 1; }

/// `in` and `out` are channels of items.
template <typename In, typename Out>
Task<void> alone(const char *name, In in, Out out) {
  std::vector<uint64_t> ns;
  ns.reserve(kAlone);
  uint64_t before = 0;
  for (size_t i = 0; i < kAlone + kAlone / 10; ++i) {
    if (i == kAlone / 10) before = g_allocations;
    const uint64_t t = bench::now_ns();
    (void)co_await in->send({i, {}});
    (void)co_await out->recv();
    if (i >= kAlone / 10) ns.push_back(bench::now_ns() - t);
  }
  report(name, ns, g_allocations - before);
}
template <typename In, typename Out>
Task<void> stream(const char *name, Dispatcher &d, In in, Out out) {
  const uint64_t before = g_allocations;
  const uint64_t t = bench::now_ns();
  d.spawn([](In to) -> Task<void> {
    for (size_t i = 0; i < kStream; ++i) (void)co_await to->send({i, {}});
  }(in));
  for (size_t i = 0; i < kStream; ++i) (void)co_await out->recv();
  report_stream(name, bench::now_ns() - t, kStream, g_allocations - before);
}

uint64_t add_one_now(uint64_t v) { return v + 1; }

template <int Stages, typename Builder>
auto stages(Builder b) {
  if constexpr (Stages == 0) return b.build();
  else return stages<Stages - 1>(b.template add<uint64_t>(add_one));
}

template <int Stages>
void static_pipeline(size_t threads) {
  Loop loop(threads);
  auto p = stages<Stages>(PipelineBuilder<uint64_t>{});
  (void)p.start(loop.dispatcher);
  const std::string name = std::format("StaticPipeline, {} stages, {} threads", Stages, threads);
  run_on(loop.dispatcher, alone((name + ", alone").c_str(), p.input(), p.output()));
  run_on(loop.dispatcher, stream((name + ", stream").c_str(), loop.dispatcher, p.input(), p.output()));
}

void plain_functions() {
  {
    Loop loop;
    auto p = PipelineBuilder<uint64_t>{}.add(add_one_now).add(add_one_now).add(add_one_now).add(add_one_now).build();
    (void)p.start(loop.dispatcher);
    run_on(loop.dispatcher, alone("StaticPipeline, 4 stages, plain functions, alone", p.input(), p.output()));
    run_on(loop.dispatcher, stream("StaticPipeline, 4 stages, plain functions, stream", loop.dispatcher, p.input(), p.output()));
  }
  Loop loop;
  auto p = PipelineBuilder<uint64_t>{}.add(chain(add_one_now, add_one_now, add_one_now, add_one_now)).build();
  (void)p.start(loop.dispatcher);
  run_on(loop.dispatcher, alone("StaticPipeline, chain() of 4 in 1 stage, alone", p.input(), p.output()));
  run_on(loop.dispatcher, stream("StaticPipeline, chain() of 4 in 1 stage, stream", loop.dispatcher, p.input(), p.output()));
}

void dynamic_pipeline() {
  Loop loop;
  DynamicPipeline<uint64_t> p;
  for (const char *name : {"a", "b", "c", "d"}) p.add_stage(name, add_one);
  p.start(loop.dispatcher);
  run_on(loop.dispatcher, [](DynamicPipeline<uint64_t> &pipe) -> Task<void> {
    std::vector<uint64_t> ns;
    ns.reserve(kAlone);
    const uint64_t before = g_allocations;
    const auto out = pipe.output();
    for (size_t i = 0; i < kAlone; ++i) {
      const uint64_t t = bench::now_ns();
      (void)co_await pipe.push(i);
      (void)co_await out->recv();
      ns.push_back(bench::now_ns() - t);
    }
    report("DynamicPipeline, 4 stages, 1 thread, alone", ns, g_allocations - before);
  }(p));
}

void message_bus() {
  Loop loop;
  MessageBus bus;
  bus.start(loop.dispatcher);
  const auto channel = bus.subscribe_stream<uint64_t>("topic");
  bench::run("MessageBus::try_publish, one stream, and recv", 10'000, 2'000'000, [&] {
    (void)bus.try_publish("topic", uint64_t{1});
    bench::do_not_optimize(channel->try_recv());
  }).print();
  const uint64_t before = g_allocations;
  for (int i = 0; i < 1000; ++i) {
    (void)bus.try_publish("topic", uint64_t{1});
    (void)channel->try_recv();
  }
  std::println("  {:<52} {:.2f}", "allocations", static_cast<double>(g_allocations - before) / 1000);
}

void small_parts() {
  PriorityChannel<uint64_t> priority(1024);
  bench::run("PriorityChannel: try_send and try_recv", 10'000, 5'000'000, [&] {
    (void)priority.try_send(1, Priority::Low);
    bench::do_not_optimize(priority.try_recv());
  }).print();
  TimerWheel wheel;
  bench::run("TimerWheel: schedule and cancel", 10'000, 5'000'000, [&] {
    const auto id = wheel.schedule(5000, [] {});
    bench::do_not_optimize(wheel.cancel(id));
  }).print();
}

/// A round trip between two threads: each waits for the other.
template <typename Ping, typename Pong>
void between(const char *name, Ping &ping, Pong &pong, size_t rounds, int pause_us,
             std::chrono::nanoseconds busy = {}) {
  Loop a(1, busy);
  Loop b(1, busy);
  std::latch ended(1);
  b.dispatcher.spawn([](Ping &in, Pong &out, std::latch &l) -> Task<void> {
    while (auto v = co_await in.recv()) (void)co_await out.send(uint64_t{1});
    l.count_down();
  }(ping, pong, ended));
  run_on(a.dispatcher, [](const char *n, Ping &out, Pong &in, size_t count, int pause) -> Task<void> {
    std::vector<uint64_t> ns;
    ns.reserve(count);
    const uint64_t before = g_allocations;
    for (size_t i = 0; i < count; ++i) {
      if (pause != 0) co_await sleep(pause / 1000);
      const uint64_t t = bench::now_ns();
      const uint64_t one = 1;
      (void)co_await out.send(one);
      (void)co_await in.recv();
      ns.push_back(bench::now_ns() - t);
    }
    report(n, ns, g_allocations - before);
  }(name, ping, pong, rounds, pause_us));
  ping.close();
  ended.wait();
}

void threads() {
  {
    AsyncChannel<uint64_t> ping(64), pong(64);
    between("AsyncChannel, there and back", ping, pong, 50'000, 0);
  }
  {
    AsyncChannel<uint64_t> ping(64), pong(64);
    between("AsyncChannel, there and back, after 2 ms idle", ping, pong, 1'000, 2000);
  }
  {
    AsyncChannel<uint64_t> ping(64), pong(64);
    between("AsyncChannel, set_busy_poll(50 us)", ping, pong, 50'000, 0, std::chrono::microseconds(50));
  }
  {
    AsyncChannel<uint64_t> ping(64), pong(64);
    between("AsyncChannel, after 2 ms idle, set_busy_poll(5 ms)", ping, pong, 1'000, 2000, std::chrono::milliseconds(5));
  }
  const auto shm = [](const char *name, std::chrono::nanoseconds spin, size_t rounds, int pause,
                      std::chrono::nanoseconds busy = {}) {
    auto ping = shm::SHMChannel<uint64_t>::create("qbuem_lat_a", 64);
    auto pong = shm::SHMChannel<uint64_t>::create("qbuem_lat_b", 64);
    if (!ping || !pong) return std::println("  {}: no shared memory", name);
    (*ping)->set_spin(spin);
    (*pong)->set_spin(spin);
    between(name, **ping, **pong, rounds, pause, busy);
    (void)shm::SHMChannel<uint64_t>::unlink("qbuem_lat_a");
    (void)shm::SHMChannel<uint64_t>::unlink("qbuem_lat_b");
  };
  using namespace std::chrono_literals;
  shm("SHMChannel, there and back", 0ns, 50'000, 0);
  shm("SHMChannel, there and back, after 2 ms idle", 0ns, 1'000, 2000);
  shm("SHMChannel, set_busy_poll(50 us)", 0ns, 50'000, 0, 50us);
  shm("SHMChannel, after 2 ms idle, set_busy_poll(5 ms)", 0ns, 1'000, 2000, 5ms);
  shm("SHMChannel, there and back, set_spin(50 us)", 50us, 50'000, 0);
}

} // namespace

int main(int argc, char **argv) {
  if (argc > 1 && std::string_view(argv[1]) == "uring") g_kind = ReactorKind::IoUring;
  bench::section("Through a pipeline");
  static_pipeline<1>(1);
  static_pipeline<4>(1);
  static_pipeline<4>(4);
  plain_functions();
  dynamic_pipeline();
  bench::section("Smaller parts");
  message_bus();
  small_parts();
  bench::section("Between two threads that sleep in between");
  threads();
}
