/**
 * @file bench/bench_signals.cpp
 * @brief `bench_signals [uring]`: signals with rates of their own, recordings, checkpoints on the disk, and threads that go first.
 *
 * The last part keeps all CPUs busy for about ten seconds, to see what that does to threads that wait for each other.
 */
#include "bench_loop.hpp"

#include <qbuem/pipeline/file_checkpoint.hpp>
#include <qbuem/pipeline/signals.hpp>

#include <filesystem>
#include <latch>
#include <string>
#include <unistd.h>

using namespace qbuem;
using namespace std::chrono_literals;

namespace {

using At = std::chrono::steady_clock::time_point;

/// Three other signals, of which one is ten times as fast as the leading one.
void align(const char *name, AlignOptions options) {
  Align<double, double, double, double> a(options);
  constexpr int kMoments = 1'000'000;
  uint64_t before = 0;
  uint64_t begin = 0;
  uint64_t values = 0;
  uint64_t given = 0;
  for (int i = 0; i < kMoments + kMoments / 10; ++i) {
    if (i == kMoments / 10) {
      before = g_allocations;
      begin = bench::now_ns();
      values = given = 0;
    }
    const At t(std::chrono::milliseconds(10LL * i));
    a.lead({t, 1.0});
    a.other<0>({t + 1ms, 1.0});
    a.other<1>({t + 2ms, 2.0});
    for (int k = 0; k < 10; ++k) a.other<2>({t + std::chrono::milliseconds(k), 3.0});
    values += 13;
    while (auto m = a.take()) {
      bench::do_not_optimize(*m);
      ++given;
    }
  }
  report_stream(name, bench::now_ns() - begin, values, g_allocations - before);
  if (given + 100 < kMoments) std::println("  ONLY {} MOMENTS", given);
}

void signals() {
  align("Align, 4 signals, the nearest, per value", {});
  align("Align, 4 signals, computed in between, per value", {.pick = Pick::Between});
  align("Align, the same, values up to 5 ms out of order", {.pick = Pick::Between, .out_of_order = 5ms});
  SignalWatch watch({1s, 1s, 1s}, [](const SignalWatch::Change &) {});
  At t = std::chrono::steady_clock::now();
  bench::run("SignalWatch::seen", 10'000, 10'000'000, [&] { watch.seen(1, t += 1ns); }).print();
  bench::run("SignalWatch::look, 3 signals", 10'000, 10'000'000, [&] { watch.look(t); }).print();
}

/// Items that are 1 ms apart: how late each is.
Task<void> replay() {
  struct EveryMillisecond {
    int i = 0;
    static Result<void> init() { return {}; }
    Step<std::optional<Timed<int>>> next() {
      ++i;
      return i <= 2000 ? std::optional(Timed<int>{At(std::chrono::milliseconds(i)), i}) : std::nullopt;
    }
  };
  const auto at = [](const Timed<int> &v) { return v.at; };
  Replay paced(EveryMillisecond{}, at);
  (void)paced.init();
  std::vector<uint64_t> late;
  const uint64_t before = g_allocations;
  uint64_t begin = 0;
  while (auto v = co_await paced.next()) {
    const uint64_t now = bench::now_ns();
    if (v->value == 1) begin = now;
    late.push_back(now - std::min(now, begin + static_cast<uint64_t>(v->value - 1) * 1'000'000));
  }
  report("Replay, an item each ms: how late it is", late, g_allocations - before);
}

Task<void> checkpoints(std::string dir) {
  const auto save = [](const char *name, ICheckpointStore &store, uint64_t n) -> Task<void> {
    std::vector<uint64_t> ns;
    const uint64_t before = g_allocations;
    for (uint64_t i = 0; i < n; ++i) {
      const uint64_t t = bench::now_ns();
      (void)co_await store.save("readings", i, "{\"at\":\"somewhere\"}");
      ns.push_back(bench::now_ns() - t);
    }
    report(name, ns, g_allocations - before);
  };
  FileCheckpointStore quick(dir, false);
  co_await save("FileCheckpointStore::save, not waiting for the disk", quick, 5000);
  FileCheckpointStore safe(dir);
  co_await save("FileCheckpointStore::save, on the disk", safe, 200);
}

/// Two threads that sleep and wake each other, while as many as there are CPUs compute.
void busy_machine(const char *name, bool load, bool realtime) {
  std::atomic<bool> stop{false};
  std::vector<std::thread> others;
  for (unsigned i = 0; load && i < std::thread::hardware_concurrency(); ++i)
    others.emplace_back([&] {
      while (!stop.load(std::memory_order_relaxed)) bench::clobber_memory();
    });
  std::vector<uint64_t> ns;
  std::error_code refused;
  {
    Dispatcher a(1, g_kind);
    Dispatcher b(1, g_kind);
    if (realtime) {
      a.set_realtime({});
      b.set_realtime({});
    }
    std::thread ta([&] { a.run(); });
    std::thread tb([&] { b.run(); });
    AsyncChannel<uint64_t> ping(64);
    AsyncChannel<uint64_t> pong(64);
    std::latch ended(1);
    b.spawn([](AsyncChannel<uint64_t> &in, AsyncChannel<uint64_t> &out, std::latch &l) -> Task<void> {
      while (auto v = co_await in.recv()) (void)co_await out.send(*v);
      l.count_down();
    }(ping, pong, ended));
    run_on(a, [](AsyncChannel<uint64_t> &out, AsyncChannel<uint64_t> &in, std::vector<uint64_t> &to) -> Task<void> {
      for (int i = 0; i < 1500; ++i) {
        co_await sleep(1);
        const uint64_t t = bench::now_ns();
        (void)co_await out.send(t);
        (void)co_await in.recv();
        to.push_back(bench::now_ns() - t);
      }
    }(ping, pong, ns));
    refused = a.realtime_error();
    ping.close();
    ended.wait();
    a.stop();
    b.stop();
    ta.join();
    tb.join();
  }
  stop = true;
  for (auto &t : others) t.join();
  if (refused) return std::println("  {}: {}", name, refused.message());
  report(name, ns, 0);
  std::println("  {:<52} max {:8.2f} us", "", static_cast<double>(ns.back()) / 1000);
}

} // namespace

int main(int argc, char **argv) {
  if (argc > 1 && std::string_view(argv[1]) == "uring") g_kind = ReactorKind::IoUring;
  bench::section("Signals with rates of their own");
  signals();
  const std::string dir = (std::filesystem::temp_directory_path() / ("qbuem-bench-" + std::to_string(::getpid()))).string();
  {
    Loop loop;
    run_on(loop.dispatcher, replay());
    bench::section("Checkpoints");
    run_on(loop.dispatcher, checkpoints(dir));
  }
  std::filesystem::remove_all(dir);
  bench::section("There and back between two threads that sleep in between");
  busy_machine("the machine has nothing else to do", false, false);
  busy_machine("the same, set_realtime()", false, true);
  busy_machine("all CPUs are busy", true, false);
  busy_machine("all CPUs are busy, set_realtime()", true, true);
}
