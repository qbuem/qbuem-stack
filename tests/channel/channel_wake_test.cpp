/**
 * @file channel_wake_test.cpp
 * @brief The ways in which a coroutine that waits for a channel goes on: woken by its own thread, by another
 *        one, or looking for itself because the reactor polls. And that it can be destroyed in each of them.
 */

#include "test.hpp"

#include "reactor_kinds.hpp"

#include <qbuem/core/awaiters.hpp>
#include <qbuem/core/dispatcher.hpp>
#include <qbuem/channel/async_channel.hpp>
#include <qbuem/channel/priority_channel.hpp>
#include <qbuem/channel/spsc_channel.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <coroutine>
#include <memory>
#include <string>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

using namespace qbuem;
using namespace std::chrono_literals;

namespace {

template <typename Pred>
bool eventually(Pred p) {
  for (const auto end = std::chrono::steady_clock::now() + 20s; std::chrono::steady_clock::now() < end;) {
    if (p()) return true;
    std::this_thread::sleep_for(100us);
  }
  return p();
}

struct Note : Reactor::Soon {
  std::vector<int> *log = nullptr;
  int n = 0;
  Note *again = nullptr;
  Reactor *reactor = nullptr;
  Note() {
    run_ = [](Soon *s) {
      auto *me = static_cast<Note *>(s);
      me->log->push_back(me->n);
      if (me->again != nullptr) me->reactor->run_soon(std::exchange(me->again, nullptr));
    };
  }
};

/// A coroutine that belongs to whoever has this, and is destroyed with it.
struct Owned {
  struct promise_type {
    Owned get_return_object() { return Owned(std::coroutine_handle<promise_type>::from_promise(*this)); }
    std::suspend_never initial_suspend() noexcept { return {}; }
    std::suspend_always final_suspend() noexcept { return {}; }
    void return_void() {}
    void unhandled_exception() { std::terminate(); }
  };
  explicit Owned(std::coroutine_handle<promise_type> c) : h(c) {}
  Owned(Owned &&o) noexcept : h(std::exchange(o.h, nullptr)) {}
  Owned &operator=(Owned &&o) noexcept {
    std::swap(h, o.h);
    return *this;
  }
  ~Owned() {
    if (h) h.destroy();
  }
  std::coroutine_handle<promise_type> h;
};

using Kind = std::tuple<NamedReactor, bool>;
class ChannelWake : public ::testing::TestWithParam<Kind> {
protected:
  ChannelWake() : d(2, std::get<0>(GetParam()).second) {
    if (std::get<1>(GetParam())) d.set_busy_poll(200us);
    t = std::jthread([this] { d.run(); });
  }
  ~ChannelWake() override { d.stop(); }
  Dispatcher d;
  std::jthread t;
};
INSTANTIATE_TEST_SUITE_P(Reactors, ChannelWake, ::testing::Combine(::testing::ValuesIn(kinds()), ::testing::Bool()),
                         [](const auto &i) { return std::get<0>(i.param).first + (std::get<1>(i.param) ? "Polls" : "Sleeps"); });

template <typename Channel>
Task<void> receive(Channel &c, std::atomic<uint64_t> &sum, std::atomic<int> &done) {
  while (auto v = co_await c.recv()) sum += *v;
  ++done;
}
template <typename Channel>
Task<void> send(Channel &c, uint64_t n, std::atomic<int> &done) {
  for (uint64_t i = 1; i <= n; ++i)
    if (!co_await c.send(i)) break;
  ++done;
}

} // namespace

TEST(RunSoon, InOrderAndCancelled) {
  auto r = make_reactor(ReactorKind::Default);
  Reactor::set_current(r.get());
  std::vector<int> log;
  std::array<Note, 6> notes;
  for (int i = 0; i < 6; ++i) {
    notes[static_cast<size_t>(i)].n = i;
    notes[static_cast<size_t>(i)].log = &log;
    notes[static_cast<size_t>(i)].reactor = r.get();
  }
  for (size_t i = 0; i < 5; ++i) i % 2 == 0 ? r->run_soon(&notes[i]) : r->run_soon_from_any(&notes[i]);
  r->cancel_soon(&notes[0]); // the first
  r->cancel_soon(&notes[3]); // from the inbox
  r->cancel_soon(&notes[4]);
  notes[2].again = &notes[5];
  ASSERT_TRUE(r->poll(0));
  std::ranges::sort(log);
  EXPECT_EQ(log, (std::vector<int>{1, 2, 5}));
  r->run_soon(&notes[0]);
  r->run_soon(&notes[1]);
  r->cancel_soon(&notes[1]); // the last
  r->run_soon(&notes[2]);
  EXPECT_GT(r->run_leftovers(), 0U);
  EXPECT_EQ(std::vector<int>(log.begin() + 3, log.end()), (std::vector<int>{0, 2}));
  Reactor::set_current(nullptr);
}

// To take back what is not there must not take the others with it.
TEST(RunSoon, TakenBackWithoutBeingThere) {
  auto r = make_reactor(ReactorKind::Default);
  Reactor::set_current(r.get());
  std::vector<int> log;
  std::array<Note, 5> notes;
  for (size_t i = 0; i < notes.size(); ++i) {
    notes[i].log = &log;
    notes[i].n = static_cast<int>(i);
  }
  r->run_soon(&notes[0]);
  r->run_soon(&notes[1]);
  r->run_next_turn(&notes[2]);
  r->run_next_turn(&notes[3]);
  r->cancel_soon(&notes[4]); // never was
  r->cancel_soon(&notes[1]);
  r->cancel_soon(&notes[1]); // no longer is
  ASSERT_TRUE(r->poll(0));
  ASSERT_TRUE(r->poll(0));
  r->cancel_soon(&notes[0]); // has run
  std::ranges::sort(log);
  EXPECT_EQ(log, (std::vector<int>{0, 2, 3}));
  Reactor::set_current(nullptr);
}

TEST(RunSoon, FromManyThreads) {
  auto r = make_reactor(ReactorKind::Default);
  std::atomic<bool> stop{false};
  std::jthread loop([&] {
    Reactor::set_current(r.get());
    while (!stop) (void)r->poll(-1);
    Reactor::set_current(nullptr);
  });
  struct Count : Reactor::Soon {
    std::atomic<uint64_t> *sum = nullptr;
    std::atomic<bool> free{true};
    Count() {
      run_ = [](Soon *s) {
        auto *me = static_cast<Count *>(s);
        ++*me->sum;
        me->free = true;
      };
    }
  };
  std::atomic<uint64_t> sum{0};
  {
    std::vector<std::jthread> threads;
    for (int k = 0; k < 4; ++k)
      threads.emplace_back([&] {
        Count c;
        c.sum = &sum;
        for (int i = 0; i < 5000; ++i) {
          while (!c.free.exchange(false)) std::this_thread::yield();
          r->run_soon_from_any(&c);
          if (i % 1000 == 0) std::this_thread::sleep_for(1ms); // so that the loop sleeps
        }
        while (!c.free) std::this_thread::yield();
      });
  }
  EXPECT_EQ(sum, 20000U);
  stop = true;
  r->stop();
}

TEST_P(ChannelWake, EverythingArrives) {
  const auto run = [&](auto &c, uint64_t n) {
    std::atomic<uint64_t> sum{0};
    std::atomic<int> received{0};
    std::atomic<int> sent{0};
    d.spawn_on(0, receive(c, sum, received));
    d.spawn_on(1, send(c, n, sent));
    ASSERT_TRUE(eventually([&] { return sent == 1; }));
    c.close();
    ASSERT_TRUE(eventually([&] { return received == 1; }));
    EXPECT_EQ(sum, n * (n + 1) / 2);
  };
  for (const size_t capacity : {2, 4, 64}) {
    AsyncChannel<uint64_t> a(capacity);
    run(a, 20000);
    SpscChannel<uint64_t> s(capacity);
    run(s, 20000);
    PriorityChannel<uint64_t> p(capacity);
    run(p, 20000);
  }
}

TEST_P(ChannelWake, ManyOnBothSides) {
  AsyncChannel<uint64_t> c(4);
  std::atomic<uint64_t> sum{0};
  std::atomic<int> received{0};
  std::atomic<int> sent{0};
  constexpr int kEach = 20; // more than a reactor likes to look for
  constexpr uint64_t kItems = 500;
  for (size_t i = 0; i < kEach; ++i) {
    d.spawn_on(i % 2, receive(c, sum, received));
    d.spawn_on(i % 2, send(c, kItems, sent));
  }
  ASSERT_TRUE(eventually([&] { return sent == kEach; }));
  c.close();
  ASSERT_TRUE(eventually([&] { return received == kEach; }));
  EXPECT_EQ(sum, kEach * kItems * (kItems + 1) / 2);
}

TEST_P(ChannelWake, CloseFindsThoseWhoLook) {
  for (int round = 0; round < 100; ++round) {
    AsyncChannel<uint64_t> c(4);
    std::atomic<uint64_t> sum{0};
    std::atomic<int> done{0};
    d.spawn_on(0, receive(c, sum, done));
    d.spawn_on(1, receive(c, sum, done));
    while (!c.try_send(1)) {}
    ASSERT_TRUE(eventually([&] { return sum == 1; }));
    if (round % 4 == 0) std::this_thread::sleep_for(500us); // asleep by now
    c.close();
    ASSERT_TRUE(eventually([&] { return done == 2; }));
  }
}

TEST_P(ChannelWake, ForALimitedTime) {
  AsyncChannel<uint64_t> c(4);
  std::atomic<int> got{0};
  std::atomic<int> late{0};
  std::atomic<int> done{0};
  d.spawn_on(0, [](auto &ch, auto &g, auto &l, auto &e) -> Task<void> {
    while (g < 200) {
      const auto until = std::chrono::steady_clock::now() + 300us;
      if (co_await ch.recv_until(until)) ++g;
      else if (std::chrono::steady_clock::now() >= until - 1ms) ++l;
      else ADD_FAILURE() << "too early";
    }
    ++e;
  }(c, got, late, done));
  for (int i = 0; i < 200; ++i) {
    while (!c.try_send(1)) std::this_thread::yield();
    if (i % 10 == 0) std::this_thread::sleep_for(3ms);
  }
  EXPECT_TRUE(eventually([&] { return done == 1; }));
  EXPECT_GT(late, 0);
}

// A receiver that goes away must neither take an item with it nor a wake-up that another needs.
TEST_P(ChannelWake, DestroyedAtAnyMoment) {
  AsyncChannel<uint64_t> c(1024);
  std::atomic<uint64_t> sum{0};
  std::atomic<int> done{0};
  std::atomic<bool> stop{false};
  d.spawn_on(1, receive(c, sum, done));
  d.spawn_on(0, [](auto &ch, auto &s, auto &end, auto &e) -> Task<void> {
    const auto wait = [](auto &q, auto &total) -> Owned {
      while (auto v = co_await q.recv()) total += *v;
    };
    std::vector<Owned> some;
    for (uint32_t i = 0; !end; ++i) {
      if (some.size() < 3) some.push_back(wait(ch, s));
      else some[i % 3] = wait(ch, s);
      if (i % 3 == 0) co_await AsyncSleep(i % 50 == 0 ? std::chrono::nanoseconds(1ms) : 1ns);
    }
    some.clear();
    ++e;
  }(c, sum, stop, done));
  uint64_t sent = 0;
  for (uint64_t i = 1; i <= 30000; ++i) {
    while (!c.try_send(i)) std::this_thread::yield();
    sent += i;
    if (i % 100 == 0) std::this_thread::sleep_for(50us);
  }
  EXPECT_TRUE(eventually([&] { return sum == sent; })) << sum << " of " << sent;
  stop = true;
  EXPECT_TRUE(eventually([&] { return done == 1; }));
  c.close();
  EXPECT_TRUE(eventually([&] { return done == 2; }));
}
