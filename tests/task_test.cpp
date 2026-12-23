// Task: the stack does not grow, wherever and whenever the awaited coroutine ends.

#include <gtest/gtest.h>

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
