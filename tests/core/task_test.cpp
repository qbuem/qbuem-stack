// Task: the stack does not grow, wherever and whenever the awaited coroutine ends.

#include "test.hpp"

#include <unistd.h>

#include <qbuem/channel/async_channel.hpp>
#include <qbuem/core/awaiters.hpp>
#include <qbuem/core/dispatcher.hpp>
#include <qbuem/core/task.hpp>

#include <atomic>
#include <chrono>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>

using namespace qbuem;
using namespace std::chrono_literals;

namespace {

Task<int> number(int i) { co_return i; }
Task<void> nothing() { co_return; }

struct Yield {
  Reactor *to;
  bool await_ready() const noexcept { return false; }
  void await_suspend(std::coroutine_handle<> h) const {
    to->post([h] { h.resume(); });
  }
  void await_resume() const noexcept {}
};

} // namespace

// GCC without -O2 or with a sanitizer used to leave some frames on the stack for each of these.
TEST(TaskStack, ManyAwaitsThatAreReadyAtOnce) {
  constexpr int kMany = 500'000;
  long sum = 0;
  auto t = [](long &out) -> Task<void> {
    for (int i = 0; i < kMany; ++i) {
      out += co_await number(1);
      co_await nothing();
    }
  }(sum);
  EXPECT_FALSE(t.resume());
  EXPECT_EQ(sum, kMany);
}

TEST(TaskStack, DeepNesting) {
  struct R {
    static Task<int> sum(int n) {
      if (n == 0) co_return 0;
      co_return n + co_await sum(n - 1);
    }
  };
  auto t = R::sum(1000);
  t.resume();
  EXPECT_EQ(t.await_resume(), 500'500);
}

// The awaited task goes to another thread and ends there, while this one may still be about to
// suspend. Ten thousand times each of: ends here, ends elsewhere, comes back.
TEST(TaskThreads, EndsAnywhere) {
  Dispatcher d(3);
  std::thread runner([&] { d.run(); });
  std::array<Reactor *, 3> r{d.get_worker_reactor(0), d.get_worker_reactor(1), d.get_worker_reactor(2)};
  constexpr int kEach = 10'000;
  std::atomic<int> done{0};
  std::atomic<long> sum{0};
  for (size_t c = 0; c < 6; ++c)
    d.spawn([](std::array<Reactor *, 3> to, size_t start, std::atomic<long> &out, std::atomic<int> &end) -> Task<void> {
      for (size_t i = 0; i < kEach; ++i) {
        auto value = std::make_unique<int>(1); // in the frame, for the sanitizers
        const auto child = [](Reactor *a, Reactor *b, const int &v, size_t kind) -> Task<std::unique_ptr<int>> {
          if (kind != 0) co_await Yield{a};
          if (kind == 2) co_await Yield{b};
          co_return std::make_unique<int>(v);
        };
        out += *co_await child(to[(start + i) % 3], to[(start + i + 1) % 3], *value, i % 3);
      }
      end.fetch_add(1);
    }(r, c, sum, done));
  for (int i = 0; i < 6000 && done < 6; ++i) std::this_thread::sleep_for(10ms);
  EXPECT_EQ(done, 6);
  EXPECT_EQ(sum, 6L * kEach);
  d.stop();
  runner.join();
}

TEST(TaskErrors, ExceptionsReachWhoeverAwaits) {
  std::string what;
  auto t = [](std::string &out) -> Task<void> {
    for (int i = 0; i < 2; ++i) {
      try {
        if (i == 0) (void)co_await []() -> Task<int> { throw std::runtime_error("a"); co_return 1; }();
        else co_await []() -> Task<void> { throw std::runtime_error("b"); co_return; }();
      } catch (const std::runtime_error &e) {
        out += e.what();
      }
    }
  }(what);
  t.resume();
  EXPECT_EQ(what, "ab");
}

TEST(TaskLife, DetachBeforeAndAfterTheEnd) {
  auto alive = std::make_shared<int>(0);
  const auto hold = [](std::shared_ptr<int> p) -> Task<void> { co_return (void)p; };
  auto a = hold(alive);
  a.resume();
  a.detach();
  auto b = hold(alive);
  const auto h = b.handle;
  b.detach();
  h.resume();
  { auto never_started = hold(alive); }
  EXPECT_EQ(alive.use_count(), 1);
}

TEST(TaskLife, DetachAfterStart) {
  const auto alive = std::make_shared<int>(0);
  auto a = [](std::shared_ptr<int> p) -> Task<void> { co_return (void)p; }(alive);
  EXPECT_TRUE(a.start());
  a.detach(); // has ended
  EXPECT_EQ(alive.use_count(), 1);

  AsyncChannel<int> channel(1);
  auto b = [](std::shared_ptr<int> p, AsyncChannel<int> &c) -> Task<void> {
    (void)co_await c.recv();
    ++*p;
  }(alive, channel);
  EXPECT_FALSE(b.start());
  b.detach(); // ends later
  EXPECT_EQ(alive.use_count(), 2);
  EXPECT_TRUE(channel.try_send(1));
  EXPECT_EQ(*alive, 1);
  EXPECT_EQ(alive.use_count(), 1);
}

TEST(TaskLife, DetachAfterStartWhileItEndsInAnotherThread) {
  const auto alive = std::make_shared<int>(0);
  for (int i = 0; i < 3000; ++i) {
    AsyncChannel<int> channel(1);
    std::atomic<bool> go{false};
    auto t = [](std::shared_ptr<int> p, AsyncChannel<int> &c) -> Task<void> {
      (void)co_await c.recv();
      (void)p;
    }(alive, channel);
    EXPECT_FALSE(t.start());
    std::thread other([&] {
      while (!go) {}
      channel.try_send(1);
    });
    go = true;
    for (int k = 0; k < i % 200; ++k) std::atomic_signal_fence(std::memory_order_seq_cst);
    t.detach();
    other.join();
    ASSERT_EQ(alive.use_count(), 1) << i;
  }
}

/// The dispatcher counts them, so that what they may use stays.
TEST(TaskLife, DetachAfterStartInADispatcher) {
  const auto alive = std::make_shared<int>(0);
  {
    Dispatcher d(1);
    d.spawn([](Dispatcher &disp, std::shared_ptr<int> p) -> Task<void> {
      const auto waits = [](std::shared_ptr<int> q, int ms) -> Task<void> {
        if (ms > 0) co_await qbuem::sleep(ms);
        ++*q;
      };
      for (const int ms : {0, 2, 5}) {
        auto t = waits(p, ms);
        EXPECT_EQ(t.start(), ms == 0);
        t.detach();
      }
      co_await qbuem::sleep(30);
      disp.stop();
    }(d, alive));
    d.run();
  }
  EXPECT_EQ(*alive, 3);
  EXPECT_EQ(alive.use_count(), 1);
}

// Coroutines that jump between reactors when the dispatcher is destroyed: all reactors have to be
// there until the last one is quiet.
TEST(DispatcherEnd, LeftoversMayPostToOtherReactors) {
  for (int round = 0; round < 50; ++round) {
    auto alive = std::make_shared<int>(0);
    {
      Dispatcher d(4);
      std::thread runner([&] { d.run(); });
      for (size_t c = 0; c < 8; ++c)
        d.spawn([](Dispatcher &on, size_t start, std::shared_ptr<int> p) -> Task<void> {
          for (size_t i = 0; i < 20; ++i) co_await Yield{on.get_worker_reactor(static_cast<int>(start + i * 3))};
          (void)p;
        }(d, c, alive));
      d.stop();
      runner.join();
    }
    ASSERT_EQ(alive.use_count(), 1);
  }
}

// Started first and awaited later: several tasks side by side.
TEST(TaskStart, CanBeAwaitedWhileItIsUnderWay) {
  struct Gate {
    std::coroutine_handle<> waiting;
    bool await_ready() const noexcept { return false; }
    void await_suspend(std::coroutine_handle<> h) noexcept { waiting = h; }
    void await_resume() const noexcept {}
  } gates[2];
  int steps = 0;
  const auto work = [](Gate &g, int &n, int value) -> qbuem::Task<int> {
    ++n;
    co_await g;
    ++n;
    co_return value;
  };
  int sum = 0;
  auto all = [](auto f, Gate *g, int &n, int &out) -> qbuem::Task<void> {
    auto a = f(g[0], n, 1);
    auto b = f(g[1], n, 2);
    a.resume();
    b.resume();
    b.resume(); // of no effect
    out = co_await a;
    out += co_await b;
  }(work, gates, steps, sum);
  all.resume();
  EXPECT_EQ(steps, 2); // both have begun, none went on
  gates[1].waiting.resume();
  EXPECT_EQ(steps, 3);
  EXPECT_EQ(sum, 0);
  gates[0].waiting.resume();
  EXPECT_EQ(steps, 4);
  EXPECT_EQ(sum, 3);
}

TEST(TaskStart, FinishedOrNot) {
  EXPECT_TRUE(nothing().start());
  auto n = number(5);
  EXPECT_TRUE(n.start());
  EXPECT_TRUE(n.await_ready());
  EXPECT_EQ(n.await_resume(), 5);

  auto bad = []() -> Task<int> {
    throw std::runtime_error("bad");
    co_return 1;
  }();
  EXPECT_TRUE(bad.start());
  EXPECT_THROW((void)bad.await_resume(), std::runtime_error);
  EXPECT_TRUE(Task<void>(nullptr).start());
}

// Where the coroutine goes on in another thread, that may end it before, while or after it is awaited.
TEST(TaskStart, EndsInAnotherThreadAtAnyTime) {
  Dispatcher d(2);
  std::thread loop([&] { d.run(); });
  struct Hop {
    Dispatcher *to;
    size_t worker;
    bool await_ready() const noexcept { return false; }
    void await_suspend(std::coroutine_handle<> h) const { to->post_to(worker, [h] { h.resume(); }); }
    void await_resume() const noexcept {}
  };
  std::atomic<int> sum{0};
  std::atomic<int> caught{0};
  std::atomic<int> ended{0};
  constexpr int kRounds = 20'000;
  for (int w = 0; w < 2; ++w)
    d.spawn([](Dispatcher &d, size_t here, std::atomic<int> &sum, std::atomic<int> &caught, std::atomic<int> &ended) -> Task<void> {
      for (int i = 0; i < kRounds; ++i) {
        co_await Hop{&d, here};
        auto t = [](Dispatcher &d, size_t there, int i) -> Task<int> {
          if (i % 4 != 0) co_await Hop{&d, there};
          if (i % 8 == 1) throw std::runtime_error("x");
          co_return 1;
        }(d, 1 - here, i);
        const bool finished = t.start();
        for (int spin = 0; spin < i % 300; ++spin) {
          asm volatile("" : : "r"(spin)); // or the loop is optimized away
        }
        try {
          if (finished) sum += t.await_resume();
          else sum += co_await t;
        } catch (const std::runtime_error &) {
          ++caught;
        }
      }
      ++ended;
    }(d, static_cast<size_t>(w), sum, caught, ended));
  while (ended < 2) std::this_thread::sleep_for(1ms);
  d.stop();
  loop.join();
  EXPECT_EQ(caught, 2 * kRounds / 8);
  EXPECT_EQ(sum, 2 * kRounds - 2 * kRounds / 8);
}

TEST(Step, ValueOrTask) {
  const auto t = []() -> Task<void> {
    Step<std::string> ready = "abc";
    EXPECT_TRUE(ready.await_ready());
    EXPECT_EQ(co_await ready, "abc");
    Step<int> later = number(7);
    EXPECT_FALSE(later.await_ready());
    EXPECT_EQ(co_await later, 7);
    Task<int> a = Step<int>(8);
    Task<int> b = Step<int>(number(9));
    EXPECT_EQ(co_await a + co_await b, 17);
    co_await Step<void>();
    co_await Step<void>(nothing());
    Task<void> c = Step<void>();
    co_await c;
    Step<std::unique_ptr<int>> only_moved = std::make_unique<int>(3);
    EXPECT_EQ(*co_await only_moved, 3);
    Step<Result<int>> failed = std::unexpected(std::make_error_code(std::errc::timed_out));
    EXPECT_FALSE(co_await failed);
  }();
  EXPECT_FALSE(t.resume());
}

TEST(TaskErrors, WhatNobodyAwaits) {
  std::vector<std::string> told;
  set_unhandled_exception_handler([&](const std::exception_ptr &e) {
    try {
      std::rethrow_exception(e);
    } catch (const std::exception &x) {
      told.emplace_back(x.what());
    }
  });
  {
    auto t = []() -> Task<void> {
      throw std::runtime_error("lost");
      co_return;
    }();
    t.resume();
    t.detach();
  }
  EXPECT_EQ(told, std::vector<std::string>{"lost"});
  told.clear();
  for (const bool waits : {false, true}) { // start() keeps it for somebody, and then there is nobody
    AsyncChannel<int> channel(1);
    auto t = [](AsyncChannel<int> &c, bool first) -> Task<void> {
      if (first) (void)co_await c.recv();
      throw std::runtime_error("kept");
    }(channel, waits);
    EXPECT_EQ(t.start(), !waits);
    EXPECT_TRUE(told.empty());
    t.detach();
    channel.try_send(1);
    EXPECT_EQ(told, std::vector<std::string>{"kept"});
    told.clear();
  }
  told.emplace_back("lost");
  {
    Dispatcher d(1);
    d.spawn([]() -> Task<Result<void>> { throw std::runtime_error("spawned"); co_return Result<void>{}; }());
    std::jthread t([&] { d.run(); });
    EXPECT_EQ(d.drain(std::chrono::seconds(5)), 0U);
    d.stop();
  }
  EXPECT_EQ(told, (std::vector<std::string>{"lost", "spawned"}));
  set_unhandled_exception_handler(nullptr);
}

TEST(DispatcherSpawn, CountsWhateverIsGiven) {
  Dispatcher d(2);
  std::jthread t([&] { d.run(); });
  std::atomic<int> ended{0};
  struct Memory { // freed before the count says that it has ended
    std::atomic<int> *n;
    ~Memory() { ++*n; }
  };
  const auto work = [](std::shared_ptr<Memory> m, bool waits) -> Task<void> {
    if (waits) co_await sleep(5);
    (void)m;
  };
  const auto result = [](std::shared_ptr<Memory> m) -> Task<Result<void>> {
    (void)m;
    co_return std::unexpected(std::make_error_code(std::errc::io_error));
  };
  d.spawn(work(std::make_shared<Memory>(&ended), false));
  d.spawn(work(std::make_shared<Memory>(&ended), true));
  d.spawn(result(std::make_shared<Memory>(&ended)));
  d.spawn_on(1, result(std::make_shared<Memory>(&ended)));
  auto finished = work(std::make_shared<Memory>(&ended), false);
  finished.resume();
  d.spawn(std::move(finished));
  auto ahead = work(std::make_shared<Memory>(&ended), false);
  EXPECT_TRUE(ahead.start());
  d.spawn(std::move(ahead));
  d.spawn_on(2, work(std::make_shared<Memory>(&ended), false)); // there is none: it never begins
  EXPECT_EQ(d.drain(std::chrono::seconds(5)), 0U);
  EXPECT_EQ(ended, 7);
}

TEST(DispatcherEvents, Listeners) {
  Dispatcher d(2);
  std::array<int, 2> ends{};
  ASSERT_EQ(::pipe(ends.data()), 0);
  std::atomic<int> calls{0};
  const auto callback = [&](int fd) {
    char c = 0;
    calls += static_cast<int>(::read(fd, &c, 1));
    d.stop();
  };
  EXPECT_EQ(d.register_listener_at(ends[0], 2, callback).error(), std::errc::invalid_argument);
  for (int i = 0; i < 2; ++i) {
    ASSERT_TRUE(i == 0 ? d.register_listener(ends[0], callback) : d.register_listener_at(ends[0], 1, callback));
    ASSERT_EQ(::write(ends[1], "x", 1), 1);
    d.run();
    EXPECT_EQ(calls, i + 1);
    d.post_to(static_cast<size_t>(i), [&, i] { (void)d.get_worker_reactor(i)->unregister_event(ends[0], EventType::Read); });
    d.post_to(static_cast<size_t>(i), [&] { d.stop(); });
    d.run();
  }
  ::close(ends[0]);
  ::close(ends[1]);
}
