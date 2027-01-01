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

#include <qbuem/core/for_all.hpp>
#include <qbuem/pipeline/batch_action.hpp>
#include <qbuem/pipeline/canary.hpp>
#include <qbuem/pipeline/checkpoint.hpp>
#include <qbuem/pipeline/circuit_breaker.hpp>
#include <qbuem/pipeline/dead_letter.hpp>
#include <qbuem/pipeline/dynamic_router.hpp>
#include <qbuem/pipeline/event_actions.hpp>
#include <qbuem/pipeline/idempotency.hpp>
#include <qbuem/pipeline/message_bus.hpp>
#include <qbuem/pipeline/pipeline_graph.hpp>
#include <qbuem/pipeline/retry_policy.hpp>
#include <qbuem/pipeline/saga.hpp>
#include <qbuem/pipeline/slo.hpp>
#include <qbuem/pipeline/stream.hpp>
#include <qbuem/pipeline/task_group.hpp>
#include <qbuem/pipeline/windowed_action.hpp>
#include <qbuem/db/connection_pool.hpp>
#include <qbuem/io/buffered_reader.hpp>
#include <qbuem/shm/shm_bus.hpp>

#include <ranges>
#include <string>
#include <vector>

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
    const auto value = [](int v) -> Task<Result<int>> { co_return v; };
    co_await stream_of("a loop with co_await and push_back, per item", kItems, [&](int n) -> Task<void> {
      for (int i = 0; i < n; i += 100) {
        std::vector<int> all;
        all.reserve(100);
        for (int k = 0; k < 100; ++k) {
          const auto r = co_await value(k);
          if (r) all.push_back(*r);
        }
        bench::do_not_optimize(all);
      }
    });
    for (const size_t at_once : {size_t{1}, size_t{8}}) {
      const ForAllOptions o{.at_once = at_once};
      co_await stream_of(at_once == 1 ? "for_all: 100 items, one after the other, per item" : "for_all: 100 items, 8 at once, per item", kItems,
                         [&](int n) -> Task<void> {
                           for (int i = 0; i < n; i += 100) {
                             const auto r = co_await for_all(std::views::iota(0, 100), value, o);
                             bench::do_not_optimize(r);
                           }
                         });
    }
    SagaOrchestrator<int> saga;
    for (const char *step : {"a", "b", "c"})
      saga.add_step({step, [](int x) { return x + 1; }, [](int) -> Task<void> { co_return; }});
    co_await stream_of("SagaOrchestrator, 3 steps, plain functions", kItems, [&](int n) -> Task<void> {
      for (int i = 0; i < n; ++i) (void)co_await saga.run(i);
    });
    ActionEnv shared;
    co_await stream_of("SagaOrchestrator, the same with an ActionEnv", kItems, [&](int n) -> Task<void> {
      for (int i = 0; i < n; ++i) (void)co_await saga.run(i, shared);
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
    ActionEnv env;
    const auto calls = [&](const char *name, auto &f) {
      return stream_of(name, kItems, [&](int n) -> Task<void> {
        for (int i = 0; i < n; ++i) bench::do_not_optimize(co_await f(i, env));
      });
    };
    const auto twice = [](int x) { return x * 2; };
    RetryAction<int, int> retry(twice);
    co_await calls("RetryAction, the first try succeeds", retry);
    CircuitBreakerAction<int, int> guarded(std::make_shared<CircuitBreaker>(), twice);
    co_await calls("CircuitBreakerAction, closed", guarded);
    DlqAction<int, int> kept(twice, std::make_shared<DeadLetterQueue<int>>());
    co_await calls("DlqAction, the first try succeeds", kept);
    DlqAction<int, int> lost([](int) -> Result<int> { return std::unexpected(std::make_error_code(std::errc::io_error)); },
                             std::make_shared<DeadLetterQueue<int>>(DeadLetterQueue<int>::Config{.max_size = 1000}), 1);
    co_await calls("DlqAction, a failure", lost);

    AsyncChannel<int> even(1024);
    AsyncChannel<int> all(1024);
    DynamicRouter<int> router;
    router.add_route("even", even, [](int x) { return x % 2 == 0; });
    router.add_route("all", all);
    co_await stream_of("DynamicRouter::route, 2 routes, and take it out", kItems, [&](int n) -> Task<void> {
      for (int i = 0; i < n; ++i) {
        (void)co_await router.route(i);
        while (even.try_recv()) {}
        while (all.try_recv()) {}
      }
    });

    /// Has it all already.
    struct Memory {
      std::string text;
      size_t at = 0;
      Task<Result<size_t>> read(std::span<std::byte> to) {
        const size_t n = std::min(to.size(), text.size() - at);
        std::memcpy(to.data(), text.data() + at, n);
        at = at + n == text.size() ? 0 : at + n;
        co_return n;
      }
    } memory;
    for (int i = 0; i < 1024; ++i) memory.text += "a line of 31 characters, and so\n";
    BufferedReader reader(memory);
    co_await stream_of("BufferedReader::read_line, 32 bytes", kItems, [&](int n) -> Task<void> {
      for (int i = 0; i < n; ++i) (void)co_await reader.read_line();
    });

    shm::SHMBus bus;
    (void)bus.declare<int>("bench.bus", shm::TopicScope::SYSTEM_WIDE);
    if (auto sub = bus.subscribe<int>("bench.bus")) {
      co_await stream_of("SHMBus: publish and recv, system wide", kItems, [&](int n) -> Task<void> {
        for (int i = 0; i < n; ++i) {
          (void)co_await bus.publish("bench.bus", i);
          (void)co_await sub->recv();
        }
      });
    }
    (void)shm::SHMChannel<int>::unlink("bench.bus");

    struct Connection final : db::IConnection {
      [[nodiscard]] db::ConnectionState state() const noexcept override { return db::ConnectionState::Idle; }
      Step<Result<std::unique_ptr<db::IStatement>>> prepare(std::string_view) override { co_return nullptr; }
      Step<Result<std::unique_ptr<db::IResultSet>>> query(std::string_view, std::span<const db::Value>) override { co_return nullptr; }
      Step<Result<std::unique_ptr<db::ITransaction>>> begin(db::IsolationLevel) override { co_return nullptr; }
      Step<Result<void>> close() override { co_return Result<void>{}; }
      Step<bool> ping() override { co_return true; }
    };
    db::ConnectionPool pool([]() -> Task<Result<std::unique_ptr<db::IConnection>>> { co_return std::make_unique<Connection>(); });
    co_await stream_of("ConnectionPool: acquire and give back", kItems, [&](int n) -> Task<void> {
      for (int i = 0; i < n; ++i) (void)co_await pool.acquire();
    });
  }(d));

  PipelineGraph<int> graph(1024);
  graph.node("a", [](int x) { return x + 1; }).node("b", [](int x) { return x * 2; }).node("c", [](int x) { return x - 1; });
  graph.edge("a", "b").edge("a", "c").source("a").sink("b").sink("c");
  if (!graph.start(d)) return 1;
  run_on(d, [](PipelineGraph<int> &g) -> Task<void> {
    const auto out = g.output();
    co_await stream_of("PipelineGraph: one node, then two, both a sink", kItems, [&](int n) -> Task<void> {
      int got = 0;
      for (int i = 0; i < n; ++i) {
        (void)co_await g.push(i);
        while (out->try_recv()) ++got;
      }
      for (; got < 2 * n; ++got) (void)co_await out->recv();
    });
    co_await g.drain();
  }(graph));
}
