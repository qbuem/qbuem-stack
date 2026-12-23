// What a stage's function may look like, chain(), and that plain functions allocate nothing.
#include <qbuem/core/dispatcher.hpp>
#include <qbuem/pipeline/circuit_breaker.hpp>
#include <qbuem/pipeline/dynamic_pipeline.hpp>
#include <qbuem/pipeline/pipeline_graph.hpp>
#include <qbuem/pipeline/retry_policy.hpp>
#include <qbuem/pipeline/static_pipeline.hpp>

#include <gtest/gtest.h>

#include <atomic>
#include <future>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>

using namespace qbuem;
using namespace std::chrono_literals;

namespace {

struct Loop {
  explicit Loop(size_t n = 1) : d(n), t([this] { d.run(); }) {}
  ~Loop() { d.stop(); }
  Dispatcher d;
  std::jthread t;
};

/// Runs it on a reactor and gives its result.
template <typename T>
T run(Loop &loop, Task<T> task) {
  std::promise<T> result;
  auto got = result.get_future();
  loop.d.spawn([](Task<T> t, std::promise<T> &p) -> Task<void> { p.set_value(co_await t); }(std::move(task), result));
  return got.get();
}

template <typename In, typename Out>
Task<Result<Out>> call(const StageFn<In, Out> &fn, In in, ActionEnv env = {}) {
  co_return co_await fn(std::move(in), env);
}

std::error_code broken() { return std::make_error_code(std::errc::io_error); }

int twice(int v) { return 2 * v; }
Result<int> positive(int v) {
  if (v <= 0) return unexpected(broken());
  return v;
}
Task<Result<int>> later(int v) {
  co_await sleep(1);
  co_return v + 1;
}
std::string text(int v) { return std::to_string(v); }

static_assert(ActionFn<decltype(&twice), int, int> && ActionFn<decltype(&positive), int, int> &&
              ActionFn<decltype(&later), int, int> && !ActionFn<decltype(&text), int, int>);
static_assert(std::same_as<stage_out_t<decltype(&text), int>, std::string> &&
              std::same_as<stage_out_t<decltype(&positive), int>, int> &&
              std::same_as<stage_out_t<decltype(&later), int>, int>);
static_assert(!SyncActionFn<decltype(&later), int, int>);

} // namespace

TEST(StageFn, EveryForm) {
  Loop loop;
  std::stop_source stop;
  stop.request_stop();
  const ActionEnv env{.ctx = Context{}.put(RequestId{"r1"}), .stop = stop.get_token(), .worker_idx = 3, .registry = nullptr};
  const std::vector<StageFn<int, int>> forms{
      twice,
      [](int v) -> Result<int> { return 2 * v; },
      [](int v) -> Task<Result<int>> { co_return 2 * v; },
      [](int v, std::stop_token s) { return s.stop_requested() ? 2 * v : 0; },
      [](int v, std::stop_token s) -> Task<Result<int>> { co_return s.stop_requested() ? 2 * v : 0; },
      [](int v, const ActionEnv &e) { return e.ctx.get_ptr<RequestId>()->value == "r1" ? 2 * v : 0; },
      [](int v, ActionEnv e) -> Result<int> { return e.worker_idx == 3 ? 2 * v : 0; },
      [](int v, ActionEnv e) -> Task<Result<int>> {
        co_await sleep(1);
        co_return e.ctx.get_ptr<RequestId>()->value == "r1" ? 2 * v : 0;
      },
      [n = std::make_shared<int>(2)](int v) mutable { return *n * v; },
  };
  for (size_t i = 0; i < forms.size(); ++i) EXPECT_EQ(run(loop, call(forms[i], 21, env)).value(), 42) << i;
  EXPECT_FALSE((StageFn<int, int>{}));
}

TEST(StageFn, MoveOnlyItemsAndConversions) {
  Loop loop;
  const StageFn<std::unique_ptr<int>, std::unique_ptr<int>> fn = [](std::unique_ptr<int> p) {
    ++*p;
    return p;
  };
  EXPECT_EQ(**run(loop, call(fn, std::make_unique<int>(1))), 2);
  const StageFn<int, std::string> to_text = [](int) { return "text"; }; // const char * to string
  EXPECT_EQ(*run(loop, call(to_text, 1)), "text");
}

TEST(Chain, SyncIsNoCoroutine) {
  auto all = chain(twice, positive, text);
  static_assert(std::same_as<decltype(all(1, ActionEnv{})), Result<std::string>>);
  EXPECT_EQ(all(4, ActionEnv{}).value(), "8");
  EXPECT_EQ(all(-4, ActionEnv{}).error(), broken());
  auto one = chain(twice);
  EXPECT_EQ(one(1, ActionEnv{}).value(), 2);
}

TEST(Chain, WaitsWhereverItHasTo) {
  Loop loop;
  const auto check = [&](auto c, int in, const std::string &expected) {
    static_assert(std::same_as<decltype(c(1, ActionEnv{})), Task<Result<std::string>>>);
    EXPECT_EQ(run(loop, call(StageFn<int, std::string>(c), in)).value(), expected);
  };
  check(chain(later, twice, text), 1, "4");
  check(chain(twice, later, text), 1, "3");
  check(chain(twice, twice, [](int v) -> Task<Result<std::string>> { co_return text(v); }), 1, "4");
  check(chain(later, later, twice, later, text), 1, "7");
  check(chain(chain(twice, later), chain(twice, text)), 1, "6"); // a chain in a chain
}

TEST(Chain, StopsAtTheFirstError) {
  Loop loop;
  std::atomic<int> after{0};
  const auto count = [&](int v) { return ++after, v; };
  const StageFn<int, int> waits = chain(later, positive, count);
  EXPECT_EQ(run(loop, call(waits, -5)).error(), broken());
  EXPECT_EQ(after, 0);
  EXPECT_EQ(run(loop, call(waits, 5)).value(), 6);
  EXPECT_EQ(after, 1);
}

TEST(Chain, KnowsTheEnvironment) {
  Loop loop;
  const ActionEnv env{.ctx = Context{}.put(RequestId{"r1"}), .stop = {}, .worker_idx = 7, .registry = nullptr};
  const auto id = [](int v, const ActionEnv &e) { return std::to_string(v) + e.ctx.get_ptr<RequestId>()->value; };
  const auto worker = [](std::string s, ActionEnv e) -> Task<Result<std::string>> {
    co_await sleep(1);
    co_return s + std::to_string(e.worker_idx);
  };
  EXPECT_EQ(run(loop, call(StageFn<int, std::string>(chain(later, id, worker)), 1, env)).value(), "2r17");
}

TEST(PlainStages, ThroughEveryKindOfPipeline) {
  Loop loop(2);
  std::atomic<int> errors{0};
  const ItemErrorFn count = [&](std::error_code e, const Context &ctx) {
    if (e == broken() && ctx.get_ptr<RequestId>() != nullptr) ++errors;
  };
  const auto feed = [](auto &p, auto out) -> Task<int> {
    int sum = 0;
    for (int i = -2; i <= 4; ++i) {
      (void)co_await p.push(i, Context{}.put(RequestId{std::to_string(i)}));
      if (i <= 0) continue;
      auto item = co_await out->recv();
      if (item->ctx.template get_ptr<RequestId>()->value != std::to_string(i)) co_return -1; // goes along
      sum += item->value;
    }
    co_await p.drain();
    const auto more = co_await out->recv();
    co_return more ? -2 : sum;
  };
  {
    auto p = PipelineBuilder<int>{}.add(positive, {.on_error = count}).add(chain(twice, later)).add(twice).build();
    ASSERT_TRUE(p.start(loop.d));
    EXPECT_EQ(run(loop, feed(p, p.output())), 48);
    EXPECT_EQ(errors, 3);
  }
  {
    DynamicPipeline<int> p({.default_workers = 1, .on_error = count});
    p.add_stage("positive", positive);
    p.add_stage("twice", twice);
    EXPECT_TRUE(p.hot_swap("twice", chain(twice, later)));
    p.start(loop.d);
    EXPECT_EQ(run(loop, feed(p, p.output())), 24);
    EXPECT_EQ(errors, 6);
  }
  {
    PipelineGraph<int> g;
    g.node("positive", positive).node("twice", twice).edge("positive", "twice").source("positive").sink("twice");
    g.on_error(count);
    ASSERT_TRUE(g.start(loop.d));
    EXPECT_EQ(run(loop, feed(g, g.output())), 20);
    EXPECT_EQ(errors, 9);
  }
}

TEST(PlainStages, AnExceptionIsAnErrorOfTheItem) {
  Loop loop;
  std::atomic<int> errors{0};
  auto p = PipelineBuilder<int>{}
               .add([](int v) -> int { return v == 1 ? throw std::runtime_error("no") : v; },
                    {.on_error = [&](std::error_code, const Context &) { ++errors; }})
               .build();
  ASSERT_TRUE(p.start(loop.d));
  EXPECT_TRUE(p.try_push(1));
  EXPECT_TRUE(p.try_push(2));
  const auto out = p.output();
  EXPECT_EQ(run(loop, [](auto o) -> Task<int> { co_return (co_await o->recv())->value; }(out)), 2);
  EXPECT_EQ(errors, 1);
}

TEST(PlainStages, InsideRetryAndBreaker) {
  Loop loop;
  std::atomic<int> calls{0};
  const auto third_time = [&](int v) -> Result<int> {
    if (++calls < 3) return unexpected(broken());
    return v;
  };
  auto retry = make_retry_action<int, int>(third_time, {.max_attempts = 5, .base_delay = 1ms});
  EXPECT_EQ(run(loop, call(StageFn<int, int>(retry), 7)).value(), 7);
  EXPECT_EQ(calls, 3);
  CircuitBreakerAction<int, int> guarded(std::make_shared<CircuitBreaker>(), twice);
  EXPECT_EQ(run(loop, call(StageFn<int, int>(guarded), 7)).value(), 14);
}
