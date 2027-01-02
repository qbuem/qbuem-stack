// What was declared first is destroyed last. Here everything is destroyed in the order that is not recommended: the dispatcher
// before what runs on it. Nothing may crash (see AddressSanitizer), and what a feature has spawned itself must be gone.

#include <qbuem/channel/async_channel.hpp>
#include <qbuem/core/awaiters.hpp>
#include <qbuem/core/cancel.hpp>
#include <qbuem/core/dispatcher.hpp>
#include <qbuem/core/offload_pool.hpp>
#include <qbuem/pipeline/action.hpp>
#include <qbuem/pipeline/batch_action.hpp>
#include <qbuem/pipeline/dynamic_pipeline.hpp>
#include <qbuem/pipeline/event_actions.hpp>
#include <qbuem/pipeline/message_bus.hpp>
#include <qbuem/pipeline/pipeline_graph.hpp>
#include <qbuem/pipeline/static_pipeline.hpp>
#include <qbuem/pipeline/windowed_action.hpp>

#include "test.hpp"

#include "reactor_kinds.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <fcntl.h>
#include <memory>
#include <optional>
#include <stop_token>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <vector>

using namespace qbuem;
using namespace std::chrono_literals;

namespace {

/// Is held by functions and coroutines: gone when they are.
using Token = std::shared_ptr<int>;

class Lifecycle : public testing::TestWithParam<NamedReactor> {
protected:
  /// A dispatcher that runs while `during()` does, and then is destroyed.
  template <typename Start, typename During>
  void with_dispatcher(Start start, During during) const {
    Dispatcher d(2, GetParam().second);
    start(d);
    std::jthread t([&] { d.run(); });
    during(d);
    std::this_thread::sleep_for(20ms); // until all of them wait
    d.stop();
  }
  /// `thing` is there before the dispatcher and after it.
  template <typename T>
  static void expect_closed(T &thing) {
    EXPECT_FALSE(thing.try_push(1));
    thing.stop();
  }
};
INSTANTIATE_TEST_SUITE_P(Reactors, Lifecycle, testing::ValuesIn(kinds()), [](const auto &i) { return i.param.first; });

auto passes(Token token) {
  return [token = std::move(token)](int n) -> Task<Result<int>> { co_return n; };
}

TEST_P(Lifecycle, StaticPipeline) {
  const auto token = std::make_shared<int>();
  {
    std::atomic<int> seen{0};
    struct Sink {
      std::atomic<int> *seen;
      Result<void> init() { return {}; }
      Task<Result<void>> sink(const int &) {
        ++*seen;
        co_return Result<void>{};
      }
    };
    auto p = PipelineBuilder<int>{}.add<int>(passes(token)).add<int>(passes(token), {.min_workers = 3}).with_sink(Sink{&seen}).build();
    with_dispatcher([&](Dispatcher &d) { ASSERT_TRUE(p.start(d)); },
                    [&](Dispatcher &) {
                      EXPECT_TRUE(p.try_push(1));
                      while (seen == 0) std::this_thread::yield();
                    });
    expect_closed(p);
  }
  EXPECT_EQ(token.use_count(), 1);
}

TEST_P(Lifecycle, StaticPipelineWithASourceThatNeverEnds) {
  const auto token = std::make_shared<int>();
  {
    struct Source {
      Token token;
      Result<void> init() { return {}; }
      Task<std::optional<int>> next() { co_return 1; }
    };
    auto p = PipelineBuilder<int>{}.with_source(Source{token}, 4).add<int>(passes(token)).build(); // nobody takes the results
    with_dispatcher([&](Dispatcher &d) { ASSERT_TRUE(p.start(d)); }, [](Dispatcher &) {});
  }
  EXPECT_EQ(token.use_count(), 1);
}

TEST_P(Lifecycle, DynamicPipeline) {
  const auto token = std::make_shared<int>();
  {
    DynamicPipeline<int> p;
    p.add_stage("a", passes(token));
    p.add_stage("b", passes(token), 3);
    with_dispatcher([&](Dispatcher &d) { p.start(d); }, [&](Dispatcher &) { EXPECT_TRUE(p.try_push(1)); });
    p.add_stage("late", passes(token)); // has no dispatcher to run on
    expect_closed(p);
  }
  EXPECT_EQ(token.use_count(), 1);
}

TEST_P(Lifecycle, PipelineGraph) {
  const auto token = std::make_shared<int>();
  {
    PipelineGraph<int> p;
    p.node("a", passes(token)).node("b", passes(token), 2).edge("a", "b").source("a").sink("b");
    with_dispatcher([&](Dispatcher &d) { ASSERT_TRUE(p.start(d)); }, [&](Dispatcher &) { EXPECT_TRUE(p.try_push(1)); });
    expect_closed(p);
  }
  EXPECT_EQ(token.use_count(), 1);
}

TEST_P(Lifecycle, Actions) {
  const auto token = std::make_shared<int>();
  {
    Action<int, int> a(passes(token), {.min_workers = 2, .max_workers = 4});
    Action<int, int> in_order(passes(token), {.min_workers = 3, .keep_order = true});
    DebounceAction<int> debounce({.gap = 1h});
    ThrottleAction<int> throttle({.rate_per_sec = 1, .burst = 1});
    with_dispatcher(
        [&](Dispatcher &d) {
          a.start(d);
          in_order.start(d);
          debounce.start(d);
          throttle.start(d);
        },
        [&](Dispatcher &) {
          for (int i = 0; i < 3; ++i) {
            EXPECT_TRUE(a.try_push(i));
            EXPECT_TRUE(in_order.try_push(i));
            EXPECT_TRUE(debounce.try_push(i));
            EXPECT_TRUE(throttle.try_push(i));
          }
        });
    a.scale_in();
    expect_closed(a);
    expect_closed(in_order);
    expect_closed(debounce);
    expect_closed(throttle);
  }
  EXPECT_EQ(token.use_count(), 1);
}

TEST_P(Lifecycle, MessageBus) {
  const auto token = std::make_shared<int>();
  {
    MessageBus bus;
    const auto handler = [token](MessageBus::Msg, Context) -> Task<Result<void>> { co_return Result<void>{}; };
    const auto sum = [token](std::shared_ptr<AsyncChannel<int>> in) -> Task<Result<int>> {
      while (co_await in->recv()) {}
      co_return 1;
    };
    auto handled = bus.subscribe("t", handler);
    auto before = bus.subscribe_accumulate<int, int>("t", sum);
    std::optional<MessageBus::Subscription> after;
    with_dispatcher([&](Dispatcher &d) { bus.start(d); },
                    [&](Dispatcher &) {
                      after = bus.subscribe_accumulate<int, int>("t", sum);
                      EXPECT_TRUE(bus.try_publish("t", 1));
                    });
    (void)bus.try_publish("t", 2); // there is nobody who could call the handler
    auto late = bus.subscribe_accumulate<int, int>("t", sum);
    (void)handled, (void)before, (void)late;
  }
  EXPECT_EQ(token.use_count(), 1);
}

/// The dispatcher knows nothing of the channel, so these do not go on. They stay as they are, and harm nobody.
TEST_P(Lifecycle, CoroutinesThatWaitForAChannel) {
  static auto *const channels = new std::vector<std::shared_ptr<AsyncChannel<int>>>; // the coroutines are still in their lists
  const auto channel = std::make_shared<AsyncChannel<int>>(1);
  const auto full = std::make_shared<AsyncChannel<int>>(1);
  channels->insert(channels->end(), {channel, full});
  while (full->try_send(1)) {}
  std::atomic<int> went_on{0};
  const auto receives = [&](AsyncChannel<int> &c) -> Task<void> {
    (void)co_await c.recv();
    ++went_on;
  };
  const auto receives_for_a_time = [&](AsyncChannel<int> &c) -> Task<void> {
    (void)co_await c.recv_until(std::chrono::steady_clock::now() + 1h);
    ++went_on;
  };
  const auto sends = [&](AsyncChannel<int> &c) -> Task<void> {
    (void)co_await c.send(1);
    ++went_on;
  };
  with_dispatcher(
      [&](Dispatcher &d) {
        for (int i = 0; i < 3; ++i) {
          d.spawn(receives(*channel));
          d.spawn(receives_for_a_time(*channel));
          d.spawn(sends(*full));
        }
      },
      [](Dispatcher &) {});
  EXPECT_TRUE(channel->try_send(1));
  EXPECT_EQ(full->try_recv(), 1);
  channel->close();
  full->close();
  EXPECT_EQ(went_on, 0);
}

/// A task of somebody else, destroyed in the middle of its wait after the loop has gone.
TEST_P(Lifecycle, CoroutinesThatAreDestroyedLater) {
  const auto token = std::make_shared<int>();
  const auto channel = std::make_shared<AsyncChannel<int>>(1);
  {
    std::vector<Task<void>> tasks;
    const auto sleeps = [](Token) -> Task<void> { co_await sleep(1h); };
    const auto receives = [](Token, std::shared_ptr<AsyncChannel<int>> c) -> Task<void> { (void)co_await c->recv_until(std::chrono::steady_clock::now() + 1h); };
    tasks.push_back(sleeps(token));
    tasks.push_back(receives(token, channel));
    tasks.push_back(receives(token, channel));
    const auto begins = [](std::vector<Task<void>> &all) -> Task<void> {
      for (auto &t : all) t.start();
      co_await sleep(1h); // it is as if all of them belonged to this one
    };
    with_dispatcher([&](Dispatcher &d) { d.spawn(begins(tasks)); }, [](Dispatcher &) {});
    channel->close();
  }
  EXPECT_EQ(token.use_count(), 1);
}

/// Somebody has a task, and nothing of the dispatcher knows about it. Whatever it waits for: it may be woken and destroyed later.
TEST_P(Lifecycle, TasksThatSomebodyHas) {
  std::array<int, 2> ends{};
  ASSERT_EQ(::socketpair(AF_UNIX, SOCK_STREAM, 0, ends.data()), 0);
  for (const int fd : ends) ASSERT_EQ(::fcntl(fd, F_SETFL, O_NONBLOCK), 0);
  static auto *const left = new std::vector<std::coroutine_handle<>>; // those stay until the end: for LeakSanitizer
  enum class Then : uint8_t { Destroy, Wake, Detach };
  for (const bool with_start : {true, false}) {
    for (const Then then : {Then::Destroy, Then::Wake, Then::Detach}) {
      const auto token = std::make_shared<int>();
      AsyncChannel<int> empty(1), full(1);
      ASSERT_TRUE(full.try_send(1));
      std::stop_source stop;
      std::atomic<bool> may_end{false};
      std::atomic<int> began{0};
      OffloadPool pool(1); // waits for its work before the rest goes
      const auto soon = [] { return std::chrono::steady_clock::now() + 1h; };
      std::array<char, 8> text{};
      std::vector<Task<void>> tasks;
      const auto add = [&](auto wait) {
        tasks.push_back([](Token, std::atomic<int> &n, auto f) -> Task<void> {
          ++n;
          co_await f();
        }(token, began, wait));
      };
      add([]() -> Task<void> { co_await sleep(1h); });
      add([&]() -> Task<void> { (void)co_await empty.recv(); });
      add([&]() -> Task<void> { (void)co_await empty.recv_until(soon()); });
      add([&]() -> Task<void> { (void)co_await full.send(1); });
      add([&]() -> Task<void> { (void)co_await AsyncRead{ends[0], text.data(), text.size()}; });
      add([&]() -> Task<void> { (void)co_await with_timeout(empty.recv(), 1h); });
      add([&]() -> Task<void> { (void)co_await with_stop(empty.recv(), stop.get_token()); });
      add([&]() -> Task<void> { (void)co_await pool.run([&] { while (!may_end) std::this_thread::sleep_for(1ms); }); });
      with_dispatcher(
          [&](Dispatcher &d) {
            d.post([&] {
              for (auto &t : tasks) {
                if (with_start) (void)t.start();
                else (void)t.resume();
              }
            });
          },
          [&](Dispatcher &) { while (began != static_cast<int>(tasks.size())) std::this_thread::yield(); });
      if (then == Then::Detach)
        for (auto &t : tasks) {
          left->push_back(t.handle);
          t.detach();
        }
      if (then != Then::Destroy) {
        empty.close();
        full.close();
        stop.request_stop();
      }
      may_end = true;
      tasks.clear();
      if (then != Then::Detach) {
        EXPECT_EQ(token.use_count(), 1);
      }
    }
  }
  for (const int fd : ends) ::close(fd);
}

/// Like those of the library for each connection: nobody has them, and in_flight() does not count them.
TEST_P(Lifecycle, CoroutinesThatBelongToNobody) {
  static auto *const channels = new std::vector<std::shared_ptr<AsyncChannel<int>>>;
  const auto channel = std::make_shared<AsyncChannel<int>>(1);
  channels->push_back(channel);
  std::atomic<int> went_on{0};
  const auto receives = [&](AsyncChannel<int> &c) -> Task<void> {
    (void)co_await c.recv();
    ++went_on;
  };
  const auto begins = [&]() -> Task<void> {
    for (int i = 0; i < 3; ++i) {
      auto t = receives(*channel);
      const auto h = t.handle;
      t.detach();
      h.resume();
    }
    co_return;
  };
  with_dispatcher([&](Dispatcher &d) { d.spawn(begins()); },
                  [&](Dispatcher &) {
                    EXPECT_TRUE(channel->try_send(1));
                    while (went_on != 1) std::this_thread::yield();
                  });
  channel->close();
  EXPECT_EQ(went_on, 1);
}

/// Dispatchers that come and go do not leave anything behind, whatever was waiting.
TEST_P(Lifecycle, ManyDispatchers) {
  const int before = [] { const int fd = dup(0); close(fd); return fd; }();
  for (int i = 0; i < 300; ++i) {
    auto channel = std::make_unique<AsyncChannel<int>>(1);
    auto p = PipelineBuilder<int>{}.add<int>(passes(nullptr)).build();
    Dispatcher d(1, GetParam().second);
    ASSERT_TRUE(p.start(d));
    if (i % 3 == 0) d.spawn([]() -> Task<void> { co_await sleep(1h); }());
    std::jthread t([&] { d.run(); });
    EXPECT_TRUE(p.try_push(i));
    d.stop();
  }
  const int after = [] { const int fd = dup(0); close(fd); return fd; }();
  EXPECT_LE(after, before + 2);
}

/// On one dispatcher for a long time: what is gone is not remembered for ever, and not stopped twice.
TEST_P(Lifecycle, ManyPipelinesOnOne) {
  const auto token = std::make_shared<int>();
  with_dispatcher([](Dispatcher &) {},
                  [&](Dispatcher &d) {
                    for (int i = 0; i < 1000; ++i) {
                      auto p = PipelineBuilder<int>{}.add<int>(passes(token)).build();
                      ASSERT_TRUE(p.start(d));
                    }
                  });
  EXPECT_EQ(token.use_count(), 1);
}

} // namespace
