/**
 * @file bench/bench_stages.cpp
 * @brief The parts of a pipeline besides plain stages: streams, batches, windows, groups, sagas, filters.
 *
 *     bench_stages [uring]
 *
 * All on one reactor thread, so that the numbers are what the parts cost and not what waking up a
 * thread costs (see bench_latency for that).
 */
#include "bench_loop.hpp"

#include <qbuem/pipeline/batch_action.hpp>
#include <qbuem/pipeline/canary.hpp>
#include <qbuem/pipeline/checkpoint.hpp>
#include <qbuem/pipeline/event_actions.hpp>
#include <qbuem/pipeline/idempotency.hpp>
#include <qbuem/pipeline/saga.hpp>
#include <qbuem/pipeline/slo.hpp>
#include <qbuem/pipeline/stream.hpp>
#include <qbuem/pipeline/task_group.hpp>
#include <qbuem/pipeline/windowed_action.hpp>

#include <string>

using namespace qbuem;

namespace {

constexpr int kItems = 400'000;

/// Measure `body(n)` once to warm up and once for the report.
template <typename Body>
Task<void> stream_of(const char *name, int n, Body body) {
  co_await body(n / 10);
  const uint64_t a = g_allocations.load();
  const uint64_t t = bench::now_ns();
  co_await body(n);
  report_stream(name, bench::now_ns() - t, static_cast<uint64_t>(n), g_allocations.load() - a);
}

Task<void> fill(std::shared_ptr<AsyncChannel<int>> to, int n) {
  for (int i = 0; i < n; ++i)
    if (!co_await to->send(i)) co_return;
  to->close();
}

template <typename Make>
Task<void> streams(const char *name, Make make) {
  co_await stream_of(name, kItems, [&](int n) -> Task<void> {
    auto [in, channel] = make_stream<int>();
    auto out = make(std::move(in));
    detail::start_here(fill(std::move(channel), n));
    while (auto x = co_await out.next()) bench::do_not_optimize(*x);
  });
}

/// A stage with channels: send all, and take the results as they come.
template <typename Stage, typename In>
Task<void> through(const char *name, Dispatcher &d, Stage &stage, int n, In make) {
  using T = decltype(make(0));
  auto out = std::make_shared<AsyncChannel<ContextualItem<int>>>(1024);
  stage.start(d, out);
  co_await stream_of(name, n, [&](int count) -> Task<void> {
    int got = 0;
    for (int i = 0; i < count; ++i) {
      if (!stage.input()->try_send(ContextualItem<T>{make(i), {}})) {
        (void)co_await stage.input()->send(ContextualItem<T>{make(i), {}});
      }
      while (auto r = out->try_recv()) ++got;
    }
    while (got < count)
      if (co_await out->recv()) ++got;
  });
  stage.stop();
}

} // namespace

int main(int argc, char **argv) {
  for (int i = 1; i < argc; ++i)
    if (std::string_view(argv[i]) == "uring") g_kind = ReactorKind::IoUring;
  Loop loop;
  Dispatcher &d = loop.dispatcher;

  bench::section("Streams, one thread");
  run_on(d, [](Dispatcher &) -> Task<void> {
    co_await streams("no operator", [](Stream<int> s) { return s; });
    co_await streams("stream_filter", [](Stream<int> s) { return std::move(s) | stream_filter([](const int &) { return true; }); });
    co_await streams("stream_map, a coroutine", [](Stream<int> s) {
      return std::move(s) | stream_map([](int x) -> Task<Result<int>> { co_return x + 1; });
    });
    co_await streams("stream_map, a plain function", [](Stream<int> s) { return std::move(s) | stream_map([](int x) { return x + 1; }); });
    co_await streams("map | filter | scan | take_while", [](Stream<int> s) {
      return std::move(s) | stream_map([](int x) { return x + 1; }) |
             stream_filter([](const int &) { return true; }) | stream_scan(0, [](int &a, int x) { return a += x & 1; }) |
             stream_take_while([](const int &) { return true; });
    });
    co_await streams("stream_chunk(64)", [](Stream<int> s) {
      return std::move(s) | stream_chunk(64);
    });
  }(d));

  bench::section("Stages with one worker, one thread");
  run_on(d, [](Dispatcher &dispatcher) -> Task<void> {
    BatchAction<int, int> batch([](std::vector<int> v, ActionEnv) -> Task<Result<std::vector<int>>> { co_return std::move(v); },
                                {.max_batch_size = 64, .max_wait_ms = 1});
    co_await through("BatchAction, 64 items", dispatcher, batch, kItems, [](int i) { return i; });
    ThrottleAction<int> throttle({.rate_per_sec = 1'000'000'000, .burst = 1000});
    co_await through("ThrottleAction, not at its limit", dispatcher, throttle, kItems, [](int i) { return i; });
    ScatterGatherAction<int, int, int, int> parts([](int x) { return std::vector<int>(4, x); }, [](int x) { return x; },
                                                  [](int, std::vector<int> r) { return static_cast<int>(r.size()); });
    co_await through("ScatterGatherAction, 4 parts", dispatcher, parts, kItems / 4, [](int i) { return i; });
  }(d));
  run_on(d, [](Dispatcher &dispatcher) -> Task<void> {
    using Window = WindowedAction<int, int, int64_t, int>;
    Window window({.type = WindowType::Sliding, .size = milliseconds(1000), .step = milliseconds(250),
                   .key_fn = [](const int &x) { return x & 63; }, .acc_fn = [](int64_t &a, const int &x) { a += x; },
                   .emit_fn = [](int, int64_t a, system_clock::time_point) { return static_cast<int>(a); }});
    window.start(dispatcher);
    co_await stream_of("WindowedAction, sliding, in 4 windows, 64 keys", kItems, [&](int n) -> Task<void> {
      for (int i = 0; i < n; ++i) (void)co_await window.input()->send(ContextualItem<int>{i, {}});
      while (window.input()->size_approx() != 0) co_await sleep(1);
    });
    window.stop();
  }(d));

  bench::section("Calls");
  run_on(d, [](Dispatcher &) -> Task<void> {
    co_await stream_of("TaskGroup: spawn 8 and join, per task", kItems, [](int n) -> Task<void> {
      for (int i = 0; i < n; i += 8) {
        TaskGroup g;
        for (int k = 0; k < 8; ++k) g.spawn([]() -> Task<Result<void>> { co_return Result<void>{}; }());
        (void)co_await g.join();
      }
    });
    co_await stream_of("TaskGroup: 8 values and join_all, per task", kItems, [](int n) -> Task<void> {
      for (int i = 0; i < n; i += 8) {
        TaskGroup g;
        for (int k = 0; k < 8; ++k) g.spawn([](int v) -> Task<Result<int>> { co_return v; }(k));
        auto r = co_await g.join_all<int>();
        bench::do_not_optimize(r);
      }
    });
    SagaOrchestrator<int> saga;
    for (const char *step : {"a", "b", "c"})
      saga.add_step({step, [](int x) { return x + 1; }, [](int) -> Task<void> { co_return; }});
    co_await stream_of("SagaOrchestrator, 3 steps, plain functions", kItems, [&](int n) -> Task<void> {
      for (int i = 0; i < n; ++i) (void)co_await saga.run(i);
    });
    IdempotencyFilter<int> once(std::make_shared<InMemoryIdempotencyStore>(100'000));
    std::vector<ActionEnv> envs;
    for (int i = 0; i < 1000; ++i) {
      ActionEnv env;
      env.ctx = Context{}.put(IdempotencyKey{"order-0000000000000000-" + std::to_string(i)});
      envs.push_back(std::move(env));
    }
    co_await stream_of("IdempotencyFilter, a key it knows", kItems, [&](int n) -> Task<void> {
      for (int i = 0; i < n; ++i) (void)co_await once.process(i, envs[static_cast<size_t>(i) % envs.size()]);
    });
    CanaryRouter<int> canary;
    canary.set_stable([](int) { return true; }).set_canary([](int) { return true; }).set_canary_percent(10);
    co_await stream_of("CanaryRouter::push", kItems, [&](int n) -> Task<void> {
      for (int i = 0; i < n; ++i) (void)canary.push(i);
      co_return;
    });
    ErrorBudgetTracker slo({}, "bench");
    co_await stream_of("ErrorBudgetTracker::record_success", kItems, [&](int n) -> Task<void> {
      for (int i = 0; i < n; ++i) slo.record_success(microseconds(i & 1023));
      co_return;
    });
    InMemoryCheckpointStore store;
    co_await stream_of("InMemoryCheckpointStore::save", kItems, [&](int n) -> Task<void> {
      for (int i = 0; i < n; ++i) (void)co_await store.save("a-pipeline-with-a-long-name", static_cast<uint64_t>(i), "{}");
    });
  }(d));
}
