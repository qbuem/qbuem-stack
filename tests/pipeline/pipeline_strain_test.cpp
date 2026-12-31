// Pipelines under load, while they change, and when things go wrong: no item may get lost or
// come twice, everything has to end, and nothing may be used after it is gone.

#include "test.hpp"

#include <qbuem/core/awaiters.hpp>
#include <qbuem/pipeline/batch_action.hpp>
#include <qbuem/pipeline/canary.hpp>
#include <qbuem/pipeline/circuit_breaker.hpp>
#include <qbuem/pipeline/dead_letter.hpp>
#include <qbuem/pipeline/dynamic_pipeline.hpp>
#include <qbuem/pipeline/dynamic_router.hpp>
#include <qbuem/pipeline/event_actions.hpp>
#include <qbuem/pipeline/health.hpp>
#include <qbuem/pipeline/idempotency.hpp>
#include <qbuem/pipeline/message_bus.hpp>
#include <qbuem/pipeline/pipeline.hpp>
#include <qbuem/pipeline/pipeline_graph.hpp>
#include <qbuem/pipeline/retry_policy.hpp>
#include <qbuem/pipeline/saga.hpp>
#include <qbuem/pipeline/slo.hpp>
#include <qbuem/pipeline/windowed_action.hpp>

#include <sys/resource.h>

#include <array>
#include <atomic>
#include <optional>
#include <chrono>
#include <map>
#include <memory>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

using namespace qbuem;
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

namespace {

struct Threads {
  explicit Threads(size_t n) : dispatcher(n), thread([this] { dispatcher.run(); }) {}
  ~Threads() {
    dispatcher.stop();
    thread.join();
  }
  /// Run a task and wait for it.
  template <typename F>
  bool run(F &&f, std::chrono::seconds limit = 60s) {
    auto done = std::make_shared<std::atomic<bool>>(false);
    dispatcher.spawn([](std::decay_t<F> body, std::shared_ptr<std::atomic<bool>> d) -> Task<void> {
      co_await body();
      d->store(true);
    }(std::forward<F>(f), done));
    const auto end = Clock::now() + limit;
    while (!done->load()) {
      if (Clock::now() > end) return false;
      std::this_thread::sleep_for(100us);
    }
    return true;
  }
  Dispatcher dispatcher;
  std::thread thread;
};

template <typename T>
using Items = std::shared_ptr<AsyncChannel<ContextualItem<T>>>;

/// Everything that comes out, until the end.
struct Collected {
  std::atomic<uint64_t> count{0};
  std::atomic<uint64_t> sum{0};
};
template <typename T>
Task<void> collect(Items<T> from, Collected &to) {
  while (auto i = co_await from->recv()) {
    to.count.fetch_add(1);
    to.sum.fetch_add(static_cast<uint64_t>(i->value));
  }
}

Task<Result<int>> same(int x) { co_return x; }

double cpu_seconds() {
  rusage u{};
  getrusage(RUSAGE_SELF, &u);
  const auto s = [](const timeval &t) { return static_cast<double>(t.tv_sec) + static_cast<double>(t.tv_usec) / 1e6; };
  return s(u.ru_utime) + s(u.ru_stime);
}

} // namespace

// ─── Nothing gets lost ──────────────────────────────────────────────────────

TEST(PipelineStrain, StaticDrainFinishesEverything) {
  Threads t(4);
  for (int round = 0; round < 30; ++round) {
    auto p = PipelineBuilder<int>{}
                 .add<int>(same, {.min_workers = 3, .channel_cap = 4})
                 .add<int>(same, {.min_workers = 2, .channel_cap = 2})
                 .add<int>(same, {.min_workers = 4, .channel_cap = 8})
                 .build();
    ASSERT_TRUE(p.start(t.dispatcher));
    Collected c;
    ASSERT_TRUE(t.run([&]() -> Task<void> {
      TaskGroup g;
      g.spawn([](auto &pipe) -> Task<Result<void>> {
        for (int i = 1; i <= 500; ++i) co_await pipe.push(i);
        co_await pipe.drain();
        co_return Result<void>{};
      }(p));
      g.spawn([](auto from, Collected &to) -> Task<Result<void>> {
        co_await collect<int>(from, to);
        co_return Result<void>{};
      }(p.output(), c));
      co_await g.join();
    }));
    ASSERT_EQ(c.count, 500u) << "round " << round;
    ASSERT_EQ(c.sum, 500u * 501 / 2);
    EXPECT_EQ(p.state(), decltype(p)::State::Stopped);
  }
}

// A node with two predecessors must not end when the first of them does.
TEST(PipelineStrain, GraphJoinWaitsForAllBranches) {
  Threads t(4);
  for (int round = 0; round < 20; ++round) {
    PipelineGraph<int> g(4);
    g.node("in", same, 2)
        .node("fast", same, 3)
        .node("slow",
              [](int x) -> Task<Result<int>> {
                if (x % 50 == 0) co_await sleep(1);
                co_return x;
              })
        .node("join", same, 2)
        .edge("in", "fast")
        .edge("in", "slow")
        .edge("fast", "join")
        .edge("slow", "join")
        .source("in")
        .sink("join");
    ASSERT_TRUE(g.validate());
    ASSERT_TRUE(g.start(t.dispatcher));
    Collected c;
    t.dispatcher.spawn(collect<int>(g.output(), c));
    ASSERT_TRUE(t.run([&]() -> Task<void> {
      for (int i = 1; i <= 200; ++i) co_await g.push(i);
      co_await g.drain();
    }));
    const auto end = Clock::now() + 10s;
    while (c.count < 400 && Clock::now() < end) std::this_thread::sleep_for(100us);
    ASSERT_EQ(c.count, 400u) << "round " << round;
    ASSERT_EQ(c.sum, 2u * 200 * 201 / 2);
  }
}

TEST(PipelineStrain, GraphConditionsAndSinkInTheMiddle) {
  Threads t(2);
  PipelineGraph<int> g;
  g.node("a", same).node("even", same).node("odd", same);
  g.edge_if("a", "even", [](const int &x) { return x % 2 == 0; });
  g.edge_if("a", "odd", [](const int &x) { return x % 2 != 0; });
  g.source("a").sink("a").sink("even"); // the odd ones end in their node
  ASSERT_TRUE(g.start(t.dispatcher));
  Collected c;
  t.dispatcher.spawn(collect<int>(g.output(), c));
  ASSERT_TRUE(t.run([&]() -> Task<void> {
    for (int i = 0; i < 100; ++i) co_await g.push(i);
    co_await g.drain();
  }));
  std::this_thread::sleep_for(20ms);
  EXPECT_EQ(c.count, 150u);

  PipelineGraph<int> cycle;
  cycle.node("x", same).node("y", same).edge("x", "y").edge("y", "x").source("x").sink("y");
  EXPECT_FALSE(cycle.validate());
  EXPECT_FALSE(cycle.start(t.dispatcher));
  PipelineGraph<int> unknown;
  unknown.node("x", same).edge("x", "nobody").source("x").sink("x");
  EXPECT_FALSE(unknown.start(t.dispatcher));
}

TEST(PipelineStrain, DynamicChangesLoseNothing) {
  Threads t(4);
  DynamicPipeline<int> p({.default_channel_cap = 8, .default_workers = 3});
  p.add_stage("first", same);
  p.add_stage("last", same);
  p.start(t.dispatcher);
  Collected c;
  t.dispatcher.spawn(collect<int>(p.output(), c));

  constexpr int kEach = 5000;
  std::atomic<int> senders{3}, round{0};
  std::atomic<uint64_t> count{0}, sum{0};
  for (int s = 0; s < 3; ++s)
    t.dispatcher.spawn([](DynamicPipeline<int> &pipe, std::atomic<int> &left, const std::atomic<int> &changes, auto &n, auto &all) -> Task<void> {
      for (int i = 1; i <= kEach || changes <= 3; ++i) { // the thread that changes them may come late
        const auto r = co_await pipe.push(i);
        EXPECT_TRUE(r);
        ++n;
        all += static_cast<uint64_t>(i);
      }
      left.fetch_sub(1);
    }(p, senders, round, count, sum));
  size_t most = 0; // coroutines: removed stages must end, however many changes there are
  while (senders > 0) {
    most = std::max(most, t.dispatcher.in_flight());
    p.add_stage("extra", same, 2, 2);
    p.hot_swap("first", [](int x) -> Task<Result<int>> { co_return x; });
    p.set_enabled("last", round % 2 == 0);
    EXPECT_TRUE(p.remove_stage(round % 3 == 0 ? "first" : "last"));
    p.add_stage(round % 3 == 0 ? "first" : "last", same, 1, 4);
    EXPECT_TRUE(p.remove_stage("extra"));
    ++round;
    std::this_thread::sleep_for(100us);
  }
  EXPECT_GT(round, 3);
  EXPECT_LT(most, 1000U);
  ASSERT_TRUE(t.run([&]() -> Task<void> { co_await p.drain(); }));
  const auto end = Clock::now() + 10s;
  while (c.count < count && Clock::now() < end) std::this_thread::sleep_for(100us);
  EXPECT_EQ(c.count, count);
  EXPECT_EQ(c.sum, sum);
}

TEST(PipelineStrain, BatchesContainEverythingOnce) {
  Threads t(3);
  std::atomic<size_t> largest{0};
  BatchAction<int, int> b(
      [&](std::vector<int> v, ActionEnv) -> Task<Result<std::vector<int>>> {
        size_t seen = largest;
        while (v.size() > seen && !largest.compare_exchange_weak(seen, v.size())) {}
        co_return v;
      },
      {.max_batch_size = 16, .max_wait_ms = 2, .workers = 3, .channel_cap = 32});
  b.start(t.dispatcher);
  Collected c;
  ASSERT_TRUE(t.run([&]() -> Task<void> {
    TaskGroup g;
    g.spawn([](auto &batch) -> Task<Result<void>> {
      for (int i = 1; i <= 5000; ++i) co_await batch.push(i);
      co_await sleep(5);
      co_await batch.push(0); // alone: goes out when the time is over
      co_await batch.drain();
      co_return Result<void>{};
    }(b));
    g.spawn([](auto from, Collected &to) -> Task<Result<void>> {
      co_await collect<int>(from, to);
      co_return Result<void>{};
    }(b.output(), c));
    co_await g.join();
  }));
  EXPECT_EQ(c.count, 5001u);
  EXPECT_EQ(c.sum, 5000u * 5001 / 2);
  EXPECT_LE(largest, 16u);
  EXPECT_GT(largest, 1u);
}

// ─── Things that go wrong ───────────────────────────────────────────────────

TEST(PipelineStrain, ErrorsAndExceptionsAreReported) {
  Threads t(2);
  std::atomic<int> errors{0};
  std::atomic<int> thrown{0};
  auto p = PipelineBuilder<int>{}
               .add<int>(
                   [](int x) -> Task<Result<int>> {
                     if (x % 3 == 0) co_return unexpected(std::make_error_code(std::errc::io_error));
                     if (x % 3 == 1) throw std::runtime_error("no");
                     co_return x;
                   },
                   {.min_workers = 2,
                    .on_error =
                        [&](std::error_code e, const Context &) {
                          (e == std::errc::io_error ? errors : thrown).fetch_add(1);
                        }})
               .build();
  ASSERT_TRUE(p.start(t.dispatcher));
  Collected c;
  t.dispatcher.spawn(collect<int>(p.output(), c));
  ASSERT_TRUE(t.run([&]() -> Task<void> {
    for (int i = 0; i < 300; ++i) co_await p.push(i);
    co_await p.drain();
  }));
  EXPECT_EQ(errors, 100);
  EXPECT_EQ(thrown, 100);
  std::this_thread::sleep_for(10ms);
  EXPECT_EQ(c.count, 100u);
}

// Pipelines are destroyed with full channels, waiting senders and busy workers.
TEST(PipelineStrain, DestroyedWhileRunning) {
  Threads t(3);
  std::atomic<int> refused{0};
  std::atomic<int> senders{0};
  for (int round = 0; round < 100; ++round) {
    auto p = std::make_unique<StaticPipeline<int, int>>(PipelineBuilder<int>{}
                                                            .add<int>(same, {.min_workers = 2, .channel_cap = 2})
                                                            .add<int>(same, {.min_workers = 2, .channel_cap = 2})
                                                            .build());
    ASSERT_TRUE(p->start(t.dispatcher)); // and nobody empties the output
    const auto in = p->input();
    for (int s = 0; s < 3; ++s) {
      senders.fetch_add(1);
      t.dispatcher.spawn([](Items<int> to, std::atomic<int> &no, std::atomic<int> &left) -> Task<void> {
        while (co_await to->send({1, {}})) {}
        no.fetch_add(1);
        left.fetch_sub(1);
      }(in, refused, senders));
    }
    std::this_thread::sleep_for(std::chrono::microseconds(round * 10));
    p.reset();
  }
  const auto end = Clock::now() + 20s;
  while (senders > 0 && Clock::now() < end) std::this_thread::sleep_for(1ms);
  EXPECT_EQ(senders, 0);
  EXPECT_EQ(refused, 300);
}

TEST(PipelineStrain, SourceThatCannotStart) {
  struct Bad {
    Result<void> init() { return unexpected(std::make_error_code(std::errc::permission_denied)); }
    Task<std::optional<const int *>> next() { co_return std::nullopt; }
  };
  Threads t(1);
  auto p = PipelineBuilder<int>{}.with_source(Bad{}).add<int>(same).build();
  const auto r = p.start(t.dispatcher);
  ASSERT_FALSE(r);
  EXPECT_EQ(r.error(), std::errc::permission_denied);
  EXPECT_EQ(p.state(), decltype(p)::State::Stopped);
  EXPECT_TRUE(p.output()->is_closed());
}

TEST(PipelineStrain, SourceToSinkDrains) {
  struct Numbers {
    int i = 0;
    int now = 0;
    Result<void> init() { return {}; }
    Task<std::optional<const int *>> next() {
      if (i == 1000) co_return std::nullopt;
      now = ++i;
      co_return &now;
    }
  };
  struct Sum {
    std::shared_ptr<std::atomic<int>> total;
    Result<void> init() { return {}; }
    Task<Result<void>> sink(const int &x) {
      total->fetch_add(x);
      if (x == 5) co_return unexpected(std::make_error_code(std::errc::io_error));
      co_return Result<void>{};
    }
  };
  Threads t(2);
  auto total = std::make_shared<std::atomic<int>>(0);
  std::atomic<int> errors{0};
  auto p = PipelineBuilder<int>{}
               .with_source(Numbers{}, 4)
               .add<int>(same)
               .with_sink(Sum{total}, [&](std::error_code, const Context &) { errors.fetch_add(1); })
               .build();
  ASSERT_TRUE(p.start(t.dispatcher));
  const auto end = Clock::now() + 20s;
  while (total->load() < 1000 * 1001 / 2 && Clock::now() < end) std::this_thread::sleep_for(100us);
  ASSERT_TRUE(t.run([&]() -> Task<void> { co_await p.drain(); }));
  EXPECT_EQ(total->load(), 1000 * 1001 / 2);
  EXPECT_EQ(errors, 1);
}

// ─── Workers ────────────────────────────────────────────────────────────────

TEST(PipelineStrain, AutoScaleGoesUpAndDown) {
  Threads t(2);
  std::atomic<size_t> most{0};
  std::atomic<size_t> number{0};
  Action<int, int> a(
      [&](int x, ActionEnv env) -> Task<Result<int>> {
        size_t seen = number;
        while (env.worker_idx > seen && !number.compare_exchange_weak(seen, env.worker_idx)) {}
        co_await sleep(1);
        co_return x;
      },
      {.min_workers = 1, .max_workers = 6, .channel_cap = 16, .auto_scale = true});
  a.start(t.dispatcher);
  std::atomic<bool> sending{true};
  t.dispatcher.spawn([](auto &action, auto &on) -> Task<void> {
    for (int i = 0; i < 600; ++i) co_await action.push(i);
    on = false;
  }(a, sending));
  while (sending) {
    most = std::max(most.load(), a.worker_count());
    std::this_thread::sleep_for(200us);
  }
  EXPECT_GT(most, 2u);
  EXPECT_LE(most, 6u);
  EXPECT_LT(number, 6u);
  // They leave with the last items, or with the next few.
  for (int i = 0; i < 40 && a.worker_count() > 1; ++i) {
    ASSERT_TRUE(t.run([&]() -> Task<void> { co_await a.push(0); }));
    std::this_thread::sleep_for(3ms);
  }
  EXPECT_EQ(a.worker_count(), 1u);
  ASSERT_TRUE(t.run([&]() -> Task<void> { co_await a.drain(); }));
}

TEST(PipelineStrain, ObserverAndSloSeeEveryItem) {
  struct Counts : PipelineObserver {
    std::atomic<int> started{0};
    std::atomic<int> done{0};
    std::atomic<int> failed{0};
    void on_item_start(std::string_view, uint64_t) override { started.fetch_add(1); }
    void on_item_done(std::string_view name, uint64_t, uint64_t) override { done.fetch_add(name == "half" ? 1 : 0); }
    void on_error(std::string_view, std::error_code) override { failed.fetch_add(1); }
  };
  Threads t(2);
  auto counts = std::make_shared<Counts>();
  std::atomic<int> violations{0};
  Action<int, int> a(
      [](int x) -> Task<Result<int>> {
        if (x % 2 != 0) co_return unexpected(std::make_error_code(std::errc::io_error));
        co_return x;
      },
      {.min_workers = 2,
       .name = "half",
       .slo = SloConfig{.error_budget = 0.4, .on_violation = [&](std::string_view) { violations.fetch_add(1); }},
       .observer = counts});
  a.start(t.dispatcher);
  ASSERT_TRUE(t.run([&]() -> Task<void> {
    for (int i = 0; i < 4096; ++i) co_await a.push(i);
    co_await a.drain();
  }));
  EXPECT_EQ(counts->started, 4096);
  EXPECT_EQ(counts->done, 2048);
  EXPECT_EQ(counts->failed, 2048);
  EXPECT_EQ(violations, 4);
  EXPECT_NEAR(a.slo()->error_rate(), 0.5, 0.01);
}

// ─── Time ───────────────────────────────────────────────────────────────────

// Stages that wait for time to pass must not keep a processor busy.
TEST(PipelineStrain, WaitingCostsNothing) {
  Threads t(1);
  DebounceAction<int> d({.gap = 200ms});
  ThrottleAction<int> th({.rate_per_sec = 5, .burst = 1});
  BatchAction<int, int> b([](std::vector<int> v, ActionEnv) -> Task<Result<std::vector<int>>> { co_return v; },
                          {.max_wait_ms = 300});
  WindowedAction<int, int, int, int> w({.size = 100ms,
                                        .key_fn = [](const int &) { return 0; },
                                        .acc_fn = [](int &a, const int &x) { a += x; },
                                        .emit_fn = [](int, int a, auto) { return a; }});
  auto debounced = std::make_shared<AsyncChannel<ContextualItem<int>>>(8);
  auto throttled = std::make_shared<AsyncChannel<ContextualItem<int>>>(8);
  auto windowed = std::make_shared<AsyncChannel<ContextualItem<int>>>(8);
  d.start(t.dispatcher, debounced);
  th.start(t.dispatcher, throttled);
  b.start(t.dispatcher);
  w.start(t.dispatcher, windowed);
  EXPECT_TRUE(d.try_push(1));
  EXPECT_TRUE(d.try_push(2));
  EXPECT_TRUE(b.try_push(1));
  EXPECT_TRUE(w.try_push(3));
  EXPECT_TRUE(w.try_push(4));
  for (int i = 0; i < 3; ++i) EXPECT_TRUE(th.try_push(i));
  const double before = cpu_seconds();
  std::this_thread::sleep_for(600ms);
  EXPECT_LT(cpu_seconds() - before, 0.3);
  auto last = debounced->try_recv();
  ASSERT_TRUE(last);
  EXPECT_EQ(last->value, 2);
  EXPECT_FALSE(debounced->try_recv());
  EXPECT_EQ(throttled->size_approx(), 3u);
  EXPECT_EQ(b.output()->size_approx(), 1u);
  // The window is given out although no other item comes. The two may have fallen into two windows.
  int sum = 0;
  while (auto i = windowed->try_recv()) sum += i->value;
  EXPECT_EQ(sum, 7);
}

TEST(PipelineStrain, ThrottleKeepsTheRate) {
  Threads t(1);
  ThrottleAction<int> th({.rate_per_sec = 20000, .burst = 10, .channel_cap = 1024});
  auto out = std::make_shared<AsyncChannel<ContextualItem<int>>>(1024);
  th.start(t.dispatcher, out);
  Collected c;
  t.dispatcher.spawn(collect<int>(out, c));
  const auto began = Clock::now();
  ASSERT_TRUE(t.run([&]() -> Task<void> {
    for (int i = 0; i < 8000; ++i) co_await th.push(i);
    co_await th.drain();
  }));
  const double seconds = std::chrono::duration<double>(Clock::now() - began).count();
  EXPECT_GT(seconds, 0.38); // 0.4 s at this rate
  EXPECT_LT(seconds, 1.5);
}

TEST(PipelineStrain, WindowsByEventTime) {
  Threads t(1);
  using Out = std::pair<int64_t, int>; // {start, sum}
  const auto at = [](int64_t ms) { return Context{}.put(EventTime{system_clock::time_point(milliseconds(ms))}); };
  const auto results = [&](WindowType type, std::vector<std::pair<int64_t, int>> items) {
    WindowedAction<int, int, int, Out> w({.type = type,
                                          .size = 100ms,
                                          .step = 50ms,
                                          .gap = 30ms,
                                          .key_fn = [](const int &) { return 0; },
                                          .acc_fn = [](int &a, const int &x) { a += x; },
                                          .emit_fn = [](int, int a, system_clock::time_point s) {
                                            return Out{duration_cast<milliseconds>(s.time_since_epoch()).count(), a};
                                          }});
    auto out = std::make_shared<AsyncChannel<ContextualItem<Out>>>(64);
    w.start(t.dispatcher, out);
    for (auto [ms, x] : items) EXPECT_TRUE(w.try_push(x, at(ms)));
    EXPECT_TRUE(t.run([&]() -> Task<void> { co_await w.drain(); }));
    std::map<int64_t, int> all;
    while (auto i = out->try_recv()) all[i->value.first] += i->value.second;
    return all;
  };
  using M = std::map<int64_t, int>;
  EXPECT_EQ(results(WindowType::Tumbling, {{0, 1}, {99, 2}, {100, 4}, {-1, 8}, {250, 16}}),
            (M{{-100, 8}, {0, 3}, {100, 4}, {200, 16}}));
  EXPECT_EQ(results(WindowType::Sliding, {{120, 1}, {149, 2}, {150, 4}}), (M{{50, 3}, {100, 7}, {150, 4}}));
  EXPECT_EQ(results(WindowType::Session, {{0, 1}, {20, 2}, {45, 4}, {200, 8}, {190, 16}}), (M{{0, 7}, {190, 24}}));
}

// ─── The parts ──────────────────────────────────────────────────────────────

TEST(PipelineStrain, StreamsEndInBothDirections) {
  Threads t(1);
  std::weak_ptr<AsyncChannel<int>> source;
  ASSERT_TRUE(t.run([&]() -> Task<void> {
    auto [numbers, to] = make_stream<int>(4);
    source = to;
    {
      auto taken = std::move(numbers) | stream_map([](int x) -> Task<Result<int>> { co_return x * 2; }) |
                   stream_take_while([](const int &x) { return x < 10; });
      int sent = 0;
      while (co_await to->send(sent)) ++sent; // refused when nobody is interested any more
      EXPECT_GE(sent, 5);
      int sum = 0;
      while (auto x = co_await taken.next()) sum += *x;
      EXPECT_EQ(sum, 0 + 2 + 4 + 6 + 8);
    }
    to.reset();

    auto [again, to2] = make_stream<int>(64);
    auto [a, b] = std::move(again).tee(2);
    for (int i = 1; i <= 10; ++i) EXPECT_TRUE(to2->try_send(i));
    to2->close();
    auto pairs = stream_zip(std::move(a), std::move(b));
    int n = 0;
    while (auto p = co_await pairs.next()) n += p->first == p->second ? 1 : 100;
    EXPECT_EQ(n, 10);

    std::vector<Stream<int>> many;
    for (int s = 0; s < 5; ++s) {
      auto [stream, ch] = make_stream<int>(8);
      for (int i = 0; i < 4; ++i) EXPECT_TRUE(ch->try_send(i));
      ch->close();
      many.push_back(std::move(stream));
    }
    auto chunks = stream_merge(std::move(many)) | stream_chunk(6);
    std::vector<size_t> sizes;
    while (auto c = co_await chunks.next()) sizes.push_back(c->size());
    EXPECT_EQ(sizes, (std::vector<size_t>{6, 6, 6, 2}));
  }));
  std::this_thread::sleep_for(10ms);
  EXPECT_TRUE(source.expired()) << "an operator still waits";
}

TEST(PipelineStrain, TaskGroupKeepsOrderAndFirstError) {
  Threads t(2);
  ASSERT_TRUE(t.run([&]() -> Task<void> {
    TaskGroup g;
    for (int i = 0; i < 20; ++i)
      g.spawn([](int n) -> Task<Result<std::unique_ptr<int>>> {
        co_await sleep((20 - n) % 5);
        co_return std::make_unique<int>(n);
      }(i));
    auto all = co_await g.join_all<std::unique_ptr<int>>();
    EXPECT_TRUE(all);
    for (int i = 0; i < 20; ++i) EXPECT_EQ(*(*all)[static_cast<size_t>(i)], i);

    TaskGroup bad;
    bad.spawn([](std::stop_token stop) -> Task<Result<void>> {
      while (!stop.stop_requested()) co_await sleep(1);
      co_return Result<void>{};
    }(bad.stop_token()));
    bad.spawn([]() -> Task<Result<void>> {
      throw std::system_error(std::make_error_code(std::errc::io_error));
      co_return Result<void>{};
    }());
    const auto r = co_await bad.join();
    EXPECT_FALSE(r);
    if (!r) EXPECT_EQ(r.error(), std::errc::io_error);
  }));
}

TEST(PipelineStrain, BusWhileSubscribersComeAndGo) {
  Threads t(3);
  auto bus = std::make_unique<MessageBus>();
  bus->start(t.dispatcher);
  std::atomic<uint64_t> handled{0};
  auto keep = bus->subscribe("t", [&](MessageBus::Msg m, Context) -> Task<Result<void>> {
    handled.fetch_add(static_cast<uint64_t>(std::any_cast<int>(m)));
    co_return Result<void>{};
  });
  auto stream = bus->subscribe_stream<int>("t", 4);
  Collected c;
  t.dispatcher.spawn([](std::shared_ptr<AsyncChannel<int>> from, Collected &to) -> Task<void> {
    while (co_await from->recv()) to.count.fetch_add(1);
  }(stream, c));
  std::atomic<bool> done{false};
  t.dispatcher.spawn([](MessageBus &b, std::atomic<bool> &d) -> Task<void> {
    for (int i = 0; i < 3000; ++i) (void)co_await b.publish("t", 1);
    d = true;
  }(*bus, done));
  while (!done) {
    auto s = bus->subscribe("t", [](MessageBus::Msg, Context) -> Task<Result<void>> { co_return Result<void>{}; });
    auto x = bus->subscribe_stream<int>("t", 1);
    auto other = bus->subscribe_stream<std::string>("t", 1);
    std::this_thread::sleep_for(50us);
    x->close();
  }
  bus->close_topic("t");
  const auto end = Clock::now() + 10s;
  while (c.count < 3000 && Clock::now() < end) std::this_thread::sleep_for(1ms);
  EXPECT_EQ(handled, 3000u);
  EXPECT_EQ(c.count, 3000u);
  bus.reset();
  keep.cancel(); // the bus is gone
}

TEST(PipelineStrain, RouterCountsWhatItDrops) {
  Threads t(1);
  AsyncChannel<int> small(2);
  AsyncChannel<int> large(64);
  AsyncChannel<int> rest(64);
  DynamicRouter<int> router(RoutingMode::AllMatch);
  router.add_route("small", small, [](const int &x) { return x < 10; }, /*blocking=*/false);
  router.add_route("even", large, [](const int &x) { return x % 2 == 0; });
  router.set_default(rest);
  size_t sent = 0;
  ASSERT_TRUE(t.run([&]() -> Task<void> {
    for (int i = 0; i < 20; ++i) sent += co_await router.route(i);
  }));
  EXPECT_EQ(router.stats("small"), (std::pair<uint64_t, uint64_t>{2, 8}));
  EXPECT_EQ(router.stats("even"), (std::pair<uint64_t, uint64_t>{10, 0}));
  EXPECT_EQ(rest.size_approx(), 5u); // 11, 13, … 19
  EXPECT_EQ(sent, 17u);
  const std::vector<int> batch{4, 5, 12, 13};
  EXPECT_EQ(router.evaluate_batch(batch), (std::vector<uint64_t>{3, 1, 2, 0}));
}

TEST(PipelineStrain, BreakerLetsFewTestsThrough) {
  std::vector<CircuitBreakerState> changes;
  CircuitBreaker *self = nullptr;
  CircuitBreaker cb({.failure_threshold = 3,
                     .success_threshold = 2,
                     .timeout = 20ms,
                     .on_state_change = [&](auto, auto to) {
                       changes.push_back(to);
                       (void)self->success_count(); // may use the breaker
                     }});
  self = &cb;
  for (int i = 0; i < 3; ++i) cb.record_failure();
  EXPECT_FALSE(cb.allow_request());
  std::this_thread::sleep_for(25ms);
  EXPECT_TRUE(cb.allow_request());
  EXPECT_TRUE(cb.allow_request());
  EXPECT_FALSE(cb.allow_request()); // two are enough for a test
  std::this_thread::sleep_for(25ms);
  EXPECT_TRUE(cb.allow_request()); // nothing was heard of them
  cb.record_success();
  cb.record_success();
  EXPECT_EQ(cb.state(), CircuitBreakerState::Closed);
  using S = CircuitBreakerState;
  EXPECT_EQ(changes, (std::vector<S>{S::Open, S::HalfOpen, S::Closed}));
}

TEST(PipelineStrain, CanaryNeedsEnoughResultsToDecide) {
  Threads t(1);
  const auto rollout = [&](int results, uint64_t min_samples) {
    CanaryRouter<int> router;
    std::atomic<int> back{0};
    std::atomic<bool> begun{false};
    router.set_stable([](int) { return true; }).set_canary([&](int) {
      begun = true;
      return false; // an error
    });
    std::thread pusher([&] {
      while (!begun) router.push(0); // until the first step is in force
      std::this_thread::sleep_for(20ms); // it also resets the counters
      for (int i = 1; i < results; ++i) router.push(0);
    });
    EXPECT_TRUE(t.run([&]() -> Task<void> {
      co_await router.start_gradual_rollout({.steps = {100},
                                             .step_duration = 1s,
                                             .min_samples = min_samples,
                                             .on_rollback = [&](std::string_view) { back.fetch_add(1); }});
    }));
    pusher.join();
    return back.load();
  };
  EXPECT_EQ(rollout(5, 100), 0);
  EXPECT_EQ(rollout(500, 100), 1);
}

TEST(PipelineStrain, ASlowCanaryIsTakenBack) {
  Threads t(1);
  CanaryRouter<int> router;
  std::atomic<bool> stop{false};
  std::string why;
  router.set_stable([](int) { std::this_thread::sleep_for(100us); return true; });
  router.set_canary([](int) { std::this_thread::sleep_for(3ms); return true; });
  std::thread pusher([&] {
    while (!stop) router.push(0);
  });
  EXPECT_TRUE(t.run([&]() -> Task<void> {
    co_await router.start_gradual_rollout({.steps = {50}, .step_duration = 10s, .min_samples = 10,
                                           .on_rollback = [&](std::string_view reason) { why = reason; }});
  }));
  stop = true;
  pusher.join();
  EXPECT_TRUE(why.starts_with("latency_ratio exceeded")) << why;
  EXPECT_EQ(router.canary_percent(), 0U);
}

TEST(PipelineStrain, RetryWaitsWithinLimits) {
  Threads t(1);
  int tries = 0;
  RetryAction<int, int> r([&](int, ActionEnv) -> Task<Result<int>> {
    ++tries;
    co_return unexpected(std::make_error_code(std::errc::io_error));
  }, {.max_attempts = 100, .base_delay = 1ms, .max_delay = 1ms, .strategy = BackoffStrategy::Jitter});
  const auto began = Clock::now();
  ASSERT_TRUE(t.run([&]() -> Task<void> { EXPECT_FALSE(co_await r(1, ActionEnv{})); }));
  EXPECT_EQ(tries, 100);
  EXPECT_GE(Clock::now() - began, 95ms);
}

// What can be a stage can also be retried, guarded and have a dead letter queue.
TEST(PipelineStrain, WrappersTakeEveryKindOfStageFunction) {
  Threads t(1);
  auto item_only = [](int x) -> Task<Result<int>> { co_return x + 1; };
  auto with_stop = [](int x, std::stop_token) -> Task<Result<int>> { co_return x + 2; };
  auto with_env = [](int x, ActionEnv) -> Task<Result<int>> { co_return x + 3; };
  auto sum_of = [&](auto make) -> Task<int> {
    auto a = make(item_only);
    auto b = make(with_stop);
    auto c = make(with_env);
    const auto ra = co_await a(0, ActionEnv{});
    const auto rb = co_await b(0, ActionEnv{});
    const auto rc = co_await c(0, ActionEnv{});
    co_return ra.value_or(100) + rb.value_or(100) + rc.value_or(100);
  };
  ASSERT_TRUE(t.run([&]() -> Task<void> {
    EXPECT_EQ(co_await sum_of([](auto fn) { return RetryAction<int, int>(fn); }), 6);
    EXPECT_EQ(co_await sum_of([](auto fn) { return make_retry_action<int, int>(fn); }), 6);
    EXPECT_EQ(co_await sum_of([](auto fn) {
      return CircuitBreakerAction<int, int>(std::make_shared<CircuitBreaker>(), fn);
    }), 6);
    EXPECT_EQ(co_await sum_of([](auto fn) {
      return DlqAction<int, int>(fn, std::make_shared<DeadLetterQueue<int>>());
    }), 6);
  }));
}

TEST(PipelineStrain, IdempotencyStoreForgetsTheOldest) {
  Threads t(1);
  InMemoryIdempotencyStore store(100);
  ASSERT_TRUE(t.run([&]() -> Task<void> {
    for (int i = 0; i < 1000; ++i) EXPECT_TRUE(co_await store.set_if_absent("k" + std::to_string(i), 60s));
    EXPECT_FALSE(co_await store.set_if_absent("k999", 60s));
    EXPECT_FALSE(co_await store.get("k0"));
    EXPECT_TRUE(co_await store.get("k950"));
    EXPECT_TRUE(co_await store.set_if_absent("now", 0s));
    EXPECT_TRUE(co_await store.set_if_absent("now", 60s));
    EXPECT_FALSE(co_await store.set_if_absent("now", 60s));
  }));
  EXPECT_EQ(store.size(), 100u);
}

TEST(PipelineStrain, SagaCompensatesAfterAnException) {
  Threads t(1);
  std::vector<std::string> undone;
  SagaOrchestrator<int> saga;
  saga.add_step({"a", [](int x) -> Task<Result<int>> { co_return x + 1; },
                 [&](int x) -> Task<void> { undone.push_back("a" + std::to_string(x)); co_return; }});
  saga.add_step({"b", [](int x) -> Task<Result<int>> { co_return x + 1; }, nullptr});
  saga.add_step({"c", [](int x) -> Task<Result<int>> { co_return x + 1; },
                 [](int) -> Task<void> { throw std::runtime_error("cannot"); co_return; }});
  saga.add_step({"d", [](int) -> Task<Result<int>> { throw std::runtime_error("no"); co_return 0; }, nullptr});
  bool thrown = false;
  ASSERT_TRUE(t.run([&]() -> Task<void> {
    try {
      (void)co_await saga.run(1);
    } catch (const std::runtime_error &) {
      thrown = true;
    }
  }));
  EXPECT_TRUE(thrown);
  EXPECT_EQ(undone, std::vector<std::string>{"a1"});
  EXPECT_EQ(saga.compensation_failures(), std::vector<std::string>{"c"});
}

TEST(PipelineStrain, RegistryFactoriesMayUseTheRegistry) {
  struct A {
    int x = 7;
  };
  struct B {
    std::shared_ptr<A> a;
  };
  ServiceRegistry parent;
  ServiceRegistry child(&parent);
  std::atomic<int> made{0};
  parent.register_factory<A>([&] {
    made.fetch_add(1);
    return std::make_shared<A>();
  });
  child.register_factory<B>([&] { return std::make_shared<B>(child.require<A>()); });
  std::vector<std::thread> threads;
  for (int i = 0; i < 8; ++i)
    threads.emplace_back([&] {
      EXPECT_EQ(child.require<B>()->a->x, 7);
      EXPECT_EQ(&child.get_or_create<std::string>(), &child.get_or_create<std::string>());
    });
  for (auto &th : threads) th.join();
  EXPECT_EQ(made, 1);
  EXPECT_THROW((void)child.require<int>(), std::out_of_range);
}

// A worker takes and hands on several items at once if they are waiting. Nobody may notice.
namespace {
std::atomic<int> g_alive{0};
template <size_t Bytes>
struct Heavy { // cannot be made without a value, and only be moved
  explicit Heavy(uint64_t v) : n(v) { ++g_alive; }
  Heavy(Heavy &&o) noexcept : n(o.n), text(std::move(o.text)) { ++g_alive; }
  Heavy &operator=(Heavy &&) = default;
  ~Heavy() { --g_alive; }
  uint64_t n;
  std::string text = "a text that is on the heap, so that a leak is found";
  std::array<char, Bytes> more{};
};
void spin(std::chrono::microseconds t) {
  for (const auto end = Clock::now() + t; Clock::now() < end;) {}
}
template <typename T>
Task<Result<T>> mixed(T x, ActionEnv) {
  if (x.n % 7 == 3) co_return std::unexpected(std::make_error_code(std::errc::invalid_argument));
  if (x.n % 11 == 5) throw std::runtime_error("no");
  if (x.n % 131 == 9) co_await sleep(20us);
  if (x.n % 1021 == 1) spin(30us); // the groups become smaller
  co_return x;
}
template <typename T>
void through_mixed_stages(size_t threads, bool stops) {
  constexpr uint64_t kN = 20'000;
  std::atomic<int> errors{0};
  {
    Threads t(threads);
    const ActionConfig cfg{.channel_cap = 64, .on_error = [&](std::error_code, const Context &) { ++errors; }};
    auto p = PipelineBuilder<T>{}.template add<T>(mixed<T>, cfg).template add<T>([](T x) { return x; }).template add<T>(mixed<T>, cfg).build();
    ASSERT_TRUE(p.start(t.dispatcher).has_value());
    uint64_t count = 0;
    uint64_t last = 0;
    bool in_order = true;
    ASSERT_TRUE(t.run([&]() -> Task<void> {
      TaskGroup g;
      g.spawn([](auto &pipe) -> Task<Result<void>> {
        for (uint64_t i = 1; i <= kN; ++i)
          if (!co_await pipe.push(T(i))) co_return Result<void>{};
        co_await pipe.drain();
        co_return Result<void>{};
      }(p));
      auto out = p.output();
      while (auto x = co_await out->recv()) {
        in_order &= x->value.n > last;
        last = x->value.n;
        if (++count == 5000 && stops) p.stop();
      }
      (void)co_await g.join();
    }));
    EXPECT_TRUE(in_order);
    if (!stops) {
      uint64_t good = 0;
      for (uint64_t i = 1; i <= kN; ++i) good += i % 7 != 3 && i % 11 != 5;
      EXPECT_EQ(count, good);
      EXPECT_EQ(static_cast<uint64_t>(errors), kN - good);
    }
    EXPECT_EQ(t.dispatcher.drain(20s), 0U); // a worker may still be asleep in mixed(): stop() alone would leave it behind, with all it has
  }
  EXPECT_EQ(g_alive, 0);
}
} // namespace

TEST(PipelineStrain, GroupsKeepOrderAndLoseNothing) {
  for (const size_t threads : {1, 4})
    for (const bool stops : {false, true}) {
      through_mixed_stages<Heavy<1>>(threads, stops);
      through_mixed_stages<Heavy<300>>(threads, stops); // fewer at once
      through_mixed_stages<Heavy<2000>>(threads, stops); // one at a time
    }
}

namespace {
/// Gives numbers from 1: at once, after a wait, or through a Task. What it has given must come out.
struct Counter {
  struct Shared {
    std::atomic<uint64_t> given{0};
    std::atomic<bool> closed{false};
  };
  std::shared_ptr<Shared> shared = std::make_shared<Shared>();
  uint64_t end = 0;
  bool throws = false;

  Result<void> init() { return {}; }
  Step<std::optional<uint64_t>> next() {
    const uint64_t n = shared->given + 1;
    if (n > end || shared->closed) {
      if (throws) throw std::runtime_error("broken");
      return std::optional<uint64_t>{};
    }
    if (n % 97 == 0) return later(shared);
    shared->given = n;
    return std::optional<uint64_t>(n);
  }
  static Task<std::optional<uint64_t>> later(std::shared_ptr<Shared> s) {
    if (s->given % 2 == 0) co_await sleep(20us);
    co_return ++s->given;
  }
  void close() { shared->closed = true; }
};
struct Adder {
  std::shared_ptr<Collected> all;
  Result<void> init() { return {}; }
  Step<Result<void>> sink(const uint64_t &x) {
    if (x != ++all->count) return std::unexpected(std::make_error_code(std::errc::bad_message)); // out of order
    all->sum += x;
    if (x % 501 == 0) return wait();
    return Result<void>{};
  }
  static Task<Result<void>> wait() {
    co_await sleep(20us);
    co_return Result<void>{};
  }
};
} // namespace

TEST(PipelineStrain, SourcesAndSinksInGroupsLoseNothing) {
  for (const size_t threads : {1, 3})
    for (const bool throws : {false, true}) {
      Threads t(threads);
      Counter from{.end = 30'000, .throws = throws};
      const auto to = std::make_shared<Collected>();
      std::atomic<int> errors{0};
      const auto count = [&](std::error_code, const Context &) { ++errors; };
      auto p = PipelineBuilder<uint64_t>{}
                   .with_source(from, 64, count)
                   .add<uint64_t>([](uint64_t x) { return x; }, {.channel_cap = 16})
                   .with_sink(Adder{to}, count)
                   .build();
      ASSERT_TRUE(p.start(t.dispatcher).has_value());
      for (const auto end = Clock::now() + 30s; to->count < 30'000 && Clock::now() < end;) std::this_thread::sleep_for(1ms);
      ASSERT_TRUE(t.run([&] { return p.drain(); }));
      EXPECT_EQ(to->count, 30'000U);
      EXPECT_EQ(to->sum, 30'000U * 30'001U / 2);
      EXPECT_EQ(errors, throws ? 1 : 0);
    }
}

TEST(PipelineStrain, DrainHandsOnWhatTheSourceHasGiven) {
  for (int round = 0; round < 50; ++round) {
    Threads t(1 + round % 3);
    Counter from{.end = ~uint64_t{0}};
    const auto to = std::make_shared<Collected>();
    auto p = PipelineBuilder<uint64_t>{}
                 .with_source(from, 32)
                 .add<uint64_t>([](uint64_t x) { return x; })
                 .with_sink(Adder{to})
                 .build();
    ASSERT_TRUE(p.start(t.dispatcher).has_value());
    while (to->count < 1000U + static_cast<uint64_t>(round) * 13) std::this_thread::yield();
    ASSERT_TRUE(t.run([&] { return p.drain(); }));
    EXPECT_EQ(to->count, from.shared->given);
  }
}

TEST(PipelineStrain, ResultsDoNotWaitForAnItemThatWaits) {
  Threads t(2);
  AsyncChannel<int> go(2);
  auto p = PipelineBuilder<int>{}
               .add<int>([&](int x, ActionEnv) -> Task<Result<int>> {
                 if (x == 100) (void)co_await go.recv();
                 co_return x;
               }, {.channel_cap = 256})
               .build();
  ASSERT_TRUE(p.start(t.dispatcher).has_value());
  int before = 0;
  int after = 0;
  ASSERT_TRUE(t.run([&]() -> Task<void> {
    for (int i = 0; i < 200; ++i) (void)co_await p.push(i);
    auto out = p.output();
    for (; before < 100; ++before) // all of those in front of it
      if (!co_await out->recv()) break;
    (void)go.try_send(1);
    for (; after < 100; ++after)
      if (!co_await out->recv()) break;
  }, 20s));
  EXPECT_EQ(before + after, 200);
}

TEST(PipelineStrain, NamesAreEscaped) {
  PipelineGraph<int> g;
  g.node("a \"quoted\"", same).node("b", same).edge_if("a \"quoted\"", "b", [](const int &) { return true; });
  EXPECT_EQ(GraphTopologyExporter::to_json(g),
            R"({"nodes":["a \"quoted\"","b"],"edges":[["a \"quoted\"","b"]]})");
  EXPECT_NE(g.to_dot().find(R"("a \"quoted\"" -> "b")"), std::string::npos);
}
