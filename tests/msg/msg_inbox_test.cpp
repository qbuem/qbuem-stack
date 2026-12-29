/**
 * @file msg_inbox_test.cpp
 * @brief Inboxes: every way to send and to answer, and all that can go wrong.
 */

#include "test.hpp"

#include <qbuem/core/awaiters.hpp>
#include <qbuem/core/dispatcher.hpp>
#include <qbuem/msg/inbox.hpp>

#include <atomic>
#include <chrono>
#include <future>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

using namespace qbuem;
using namespace std::chrono_literals;

namespace calc {
struct Sum {
  int64_t value;
};
struct Add { // answered at once
  using Answer = Sum;
  int64_t a = 0, b = 0;
};
struct AddSlowly { // answered by a task
  using Answer = Sum;
  int64_t a = 0, b = 0;
  std::chrono::milliseconds time{1};
};
struct Keep { // answered later, or never
  using Answer = Sum;
};
struct Fail {
  using Answer = Sum;
  bool throws = false;
};
struct Plain { // the answer is no Result
  using Answer = int;
  int n = 0;
};
struct Note {
  int n = 0;
};
struct SlowNote {
  std::chrono::milliseconds time{1};
};
struct Parcel { // can only be moved
  std::unique_ptr<int> what;
};
using Api = Protocol<Add, AddSlowly, Keep, Fail, Plain, Note, SlowNote, Parcel>;
} // namespace calc

namespace {

struct Calc {
  Result<calc::Sum> on(calc::Add &m) {
    ++began;
    return calc::Sum{m.a + m.b};
  }
  Task<Result<calc::Sum>> on(calc::AddSlowly &m) {
    most = std::max(most.load(), ++inside);
    co_await sleep(m.time);
    --inside;
    co_return calc::Sum{m.a + m.b};
  }
  void on(calc::Keep & /*m*/, Reply<calc::Sum> r) { kept.push_back(std::move(r)); }
  Result<calc::Sum> on(calc::Fail &m) {
    if (m.throws) throw std::runtime_error("no");
    return unexpected(std::make_error_code(std::errc::permission_denied));
  }
  static Task<int> on(calc::Plain &m) { co_return m.n * 2; }
  void on(calc::Note &m) { notes.push_back(m.n); }
  static Task<void> on(calc::SlowNote &m) { co_await sleep(m.time); }
  void on(calc::Parcel &m) { notes.push_back(*m.what); }

  std::atomic<int> began{0}, inside{0}, most{0};
  std::vector<int> notes; // only read when it has ended, or on its thread
  std::vector<Reply<calc::Sum>> kept;
};

/// A module with threads. The tests run on the thread 0, the module on `where`.
struct World {
  explicit World(size_t where = 1, size_t capacity = 64, size_t at_once = 1) : box(std::in_place, capacity), to(box->address()) {
    d.spawn_on(where, box->serve(module, at_once));
  }
  ~World() { end(); }
  void end() {
    if (box) box->close();
    d.drain(20s);
    d.stop();
    if (t.joinable()) t.join();
    box.reset();
  }
  template <typename F>
  void run(F f) { // the coroutine is made by f, which lives until it has ended
    const auto done = std::make_shared<std::promise<void>>(); // set_value() may still be at it when we go on
    const auto all = [](F &g, std::shared_ptr<std::promise<void>> p) -> Task<void> {
      co_await g();
      p->set_value();
    };
    d.spawn_on(0, all(f, done));
    ASSERT_TRUE(done->get_future().wait_for(30s) == std::future_status::ready);
  }
  Dispatcher d{2};
  std::thread t{[this] { d.run(); }};
  Calc module;
  std::optional<Inbox<calc::Api>> box;
  Address<calc::Api> to;
};
bool is(const auto &r, std::errc e) { return !r && r.error() == e; }

} // namespace

TEST(MsgInbox, EveryKindOfAnswer) {
  for (const size_t where : {0U, 1U}) {
    World w(where);
    w.run([&]() -> Task<void> {
      const auto a = co_await w.to.ask(calc::Add{1, 2}, 5s);
      EXPECT_TRUE(a && a->value == 3);
      const auto b = co_await w.to.ask(calc::AddSlowly{3, 4}, 5s);
      EXPECT_TRUE(b && b->value == 7);
      const auto c = co_await w.to.ask(calc::Plain{21}, 5s);
      EXPECT_TRUE(c && *c == 42);
      const auto d = co_await w.to.ask(calc::Fail{}, 5s);
      EXPECT_TRUE(is(d, std::errc::permission_denied));
      const auto e = co_await w.to.ask(calc::Fail{true}, 5s);
      EXPECT_FALSE(e);
      EXPECT_TRUE(w.to.tell(calc::Note{5}));
      EXPECT_TRUE(w.to.tell(calc::SlowNote{}));
      EXPECT_TRUE(w.to.tell(calc::Parcel{std::make_unique<int>(6)}));
    });
    w.end();
    EXPECT_EQ(w.module.notes, (std::vector<int>{5, 6}));
  }
}

TEST(MsgInbox, AnAnswerLaterFromAnotherThread) {
  World w;
  w.run([&]() -> Task<void> {
    auto late = std::async(std::launch::async, [&] {
      while (true) { // until the module has it
        const auto n = w.to.ask_blocking(calc::Plain{1}, 5s);
        EXPECT_TRUE(n);
        const auto p = std::make_shared<std::promise<bool>>();
        w.d.post_to(1, [&w, p] {
          if (!w.module.kept.empty()) {
            auto r = std::move(w.module.kept.back());
            w.module.kept.clear();
            std::thread([r = std::move(r)]() mutable {
              r(calc::Sum{9});
              r(calc::Sum{10}); // does nothing
            }).join();
            p->set_value(true);
          } else {
            p->set_value(false);
          }
        });
        if (p->get_future().get()) return;
      }
    });
    const auto a = co_await w.to.ask(calc::Keep{}, 10s);
    EXPECT_TRUE(a && a->value == 9);
    late.get();
  });
}

TEST(MsgInbox, NoAnswerIsAnErrorAtOnce) {
  World w(0);
  w.run([&]() -> Task<void> {
    const auto t = std::chrono::steady_clock::now();
    auto clear = [](World &world) -> Task<void> {
      co_await sleep(5ms);
      world.module.kept.clear();
    };
    w.d.spawn_on(0, clear(w));
    const auto a = co_await w.to.ask(calc::Keep{}, 20s);
    EXPECT_TRUE(is(a, std::errc::connection_reset));
    EXPECT_FALSE(surely_not_done(a.error()));
    EXPECT_LT(std::chrono::steady_clock::now() - t, 10s);
  });
}

TEST(MsgInbox, TheTimeIsOver) {
  World w(0);
  w.run([&]() -> Task<void> {
    const auto a = co_await w.to.ask(calc::AddSlowly{1, 2, 500ms}, 10ms);
    EXPECT_TRUE(is(a, std::errc::timed_out));
    // The module is still at it. A question that has to wait longer than its time is not begun at all.
    const auto b = co_await w.to.ask(calc::Add{1, 2}, 10ms);
    EXPECT_TRUE(is(b, std::errc::timed_out));
    const auto c = co_await w.to.ask(calc::Plain{1}, 10s);
    EXPECT_TRUE(c);
    EXPECT_EQ(w.module.began.load(), 0);
    EXPECT_TRUE(is(co_await w.to.ask(calc::Add{}, 0ms), std::errc::timed_out));
  });
}

TEST(MsgInbox, NoRoom) {
  World w(0, 4);
  w.run([&]() -> Task<void> {
    int sent = 0;
    while (w.to.tell(calc::Note{sent})) ++sent; // the module cannot run meanwhile: this is its thread
    EXPECT_EQ(sent, 4);
    EXPECT_TRUE(is(w.to.tell(calc::Note{}), std::errc::no_buffer_space));
    const auto a = co_await w.to.ask(calc::Add{}, 5s);
    EXPECT_TRUE(is(a, std::errc::no_buffer_space));
    EXPECT_TRUE(surely_not_done(a.error()));
    EXPECT_TRUE(w.to.tell(calc::Note{100}, Priority::High)); // it has room of its own
    const auto s = co_await w.to.send(calc::Note{4}, 5s);    // waits
    EXPECT_TRUE(s);
  });
  w.end();
  EXPECT_EQ(w.module.notes, (std::vector<int>{100, 0, 1, 2, 3, 4}));
}

TEST(MsgInbox, WaitsForRoomNotForEver) {
  World w(0, 2);
  w.run([&]() -> Task<void> {
    EXPECT_TRUE(w.to.tell(calc::SlowNote{200ms}));
    co_await sleep(5ms); // it has begun
    while (w.to.tell(calc::Note{1})) {}
    const auto s = co_await w.to.send(calc::Note{2}, 10ms);
    EXPECT_TRUE(is(s, std::errc::no_buffer_space));
  });
  w.end();
  EXPECT_EQ(w.module.notes, (std::vector<int>{1, 1}));
}

TEST(MsgInbox, TheEndOfAModule) {
  World w(0, 64);
  w.run([&]() -> Task<void> {
    for (int i = 0; i < 10; ++i) EXPECT_TRUE(w.to.tell(calc::Note{i}));
    w.box->close(); // what is there is done
    EXPECT_TRUE(is(w.to.tell(calc::Note{}), std::errc::not_connected));
    EXPECT_TRUE(is(co_await w.to.ask(calc::Add{}, 1s), std::errc::not_connected));
    EXPECT_TRUE(is(co_await w.to.send(calc::Note{}, 1s), std::errc::not_connected));
  });
  w.end();
  EXPECT_EQ(w.module.notes.size(), 10U);
  EXPECT_TRUE(is(w.to.tell(calc::Note{}), std::errc::not_connected));
  EXPECT_TRUE(is(Address<calc::Api>().tell(calc::Note{}), std::errc::not_connected));
  EXPECT_TRUE(is(Address<calc::Api>().ask_blocking(calc::Add{}, 1s), std::errc::not_connected));
  EXPECT_FALSE(Address<calc::Api>());
}

TEST(MsgInbox, NobodyHasServedIt) {
  std::optional<Inbox<calc::Api>> box(std::in_place, 8);
  const auto to = box->address();
  std::thread asks([&] {
    const auto t = std::chrono::steady_clock::now();
    const auto r = to.ask_blocking(calc::Add{}, 20s);
    EXPECT_TRUE(is(r, std::errc::connection_reset));
    EXPECT_LT(std::chrono::steady_clock::now() - t, 10s);
  });
  while (box->size_approx() == 0) std::this_thread::yield();
  box.reset();
  asks.join();
}

TEST(MsgInbox, AThreadThatWaits) {
  World w;
  const auto a = w.to.ask_blocking(calc::Add{20, 22}, 10s);
  EXPECT_TRUE(a && a->value == 42);
  EXPECT_TRUE(is(w.to.ask_blocking(calc::AddSlowly{1, 1, 100ms}, 5ms), std::errc::timed_out));
  w.run([&]() -> Task<void> {
    EXPECT_TRUE(is(w.to.ask_blocking(calc::Add{}, 1s), std::errc::resource_deadlock_would_occur));
    co_return;
  });
}

TEST(MsgInbox, SeveralAtOnce) {
  World one(1, 64, 1);
  World four(1, 64, 4);
  for (World *w : {&one, &four}) {
    w->run([&]() -> Task<void> {
      TaskGroup all;
      const auto ask = [](Address<calc::Api> to, int i) -> Task<Result<void>> {
        const auto r = co_await to.ask(calc::AddSlowly{i, i, 5ms}, 20s);
        EXPECT_TRUE(r && r->value == 2 * i);
        co_return Result<void>{};
      };
      for (int i = 0; i < 12; ++i) all.spawn(ask(w->to, i));
      (void)co_await all.join();
    });
  }
  EXPECT_EQ(one.module.most.load(), 1);
  EXPECT_EQ(four.module.most.load(), 4);
}

TEST(MsgInbox, WhoAsksMayGiveUp) { // the coroutine is destroyed while it waits
  World w;
  w.run([&]() -> Task<void> {
    for (int i = 0; i < 20; ++i) (void)co_await with_timeout(w.to.ask(calc::AddSlowly{1, 1, 1ms}, 10s), std::chrono::microseconds(50 * i));
    const auto a = co_await w.to.ask(calc::Add{1, 1}, 10s);
    EXPECT_TRUE(a);
  });
}

TEST(MsgInbox, Groups) {
  World a(0), b(1);
  Group<calc::Api> g({a.to});
  g.add(b.to);
  g.add(Address<calc::Api>());
  EXPECT_EQ(g.size(), 3U);
  a.run([&]() -> Task<void> {
    EXPECT_EQ(g.tell(calc::Note{3}), 2U);
    const auto all = co_await g.ask(calc::Add{2, 3}, 5s);
    EXPECT_EQ(all.size(), 3U);
    EXPECT_TRUE(all[0] && all[0]->value == 5 && all[1] && all[1]->value == 5 && is(all[2], std::errc::not_connected));
    const auto t = std::chrono::steady_clock::now();
    const auto late = co_await g.ask(calc::AddSlowly{1, 1, 300ms}, 20ms);
    EXPECT_TRUE(is(late[0], std::errc::timed_out) && is(late[1], std::errc::timed_out));
    EXPECT_LT(std::chrono::steady_clock::now() - t, 250ms); // at the same time, not one after the other
  });
  g.remove(a.to);
  g.remove(Address<calc::Api>());
  EXPECT_EQ(g.size(), 1U);
  EXPECT_EQ(g.tell(calc::Note{4}), 1U);
  a.end();
  b.end();
  EXPECT_EQ(b.module.notes, (std::vector<int>{3, 4}));
}

TEST(MsgInbox, ManyThreadsAndAnEndInBetween) {
  for (int round = 0; round < 20; ++round) {
    auto w = std::make_unique<World>(static_cast<size_t>(round % 2), 16, static_cast<size_t>(round % 3 + 1));
    std::atomic<int> told{0}, answered{0};
    std::atomic<bool> stop{false};
    std::vector<std::thread> threads;
    for (int t = 0; t < 3; ++t)
      threads.emplace_back([&, to = w->to] {
        while (!stop) {
          if (to.tell(calc::Note{1})) ++told;
          if (const auto r = to.ask_blocking(calc::Add{1, 1}, 5s)) {
            EXPECT_EQ(r->value, 2);
            ++answered;
          } else {
            EXPECT_TRUE(surely_not_done(r.error()) || r.error() == std::errc::connection_reset) << r.error().message();
          }
        }
      });
    std::this_thread::sleep_for(5ms);
    w->end();
    stop = true;
    for (auto &t : threads) t.join();
    EXPECT_EQ(static_cast<int>(w->module.notes.size()), told.load());
    EXPECT_EQ(w->module.began.load(), answered.load());
  }
}

namespace nothing {
struct A {
  using Answer = void;
};
struct B {
  using Answer = void;
};
struct C {
  using Answer = void;
};
struct D {
  using Answer = void;
};
using Api = Protocol<A, B, C, D>;
struct Module { // all ways to answer with nothing
  void on(A & /*m*/) { ++n; }
  Task<void> on(B & /*m*/) {
    co_await sleep(1ms);
    ++n;
  }
  static Result<void> on(C & /*m*/) { return std::unexpected(std::make_error_code(std::errc::permission_denied)); }
  void on(D & /*m*/, Reply<void> r) {
    ++n;
    r(Result<void>{});
  }
  int n = 0;
};
} // namespace nothing

TEST(MsgInbox, AnAnswerOfNothing) {
  Dispatcher d(1);
  std::thread t([&] { d.run(); });
  nothing::Module module;
  Inbox<nothing::Api> box(4);
  d.spawn_on(0, box.serve(module));
  const auto to = box.address();
  EXPECT_TRUE(to.ask_blocking(nothing::A{}, 10s));
  EXPECT_TRUE(to.ask_blocking(nothing::B{}, 10s));
  EXPECT_FALSE(to.ask_blocking(nothing::C{}, 10s));
  EXPECT_TRUE(to.ask_blocking(nothing::D{}, 10s));
  box.close();
  EXPECT_EQ(d.drain(10s), 0U);
  d.stop();
  t.join();
  EXPECT_EQ(module.n, 3);
}
