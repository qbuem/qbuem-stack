// Branches that come together again, and slow work beside a pipeline.

#include <qbuem/core/awaiters.hpp>
#include <qbuem/core/dispatcher.hpp>
#include <qbuem/core/offload_pool.hpp>
#include <qbuem/pipeline/dynamic_pipeline.hpp>
#include <qbuem/pipeline/join.hpp>
#include <qbuem/pipeline/pipeline_graph.hpp>
#include <qbuem/pipeline/static_pipeline.hpp>

#include <gtest/gtest.h>

#include <functional>
#include <vector>

using namespace qbuem;
using namespace std::chrono_literals;

namespace {

struct Scene {
  int number = 0;
  int seen = 0;
  int heard = 0;
};
auto gather_scenes(std::size_t parts, GatherOptions o = {}) {
  return make_gather<Scene>(
      parts, [](const Scene &s) { return s.number; },
      [](Scene &all, const Scene &part) {
        all.seen += part.seen;
        all.heard += part.heard;
      },
      o);
}

template <typename F>
void in_reactor(F f) {
  Dispatcher d(1);
  bool finished = false;
  d.spawn([](F &body, Dispatcher &dispatcher, bool &done) -> Task<void> {
    co_await body(dispatcher);
    done = true;
    dispatcher.stop();
  }(f, d, finished));
  d.run();
  EXPECT_TRUE(finished);
}

} // namespace

TEST(Gather, OneOfAllParts) {
  auto g = gather_scenes(3);
  EXPECT_TRUE(is_no_result(g({.number = 1, .seen = 1}).error()));
  EXPECT_TRUE(is_no_result(g({.number = 2, .seen = 1}).error()));
  EXPECT_FALSE(g({.number = 2, .heard = 5}));
  const auto two = g({.number = 2, .seen = 10});
  ASSERT_TRUE(two) << "it does not wait for 1";
  EXPECT_EQ(two->number, 2);
  EXPECT_EQ(two->seen, 11);
  EXPECT_EQ(two->heard, 5);
  EXPECT_EQ(g.incomplete(), 0U);
}

TEST(Gather, GivesUpTheOldest) {
  for (const bool give : {false, true}) {
    auto g = gather_scenes(2, {.most_open = 2, .give_incomplete = give});
    EXPECT_FALSE(g({.number = 1, .seen = 1}));
    EXPECT_FALSE(g({.number = 2, .seen = 1}));
    const auto r = g({.number = 3, .seen = 1});
    EXPECT_EQ(r.has_value(), give);
    if (r) EXPECT_EQ(r->number, 1);
    EXPECT_EQ(g.incomplete(), 1U);
    EXPECT_FALSE(g({.number = 1, .heard = 1})) << "too late: not a new one";
    EXPECT_EQ(g.late(), 1U);
    EXPECT_TRUE(g({.number = 2, .heard = 1}));
    EXPECT_TRUE(g({.number = 3, .heard = 1}));
  }
}

TEST(Gather, InAGraphWithBranchesOfDifferentSpeed) {
  in_reactor([](Dispatcher &d) -> Task<void> {
    constexpr int kItems = 200;
    auto gather = gather_scenes(2, {.most_open = kItems}); // so far may one be ahead
    int errors = 0;
    PipelineGraph<Scene> g;
    g.node("split", [](Scene s) { return s; })
        .node("look", [](Scene s) -> Task<Result<Scene>> {
              co_await sleep(std::chrono::microseconds(s.number % 7 * 300));
              s.seen = s.number * 2;
              co_return s;
            }, 8)
        .node("listen", [](Scene s) -> Result<Scene> {
              if (s.number == 50) return unexpected(std::make_error_code(std::errc::io_error));
              s.heard = s.number * 3;
              return s;
            })
        .node("gather", std::ref(gather))
        .edge("split", "look").edge("split", "listen").edge("look", "gather").edge("listen", "gather")
        .source("split").sink("gather")
        .on_error([&](std::error_code e, const Context &) {
          EXPECT_EQ(e, std::errc::io_error) << "nothing to pass on is no error";
          ++errors;
        });
    EXPECT_TRUE(g.start(d));
    for (int i = 0; i < kItems; ++i) EXPECT_TRUE(co_await g.push({.number = i}));
    co_await g.drain();
    std::vector<int> times(kItems);
    while (const auto s = co_await g.output()->recv()) {
      ++times.at(static_cast<std::size_t>(s->value.number));
      EXPECT_EQ(s->value.seen, s->value.number * 2);
      EXPECT_EQ(s->value.heard, s->value.number * 3);
    }
    for (int i = 0; i < kItems; ++i) EXPECT_EQ(times[static_cast<std::size_t>(i)], i == 50 ? 0 : 1) << i;
    EXPECT_EQ(errors, 1);
  });
}

TEST(NoResult, IsAFilterInEveryPipeline) {
  in_reactor([](Dispatcher &d) -> Task<void> {
    int errors = 0;
    const auto count = [&](std::error_code, const Context &) { ++errors; };
    const auto even = [](int i) -> Result<int> {
      if (i % 2 != 0) return no_result();
      return i;
    };
    auto fixed = pipeline_builder<int>().add(even, {.on_error = count}).add([](int i) { return i * 10; }).build();
    EXPECT_TRUE(fixed.start(d));
    DynamicPipeline<int> changing({.default_workers = 1, .on_error = count});
    changing.add_stage("even", even);
    changing.start(d);
    for (int i = 0; i < 6; ++i) {
      EXPECT_TRUE(co_await fixed.push(i));
      EXPECT_TRUE(co_await changing.push(i));
    }
    co_await fixed.drain();
    co_await changing.drain();
    std::vector<int> a;
    std::vector<int> b;
    while (const auto i = co_await fixed.output()->recv()) a.push_back(i->value);
    while (const auto i = co_await changing.output()->recv()) b.push_back(i->value);
    EXPECT_EQ(a, (std::vector<int>{0, 20, 40}));
    EXPECT_EQ(b, (std::vector<int>{0, 2, 4}));
    EXPECT_EQ(errors, 0);
  });
}

TEST(Beside, NobodyWaitsForIt) {
  in_reactor([](Dispatcher &) -> Task<void> {
    OffloadPool threads(1);
    Beside<int, int> b([&](int i) -> Task<Result<int>> {
      if (i == 3) co_return unexpected(std::make_error_code(std::errc::io_error));
      if (i == 4) throw std::bad_alloc();
      const int r = co_await threads.run([i] {
        std::this_thread::sleep_for(20ms);
        return i * i;
      });
      co_return r;
    });
    EXPECT_EQ(b.latest(), nullptr);
    const auto begin = std::chrono::steady_clock::now();
    EXPECT_TRUE(b.offer(7));
    EXPECT_FALSE(b.offer(8));
    EXPECT_LT(std::chrono::steady_clock::now() - begin, 15ms);
    while (b.busy()) co_await sleep(1ms);
    const auto seen = b.latest();
    EXPECT_NE(seen, nullptr);
    if (!seen) co_return;
    EXPECT_EQ(seen->value, 49);
    EXPECT_EQ(seen->number, 1U);
    EXPECT_NE(b.latest(10s), nullptr);
    EXPECT_EQ(b.latest(1ms), nullptr) << "too old";
    EXPECT_TRUE(b.offer(3));
    EXPECT_TRUE(b.offer(4));
    EXPECT_EQ(b.latest()->value, 49) << "the one before stays";
    EXPECT_EQ(b.numbers().failed, 2U);
    EXPECT_EQ(b.numbers().skipped, 1U);
    EXPECT_EQ(b.numbers().done, 1U);
    b.forget();
    EXPECT_EQ(b.latest(), nullptr);
  });
}

TEST(Beside, MayEndBeforeItsWork) {
  OffloadPool threads(1);
  in_reactor([&](Dispatcher &) -> Task<void> {
    for (int i = 0; i < 50; ++i) {
      Beside<std::vector<int>, int> b([&](std::vector<int> v) -> Task<Result<int>> {
        const int r = co_await threads.run([v] {
          std::this_thread::sleep_for(200us);
          return static_cast<int>(v.size());
        });
        co_return r;
      });
      EXPECT_TRUE(b.offer(std::vector<int>(1000)));
      co_await sleep(std::chrono::microseconds(i * 10));
    }
  });
}
