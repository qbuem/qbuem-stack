// Functions that finish at once do without a coroutine, and wait like before if they have to:
// push() of pipelines, publish(), streams, sagas, idempotency, checkpoints, groups, scatter/gather.

#include "elsewhere.hpp"
#include <gtest/gtest.h>
#include <qbuem/core/awaiters.hpp>
#include <qbuem/core/dispatcher.hpp>
#include <qbuem/core/offload_pool.hpp>
#include <qbuem/pipeline/checkpoint.hpp>
#include <qbuem/pipeline/dynamic_pipeline.hpp>
#include <qbuem/pipeline/event_actions.hpp>
#include <qbuem/pipeline/idempotency.hpp>
#include <qbuem/pipeline/message_bus.hpp>
#include <qbuem/pipeline/saga.hpp>
#include <qbuem/pipeline/static_pipeline.hpp>
#include <qbuem/pipeline/stream.hpp>
#include <qbuem/pipeline/task_group.hpp>

#include <future>
#include <numeric>
#include <thread>

using namespace qbuem;
using namespace std::chrono_literals;

namespace {

class StageStepTest : public testing::Test {
protected:
  Dispatcher dispatcher{1};
  std::thread thread{[this] { dispatcher.run(); }};
  ~StageStepTest() override {
    dispatcher.stop();
    thread.join();
  }
  template <typename F>
  void run(F f) {
    std::promise<void> done;
    dispatcher.spawn([](F body, std::promise<void> &d) -> Task<void> {
      try {
        co_await body();
        d.set_value();
      } catch (...) {
        d.set_exception(std::current_exception());
      }
    }(std::move(f), done));
    auto end = done.get_future();
    ASSERT_EQ(end.wait_for(20s), std::future_status::ready);
    end.get();
  }
};

struct InAnotherThread {
  bool await_ready() const noexcept { return false; }
  void await_suspend(std::coroutine_handle<> h) const {
    resume_in_another_thread(h);
  }
  void await_resume() const noexcept {}
};

Result<void> refused() { return unexpected(std::make_error_code(std::errc::permission_denied)); }

TEST_F(StageStepTest, IsAResultOrATaskAndCanBecomeATask) {
  run([]() -> Task<void> {
    StageStep<int> now = Result<int>(1);
    EXPECT_TRUE(now.await_ready());
    EXPECT_EQ(*co_await now, 1);
    StageStep<int> later = []() -> Task<Result<int>> {
      co_await sleep(1);
      co_return 2;
    }();
    EXPECT_FALSE(later.await_ready());
    EXPECT_EQ(*co_await later, 2);
    Task<Result<int>> a = StageStep<int>(Result<int>(3));
    EXPECT_EQ(*co_await a, 3);
    Task<Result<int>> b = StageStep<int>([]() -> Task<Result<int>> { co_return 4; }());
    EXPECT_EQ(*co_await b, 4);
  });
}

TEST_F(StageStepTest, AStageCanReturnOne) {
  const auto stage = [](int x) -> StageStep<int> {
    if (x % 2 == 0) return Result<int>(x);
    return [](int v) -> Task<Result<int>> {
      co_await sleep(1);
      co_return v * 10;
    }(x);
  };
  run([&]() -> Task<void> {
    auto p = PipelineBuilder<int>{}.add(chain(stage, [](int x) { return x + 1; })).add(stage).build();
    (void)p.start(dispatcher);
    for (const int x : {2, 3}) EXPECT_TRUE((co_await p.push(x)).has_value());
    EXPECT_EQ((co_await p.output()->recv())->value, 30);
    EXPECT_EQ((co_await p.output()->recv())->value, 310);
    co_await p.drain();
    const auto task = to_full_action_fn<decltype(stage), int, int>(stage);
    auto copy = task;
    EXPECT_EQ(*co_await copy(3, {}), 30);
  });
}

TEST_F(StageStepTest, PushWaitsWhileThePipelineIsFullAndFailsAfterIt) {
  run([&]() -> Task<void> {
    DynamicPipeline<int> d({.default_channel_cap = 2, .default_workers = 1});
    EXPECT_EQ((co_await d.push(1)).error(), std::errc::broken_pipe) << "no stage";
    d.add_stage("slow", [](int x) -> Task<Result<int>> {
      co_await sleep(1);
      co_return x;
    });
    d.start(dispatcher);
    auto s = PipelineBuilder<int>{}.add([](int x) { return x; }, {.channel_cap = 2}).build();
    (void)s.start(dispatcher);
    TaskGroup readers;
    std::vector<int> from_d;
    std::vector<int> from_s;
    const auto read = [](auto out, std::vector<int> &to) -> Task<Result<void>> {
      while (auto i = co_await out->recv()) {
        co_await sleep(1);
        to.push_back(i->value);
      }
      co_return Result<void>{};
    };
    readers.spawn(read(d.output(), from_d));
    readers.spawn(read(s.output(), from_s));
    bool waited = false;
    for (int i = 0; i < 50; ++i) {
      auto a = d.push(i);
      waited |= !a.await_ready();
      EXPECT_TRUE((co_await a).has_value());
      EXPECT_TRUE((co_await s.push(i)).has_value());
    }
    EXPECT_TRUE(waited);
    co_await d.drain();
    co_await s.drain();
    (void)co_await readers.join();
    std::vector<int> all(50);
    std::iota(all.begin(), all.end(), 0);
    EXPECT_EQ(from_d, all);
    EXPECT_EQ(from_s, all);
    EXPECT_EQ((co_await d.push(1)).error(), std::errc::broken_pipe);
    EXPECT_EQ((co_await s.push(1)).error(), std::errc::broken_pipe);
  });
}

TEST_F(StageStepTest, PublishCallsEverySubscriberOnceWhoeverMakesItWait) {
  run([&]() -> Task<void> {
    MessageBus bus;
    std::vector<int> calls;
    const auto now = bus.subscribe("t", [&](MessageBus::Msg m, Context) {
      calls.push_back(std::any_cast<int>(m));
      return Result<void>{};
    });
    auto small = bus.subscribe_stream<int>("t", 1);
    const auto later = bus.subscribe("t", [&](MessageBus::Msg m, Context) -> Task<Result<void>> {
      co_await sleep(1);
      calls.push_back(100 + std::any_cast<int>(m));
      co_return refused();
    });
    const auto throws = bus.subscribe("t", [&](MessageBus::Msg, Context) -> Result<void> { throw std::runtime_error("x"); });
    const auto last = bus.subscribe("t", [&](MessageBus::Msg m, Context) {
      calls.push_back(200 + std::any_cast<int>(m));
      return Result<void>{};
    });
    EXPECT_EQ((co_await bus.publish("t", 1)).error(), std::errc::permission_denied) << "the first error";
    EXPECT_EQ(calls, (std::vector{1, 101, 201}));
    calls.clear();
    auto full = bus.publish("t", 2); // the stream has room for one
    EXPECT_FALSE(full.await_ready());
    EXPECT_EQ(calls, std::vector{2});
    EXPECT_EQ(*small->try_recv(), 1);
    EXPECT_FALSE((co_await full).has_value());
    EXPECT_EQ(calls, (std::vector{2, 102, 202}));
    EXPECT_EQ(*small->try_recv(), 2);
    EXPECT_TRUE((co_await bus.publish("nobody", 1)).has_value());
    bus.close_topic("t");
    EXPECT_EQ((co_await bus.publish("t", 3)).error(), std::errc::broken_pipe);
  });
}

TEST_F(StageStepTest, StreamsTakePlainFunctionsAndEndWithTheFirstError) {
  run([]() -> Task<void> {
    auto [in, to] = make_stream<int>();
    for (int i = 0; i < 10; ++i) (void)to->try_send(i);
    to->close();
    auto out = std::move(in) | stream_map([](int x) { return x * 2; }) |
               stream_map([](int x) -> Result<std::string> {
                 if (x == 12) return unexpected(std::make_error_code(std::errc::result_out_of_range));
                 return std::to_string(x);
               }) |
               stream_map_filter([](std::string s) { return s + "!"; }, [](const std::string &s) { return s != "4!"; });
    std::string all;
    while (auto s = co_await out.next()) all += *s;
    EXPECT_EQ(all, "0!2!6!8!10!");
  });
}

TEST_F(StageStepTest, SagaUndoesOnlyWhatWasDoneWithWhatItGot) {
  run([]() -> Task<void> {
    std::vector<std::pair<std::string, int>> undone;
    const auto undo = [&](std::string name) {
      return [&undone, name](int x) -> Task<void> {
        co_await sleep(1);
        undone.emplace_back(name, x);
        if (name == "a") throw std::runtime_error("x");
      };
    };
    std::string id;
    bool fails = true;
    SagaOrchestrator<int> saga;
    saga.add_step({"a", [](int x) { return x + 1; }, undo("a")})
        .add_step({"b", [](int x) -> Task<Result<int>> { co_return x * 10; }, {}}) // cannot be undone
        .add_step({"c", [&](int x, const ActionEnv &env) -> Result<int> {
                     id = env.ctx.get_ptr<IdempotencyKey>()->value;
                     return x + 5;
                   }, undo("c")})
        .add_step({"d", [&](int x) -> Result<int> {
                     if (fails) return unexpected(std::make_error_code(std::errc::io_error));
                     return x;
                   }, undo("d")});
    const auto ctx = Context{}.put(IdempotencyKey{"k"});
    EXPECT_EQ((co_await saga.run(1, ctx)).error(), std::errc::io_error);
    EXPECT_EQ(undone, (std::vector<std::pair<std::string, int>>{{"c", 20}, {"a", 1}}));
    EXPECT_EQ(saga.compensation_failures(), std::vector<std::string>{"a"});
    EXPECT_EQ(id, "k");
    fails = false;
    EXPECT_EQ(*co_await saga.run(1, ctx), 25);
    EXPECT_EQ(undone.size(), 2U);
  });
}

/// A store that is far away.
struct SlowStore : IIdempotencyStore {
  InMemoryIdempotencyStore keys;
  Step<bool> set_if_absent(std::string_view key, std::chrono::seconds ttl) override {
    co_await sleep(1);
    co_return co_await keys.set_if_absent(key, ttl);
  }
  Step<bool> get(std::string_view key) override { return keys.get(key); }
};

/// Does its work in the call, and answers later: asking it twice would lose the item.
struct EagerStore final : SlowStore {
  Step<bool> set_if_absent(std::string_view key, std::chrono::seconds ttl) override {
    auto answer = keys.set_if_absent(key, ttl);
    return [](bool is_new) -> Task<bool> {
      co_await sleep(1);
      co_return is_new;
    }(answer.await_resume());
  }
};

TEST_F(StageStepTest, IdempotencyWithStoresThatAnswerAtOnceAndLater) {
  run([]() -> Task<void> {
    for (const auto &store : std::initializer_list<std::shared_ptr<IIdempotencyStore>>{
             std::make_shared<InMemoryIdempotencyStore>(), std::make_shared<SlowStore>(), std::make_shared<EagerStore>()}) {
      IdempotencyFilter<std::string> once(store);
      ActionEnv env;
      EXPECT_EQ(**co_await once.process("no key", env), "no key");
      env.ctx = Context{}.put(IdempotencyKey{"a key that is too long for a small string"});
      EXPECT_EQ(**co_await once.process("first", env), "first");
      EXPECT_FALSE((co_await once.process("again", env))->has_value());
      EXPECT_TRUE(co_await store->get("a key that is too long for a small string"));
    }
  });
}

// Steps that answer at once and later, that fail and throw, in every position.
TEST_F(StageStepTest, SagasUndoWhatWasDoneWhereverTheyFail) {
  run([]() -> Task<void> {
    constexpr size_t kSteps = 7; // more than there is room for in the saga itself
    enum class How { Now, Later };
    enum class End { Error, Throw };
    for (const How how : {How::Now, How::Later})
      for (const End end : {End::Error, End::Throw})
        for (size_t bad = 0; bad <= kSteps; ++bad) {
          std::vector<std::string> undone;
          SagaOrchestrator<std::string> saga;
          for (size_t i = 0; i < kSteps; ++i)
            saga.add_step({std::to_string(i),
                           [=](std::string x) -> StageStep<std::string> {
                             if (how == How::Later && i % 2 == 0) co_await sleep(1);
                             if (i == bad && end == End::Throw) throw std::runtime_error("bad");
                             if (i == bad) co_return unexpected(std::make_error_code(std::errc::io_error));
                             co_return x + std::to_string(i);
                           },
                           [&undone](std::string x) -> Task<void> {
                             undone.push_back(std::move(x));
                             co_await sleep(0);
                           }});
          std::vector<std::string> expected;
          for (size_t i = 0; i < bad; ++i) expected.insert(expected.begin(), std::string("0123456").substr(0, i));
          const ActionEnv env{};
          for (const bool own_env : {true, false}) {
            undone.clear();
            bool thrown = false;
            std::optional<Result<std::string>> r;
            try {
              if (own_env) r = co_await saga.run("", env);
              else r = co_await saga.run("");
            } catch (const std::runtime_error &) {
              thrown = true;
            }
            EXPECT_EQ(thrown, bad < kSteps && end == End::Throw);
            if (bad == kSteps) {
              EXPECT_EQ(**r, "0123456");
              EXPECT_TRUE(undone.empty());
              continue;
            }
            if (!thrown) { EXPECT_EQ(r->error(), std::errc::io_error); }
            EXPECT_EQ(undone, expected) << bad;
          }
        }
    EXPECT_EQ(*co_await SagaOrchestrator<int>().run(3), 3); // no steps
  });
}

TEST_F(StageStepTest, GroupsOfTasksThatEndAtOnceLaterAndElsewhere) {
  run([&]() -> Task<void> {
    for (int round = 0; round < 50; ++round) {
      TaskGroup g;
      EXPECT_TRUE((co_await g.join()).has_value()); // nobody
      for (int i = 0; i < 12; ++i)
        g.spawn([](int v) -> Task<Result<int>> {
          if (v % 3 == 1) co_await sleep(0);
          if (v % 3 == 2) co_await InAnotherThread{};
          co_return v;
        }(i));
      g.spawn(Step<Result<int>>(Result<int>(12)));
      const auto all = co_await g.join_all<int>();
      EXPECT_EQ(all->size(), 13U);
      for (int i = 0; i < 13; ++i) EXPECT_EQ((*all)[static_cast<size_t>(i)], i);
    }
    TaskGroup failing;
    failing.spawn(Step<Result<void>>(Result<void>(unexpected(std::make_error_code(std::errc::io_error)))));
    EXPECT_TRUE(failing.stop_token().stop_requested());
    failing.spawn([]() -> Task<Result<void>> {
      throw std::runtime_error("late");
      co_return Result<void>{};
    }());
    EXPECT_EQ((co_await failing.join()).error(), std::errc::io_error) << "the first one";
  });
}

TEST_F(StageStepTest, CheckpointsByCountAndByTime) {
  run([&]() -> Task<void> {
    auto store = std::make_shared<InMemoryCheckpointStore>();
    CheckpointedPipeline<int> p("p", store, {.default_channel_cap = 2});
    p.pipeline().add_stage("s", [](int x) -> Task<Result<int>> {
      co_await sleep(1);
      co_return x;
    });
    p.pipeline().start(dispatcher);
    detail::start_here([](auto out) -> Task<void> { while (co_await out->recv()) {} }(p.pipeline().output()));
    p.enable_checkpoint(3600s, 10);
    for (int i = 0; i < 25; ++i) EXPECT_TRUE((co_await p.push_counted(i, {}, "{\"i\":" + std::to_string(i) + "}")).has_value());
    EXPECT_EQ(p.items_processed(), 25U);
    const auto saved = co_await store->load("p");
    EXPECT_EQ(saved->offset, 20U);
    EXPECT_EQ(saved->metadata_json, "{\"i\":19}");
    p.enable_checkpoint(0s, 0); // every time
    (void)co_await p.push_counted(1);
    EXPECT_EQ((co_await store->load("p"))->offset, 26U);
    EXPECT_FALSE((co_await store->load("q")).has_value());
    co_await p.pipeline().drain();
    EXPECT_FALSE((co_await p.push_counted(1)).has_value());
    EXPECT_EQ(p.items_processed(), 26U);
  });
}

TEST_F(StageStepTest, GroupsCollectValuesThatCanOnlyBeMoved) {
  run([]() -> Task<void> {
    TaskGroup g;
    for (int round = 0; round < 2; ++round) { // can be used again
      for (int i = 0; i < 20; ++i)
        g.spawn([](int v) -> Task<Result<std::unique_ptr<int>>> {
          if (v % 3 == 0) co_await sleep(v % 5);
          co_return std::make_unique<int>(v);
        }(i));
      const auto all = co_await g.join_all<std::unique_ptr<int>>();
      EXPECT_EQ(all->size(), 20U);
      for (int i = 0; i < 20; ++i) EXPECT_EQ(*(*all)[static_cast<size_t>(i)], i);
    }
    EXPECT_TRUE((co_await g.join_all<int>())->empty());
    TaskGroup mixed;
    mixed.spawn([]() -> Task<Result<int>> { co_return 1; }());
    mixed.spawn([]() -> Task<Result<std::string>> { co_return "x"; }());
    mixed.spawn([]() -> Task<Result<int>> { co_return 2; }());
    EXPECT_TRUE((co_await mixed.join()).has_value());
    bool thrown = false;
    try {
      (void)co_await mixed.join_all<int>();
    } catch (const std::bad_any_cast &) {
      thrown = true;
    }
    EXPECT_TRUE(thrown);
  });
}

TEST_F(StageStepTest, PartsRunAtTheSameTimeOnlyIfTheyWait) {
  run([&]() -> Task<void> {
    int running = 0;
    int most = 0;
    std::vector<size_t> workers;
    using Parts = ScatterGatherAction<int, int, int, std::vector<int>>;
    const auto scatter = [](int n) {
      std::vector<int> v(static_cast<size_t>(n));
      std::iota(v.begin(), v.end(), 0);
      return v;
    };
    const auto gather = [](int, std::vector<int> r) { return r; };
    int errors = 0;
    Parts waits(scatter, [&](int x) -> Task<Result<int>> {
      most = std::max(most, ++running);
      co_await sleep(1 + x % 3);
      --running;
      if (x == 5) throw std::runtime_error("x");
      co_return x;
    }, gather, {.max_parallel = 3, .on_error = [&](std::error_code, const Context &) { ++errors; }});
    Parts computes(scatter, [&](int x, const ActionEnv &env) {
      workers.push_back(env.worker_idx);
      return x;
    }, gather, {.max_parallel = 3});
    auto out = std::make_shared<AsyncChannel<ContextualItem<std::vector<int>>>>(8);
    waits.start(dispatcher, out);
    for (const int n : {8, 0, 2}) (void)co_await waits.push(n);
    EXPECT_EQ((co_await out->recv())->value, (std::vector{0, 1, 2, 3, 4, 6, 7}));
    EXPECT_TRUE((co_await out->recv())->value.empty());
    EXPECT_EQ((co_await out->recv())->value, (std::vector{0, 1}));
    EXPECT_EQ(most, 3);
    EXPECT_EQ(errors, 1);
    auto out2 = std::make_shared<AsyncChannel<ContextualItem<std::vector<int>>>>(8);
    computes.start(dispatcher, out2);
    (void)co_await computes.push(4);
    EXPECT_EQ((co_await out2->recv())->value.size(), 4U);
    EXPECT_EQ(workers, std::vector<size_t>(4, 0));
    co_await waits.drain();
    co_await computes.drain();
  });
}

} // namespace

// ── OffloadPool::set_busy_poll() ─────────────────────────────────────────────

TEST(OffloadPoolBusy, NothingIsLostBetweenLookingAndSleeping) {
  // Pauses around the time after which the threads fall asleep.
  for (const auto busy : {0us, 5us, 50us}) {
    OffloadPool pool(3);
    pool.set_busy_poll(busy);
    std::atomic<int> done{0};
    std::vector<std::thread> threads;
    for (int t = 0; t < 3; ++t)
      threads.emplace_back([&, t] {
        for (int i = 0; i < 2000; ++i) {
          const int before = done.load();
          EXPECT_TRUE(pool.submit([&] { done.fetch_add(1); }));
          if (t == 0) { // one at a time: a lost one would never be made up for by the next
            const auto until = std::chrono::steady_clock::now() + 10s;
            while (done.load() == before && std::chrono::steady_clock::now() < until) std::this_thread::yield();
            ASSERT_NE(done.load(), before);
          }
          const auto pause = std::chrono::steady_clock::now() + std::chrono::microseconds(i % 60);
          while (std::chrono::steady_clock::now() < pause) {}
        }
      });
    for (auto &t : threads) t.join();
    pool.shutdown();
    EXPECT_EQ(done.load(), 6000);
    EXPECT_FALSE(pool.submit([] {}));
  }
}

TEST(OffloadPoolBusy, ShutdownEndsThreadsThatLook) {
  for (int i = 0; i < 50; ++i) {
    OffloadPool pool(2);
    pool.set_busy_poll(10s);
    std::atomic<int> done{0};
    for (int k = 0; k < 10; ++k) (void)pool.submit([&] { ++done; });
    const auto begin = std::chrono::steady_clock::now();
    pool.shutdown();
    EXPECT_EQ(done.load(), 10);
    EXPECT_LT(std::chrono::steady_clock::now() - begin, 5s);
  }
}
