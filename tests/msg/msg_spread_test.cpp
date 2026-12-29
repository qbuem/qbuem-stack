/**
 * @file msg_spread_test.cpp
 * @brief The same module several times, and the clocks of others.
 */

#include "msg_link_test.hpp"

#include <qbuem/msg.hpp>

#include <array>
#include <atomic>
#include <map>
#include <set>

using namespace link_test;

namespace work {
struct Who {
  int id;
};
struct Do {
  using Answer = Who;
  int64_t us = 0;
};
struct DoAgain {
  using Answer = Who;
  static constexpr bool repeatable = true;
  int64_t us = 0;
};
struct Note {
  int n = 0;
};
using Api = Protocol<Do, DoAgain, Note>;
} // namespace work

namespace {

struct Worker {
  Task<Result<work::Who>> on(work::Do &m) { return answer(m.us); }
  Task<Result<work::Who>> on(work::DoAgain &m) { return answer(m.us); }
  void on(work::Note & /*m*/) { ++notes; }
  Task<Result<work::Who>> answer(int64_t us) {
    ++began;
    if (refuses) co_return std::unexpected(std::make_error_code(std::errc::permission_denied));
    co_await AsyncSleep(slow + std::chrono::microseconds(us));
    co_return work::Who{id};
  }
  int id = 0;
  std::atomic<bool> refuses{false};
  std::chrono::microseconds slow{0};
  std::atomic<int> began{0}, notes{0};
};

/// Three modules in this process, each on a thread of its own.
struct Three {
  struct One {
    explicit One(size_t capacity) : box(capacity) {}
    Worker module;
    Inbox<work::Api> box;
    Loop loop;
  };
  explicit Three(size_t capacity = 256, bool serve = true) {
    for (int i = 0; i < 3; ++i) {
      auto &o = *all.emplace_back(std::make_unique<One>(capacity));
      o.module.id = i;
      if (serve) start(i);
      spread.add("m" + std::to_string(i), o.box.address());
    }
  }
  void start(int i) {
    auto &o = *all[static_cast<size_t>(i)];
    o.loop.d.spawn_on(0, o.box.serve(o.module, 100));
  }
  ~Three() {
    for (auto &o : all) o->box.close();
    here.end();
    for (auto &o : all) o->loop.end();
  }
  Worker &operator[](size_t i) { return all[i]->module; }
  std::vector<std::unique_ptr<One>> all;
  Spread<work::Api> spread;
  Loop here;
};

} // namespace

TEST(SpreadTest, NobodyIsThere) {
  const Spread<work::Api> s;
  EXPECT_EQ(s.address().tell(work::Note{}).error(), std::errc::not_connected);
  EXPECT_EQ(s.address().ask_blocking(work::Do{}, 1s).error(), std::errc::not_connected);
  EXPECT_FALSE(static_cast<bool>(s.at(1)));
  Spread<work::Api> t;
  t.add("empty", Address<work::Api>());
  EXPECT_EQ(t.address().ask_blocking(work::DoAgain{}, 1s).error(), std::errc::not_connected);
  EXPECT_EQ(t.members().front().under_way, 0U);
}

TEST(SpreadTest, EventsGoAround) {
  Three w;
  for (int i = 0; i < 300; ++i) ASSERT_TRUE(w.spread.address().tell(work::Note{i}));
  EXPECT_TRUE(eventually([&] { return w[0].notes + w[1].notes + w[2].notes == 300; }));
  for (size_t i = 0; i < 3; ++i) EXPECT_EQ(w[i].notes, 100);
}

TEST(SpreadTest, TheSlowOneGetsLess) {
  Three w;
  w[1].slow = 20ms;
  w[0].slow = w[2].slow = 1ms;
  std::array<int, 3> got{};
  w.here.run([&]() -> Task<void> {
    for (int i = 0; i < 200; ++i) {
      const auto r = co_await w.spread.address().ask(work::Do{}, 10s);
      if (r) ++got[static_cast<size_t>(r->id)];
    }
  });
  EXPECT_EQ(got[0] + got[1] + got[2], 200);
  EXPECT_LT(got[1], 30);
  EXPECT_GT(got[1], 0);
  for (const auto &m : w.spread.members()) EXPECT_EQ(m.under_way, 0U);
  EXPECT_GT(w.spread.members()[1].usual, w.spread.members()[0].usual);
}

TEST(SpreadTest, WhoRefusesIsNotTheFastest) {
  // Computed, without real time: 0 works, 1 as well until it refuses everything at once.
  for (const auto &[from_the_beginning, work] : {std::pair{false, int64_t{2'000'000}}, {true, 2'000'000}, {false, 200'000'000}, {true, 200'000'000}}) {
    detail::SpreadLoad load[2];
    int64_t now = 5'000'000'000;
    int64_t bad_time = 0;
    int refused = 0;
    for (int i = 0; i < 1100; ++i) {
      const int who = load[1].score(now) < load[0].score(now) ? 1 : 0;
      const bool well = who == 0 || (!from_the_beginning && i < 100);
      const int64_t took = well ? work : 1000;
      bad_time += i >= 100 || from_the_beginning ? took : 0;
      load[who].begun();
      now += took;
      load[who].ended(now, took, well, false);
      refused += well ? 0 : 1;
    }
    EXPECT_GT(refused, 0); // it is asked now and then
    EXPECT_LE(refused, 4 + bad_time / 1'000'000'000); // some at first, and then one in a second
    // And as soon as it works again it gets its share.
    int again = 0;
    const int64_t since = now;
    while (now < since + 1000 * work + 5'000'000'000) { // it takes some seconds
      const int who = load[1].score(now) < load[0].score(now) ? 1 : 0;
      load[who].begun();
      now += work;
      load[who].ended(now, work, true, false);
      again += who;
    }
    EXPECT_GT(again, 400);
  }
}

TEST(SpreadTest, SomeErrorsMakeItLessLikely) {
  detail::SpreadLoad a, b;
  for (int i = 0; i < 20; ++i)
    for (auto *l : {&a, &b}) {
      l->begun();
      l->ended(1000, 100, l == &a || i % 4 != 3, false); // the last one of b was an error
    }
  EXPECT_GT(b.score(1000), 2 * a.score(1000));
  EXPECT_LT(b.score(1000), 100 * a.score(1000));
}

TEST(SpreadTest, WhoHasMuchToDoGetsLess) {
  detail::SpreadLoad a, b;
  for (auto *l : {&a, &b}) {
    l->begun();
    l->ended(1000, 100, true, false);
  }
  a.begun();
  EXPECT_GT(a.score(1000), b.score(1000));
  a.taken_back();
  EXPECT_DOUBLE_EQ(a.score(1000), b.score(1000));
}

namespace {
struct Forgets { // drops the right to answer, and lives on
  void on(work::DoAgain & /*m*/, Reply<work::Who> /*r*/) { ++asked; }
  void on(work::Do & /*m*/, Reply<work::Who> /*r*/) { ++asked; }
  static void on(work::Note & /*m*/) {}
  std::atomic<int> asked{0};
};
} // namespace

TEST(SpreadTest, NotTheSameOneAgain) {
  Forgets a, b;
  Inbox<work::Api> to_a(8), to_b(8);
  Loop loop;
  loop.d.spawn_on(0, to_a.serve(a));
  loop.d.spawn_on(0, to_b.serve(b));
  Spread<work::Api> s;
  s.add("a", to_a.address());
  EXPECT_EQ(s.address().ask_blocking(work::DoAgain{}, 10s).error(), std::errc::connection_reset);
  EXPECT_EQ(a.asked, 1); // there is no other one
  s.add("b", to_b.address());
  EXPECT_EQ(s.address().ask_blocking(work::Do{}, 10s).error(), std::errc::connection_reset);
  EXPECT_EQ(a.asked + b.asked, 2); // not repeatable
  EXPECT_EQ(s.address().ask_blocking(work::DoAgain{}, 10s).error(), std::errc::connection_reset);
  EXPECT_EQ(a.asked + b.asked, 6); // once, and three times more, in turn
  EXPECT_LE(std::abs(a.asked - b.asked), 1);
  to_a.close();
  to_b.close();
}

TEST(SpreadTest, TheNextIfOneHasNoRoom) {
  Three w(4, false);
  for (int i = 0; i < 12; ++i) EXPECT_TRUE(w.spread.address().tell(work::Note{}));
  EXPECT_EQ(w.spread.address().tell(work::Note{}).error(), std::errc::no_buffer_space);
  EXPECT_EQ(w.spread.address().ask_blocking(work::Do{}, 1s).error(), std::errc::no_buffer_space);
  EXPECT_EQ(w.spread.address().ask_blocking(work::DoAgain{}, 1s).error(), std::errc::no_buffer_space);
  for (const auto &m : w.spread.members()) EXPECT_EQ(m.under_way, 0U);
  Result<void> late = std::unexpected(std::make_error_code(std::errc::io_error)), sent = late;
  w.here.run([&]() -> Task<void> { late = co_await w.spread.address().send(work::Note{}, 20ms); });
  EXPECT_EQ(late.error(), std::errc::no_buffer_space);
  w.start(2);
  w.here.run([&]() -> Task<void> { sent = co_await w.spread.address().send(work::Note{}, 10s); });
  EXPECT_TRUE(sent);
  w.start(0);
  w.start(1);
}

TEST(SpreadTest, OneIsGone) {
  Three w;
  w.all[0]->box.close();
  for (int i = 0; i < 30; ++i) {
    EXPECT_TRUE(w.spread.address().tell(work::Note{}));
    const auto r = w.spread.address().ask_blocking(work::Do{}, 10s);
    ASSERT_TRUE(r);
    EXPECT_NE(r->id, 0);
  }
  w.spread.remove("m0");
  EXPECT_EQ(w.spread.members().size(), 2U);
}

TEST(SpreadTest, KeysStayWhereTheyAre) {
  const Three w;
  Spread<work::Api> s;
  std::vector<std::unique_ptr<Inbox<work::Api>>> boxes;
  const auto who = [&](uint64_t k) {
    const auto a = s.at(k);
    for (size_t i = 0; i < boxes.size(); ++i) if (boxes[i]->address() == a) return static_cast<int>(i);
    return -1;
  };
  const auto more = [&] {
    boxes.push_back(std::make_unique<Inbox<work::Api>>(4));
    s.add("n" + std::to_string(boxes.size() - 1), boxes.back()->address());
  };
  for (int i = 0; i < 4; ++i) more();
  std::map<int, int> n;
  std::vector<int> before;
  for (uint64_t k = 0; k < 4000; ++k) ++n[before.emplace_back(who(k))];
  for (int i = 0; i < 4; ++i) EXPECT_NEAR(n[i], 1000, 150);
  more();
  int moved = 0;
  for (uint64_t k = 0; k < 4000; ++k)
    if (const int now = who(k); now != before[k]) {
      ++moved;
      EXPECT_EQ(now, 4); // only to the new one
    }
  EXPECT_NEAR(moved, 800, 150);
  s.remove("n4");
  for (uint64_t k = 0; k < 4000; ++k) ASSERT_EQ(who(k), before[k]);
  EXPECT_TRUE(s.at("camera 1") == s.at("camera 1"));
  // These numbers must never change: other programs have the same table.
  EXPECT_EQ(detail::key_of("front"), detail::key_of(std::string("front")));
  static_assert(detail::mix_key(0) == 0 && detail::mix_key(1) == 0x5692161d100b05e5ULL);
}

TEST(SpreadTest, TheAddressOutlivesIt) {
  Address<work::Api> a;
  Inbox<work::Api> box(4);
  {
    Spread<work::Api> s;
    s.add("one", box.address());
    a = s.address();
  }
  EXPECT_TRUE(a.tell(work::Note{}));
}

TEST(SpreadTest, OneDiesWhileItWorks) {
  for (const std::string kind : {"shm", "unix", "tcp"}) {
    SCOPED_TRACE(kind);
    auto first = std::make_unique<ServerOf<work::Api, Worker>>(place(kind, a_name()));
    ServerOf<work::Api, Worker> second(place(kind, a_name()));
    first->module.id = 1;
    second.module.id = 2;
    first->module.slow = 300ms;
    ClientOf<work::Api> one(first->address), two(second.address);
    ASSERT_TRUE(one.ready());
    ASSERT_TRUE(two.ready());
    Spread<work::Api> s;
    s.add("one", one.to);
    auto again = std::async(std::launch::async, [&] { return s.address().ask_blocking(work::DoAgain{}, 20s); });
    auto once = std::async(std::launch::async, [&] { return s.address().ask_blocking(work::Do{}, 20s); });
    ASSERT_TRUE(eventually([&] { return first->module.began + static_cast<int>(first->box.size_approx()) == 2; }));
    s.add("two", two.to);
    one.link->close(); // the connection is gone, whatever the other end does
    const auto r = again.get();
    ASSERT_TRUE(r);
    EXPECT_EQ(r->id, 2);
    const auto lost = once.get();
    ASSERT_FALSE(lost);
    EXPECT_EQ(lost.error(), std::errc::connection_reset);
    EXPECT_EQ(s.members()[0].lost, 2U);
    EXPECT_TRUE(s.address().ask_blocking(work::Do{}, 20s)); // the other one
  }
}

TEST(SpreadTest, ManyAskWhileMembersComeAndGo) {
  Three w;
  std::atomic<bool> stop{false};
  std::atomic<int> ok{0}, bad{0};
  {
    std::vector<Thread> all;
    for (int t = 0; t < 4; ++t)
      all.emplace_back([&] {
        while (!stop) (w.spread.address().ask_blocking(work::DoAgain{}, 20s) ? ok : bad)++;
      });
    for (int i = 0; i < 300; ++i) {
      w.spread.remove("m1");
      std::this_thread::sleep_for(500us);
      w.spread.add("m1", w.all[1]->box.address());
      std::this_thread::sleep_for(500us);
    }
    stop = true;
  }
  EXPECT_GT(ok, 100);
  EXPECT_EQ(bad, 0);
}

// ─── Clocks ──────────────────────────────────────────────────────────────────

namespace {
constexpr int64_t kApart = 987'654'321'000;
struct OtherClock { // of a machine that has been on for longer
  clock_api::Time on(clock_api::Ask & /*q*/) const { return {ClockModule{}.on(q_).ns + kApart}; }
  mutable clock_api::Ask q_{};
};
int64_t ns(RemoteClock::Time t) { return std::chrono::nanoseconds(t.time_since_epoch()).count(); }
} // namespace

TEST(ClockTest, OverALink) {
  for (const std::string kind : {"shm", "tcp"}) {
    SCOPED_TRACE(kind);
    ServerOf<ClockApi, OtherClock> s(place(kind, a_name()));
    ClientOf<ClockApi> c(s.address);
    ASSERT_TRUE(c.ready());
    RemoteClock clock({.every = 5ms});
    EXPECT_FALSE(clock.here(0));
    std::stop_source stop;
    c.loop.d.spawn_on(0, clock.run(c.to, stop.get_token()));
    ASSERT_TRUE(eventually([&] { return clock.here(0).has_value(); }));
    for (int i = 0; i < 200; ++i) {
      const auto truly = std::chrono::steady_clock::now();
      const auto h = clock.here(ns(truly) + kApart);
      ASSERT_TRUE(h);
      EXPECT_LE(std::chrono::abs(h->time - truly), h->within);
      std::this_thread::sleep_for(500us);
    }
    EXPECT_EQ(clock.jumps(), 0U);
    stop.request_stop();
  }
}

TEST(ClockTest, OneThatRunsFasterOnABadLine) {
  // Everything is computed: a clock that is 100 ppm faster, and ways of 10 us to 5 ms that are never alike.
  RemoteClock clock({.drift = 150});
  const int64_t start = ns(std::chrono::steady_clock::now()) - 60'000'000'000;
  const auto at = [](int64_t n) { return RemoteClock::Time(std::chrono::duration_cast<RemoteClock::Time::duration>(std::chrono::nanoseconds(n))); };
  const auto theirs = [&](int64_t n) { return n + kApart + (n - start) / 10'000; };
  uint64_t x = 1;
  const auto some = [&](int64_t most) { return static_cast<int64_t>((x = x * 6364136223846793005ULL + 1442695040888963407ULL) >> 33U) % most; };
  int64_t last = 0;
  for (int64_t t = start; t < start + 60'000'000'000; t += 100'000'000) {
    const int64_t there = t + 10'000 + some(5'000'000);
    last = there + 10'000 + some(300'000);
    clock.learn(at(t), theirs(there), at(last));
    const auto h = clock.here(theirs(last));
    ASSERT_TRUE(h);
    ASSERT_LE(std::abs(ns(h->time) - last), h->within.count());
  }
  EXPECT_EQ(clock.jumps(), 0U);
  EXPECT_LT(clock.here(theirs(last))->within, 1ms);
}

TEST(ClockTest, FasterAndSlowerOnAPerfectLine) {
  for (const int64_t drift : {-150, 150}) { // millionths, and 200 are allowed
    const RemoteClock clock;
    const int64_t start = ns(std::chrono::steady_clock::now());
    for (int64_t i = 0; i < 100; ++i) {
      const int64_t t = i * 100'000'000;
      const auto at = RemoteClock::Time(std::chrono::duration_cast<RemoteClock::Time::duration>(std::chrono::nanoseconds(start + t)));
      clock.learn(at, start + t + kApart + t / 1'000'000 * drift, at + 2us);
      const auto h = clock.here(start + t + kApart + t / 1'000'000 * drift);
      ASSERT_LE(std::chrono::abs(h->time - at), h->within);
    }
    EXPECT_EQ(clock.jumps(), 0U);
  }
}

TEST(ClockTest, TheOtherSystemWasStartedAgain) {
  RemoteClock clock;
  const auto now = std::chrono::steady_clock::now();
  clock.learn(now - 1ms, ns(now) + kApart, now);
  clock.learn(now, 5'000, now + 1ms); // its time begins anew
  EXPECT_EQ(clock.jumps(), 1U);
  const auto h = clock.here(5'000);
  ASSERT_TRUE(h);
  EXPECT_LE(std::chrono::abs(h->time - now), 1ms);
  clock.learn(now, 0, now - 1ms); // cannot be: ignored
  EXPECT_EQ(clock.jumps(), 1U);
}

TEST(ClockTest, MayGoBeforeItsTask) {
  Inbox<ClockApi> box; // nobody answers
  Loop loop;
  std::stop_source stop;
  loop.d.spawn_on(0, RemoteClock().run(box.address(), stop.get_token()));
  std::this_thread::sleep_for(5ms);
  stop.request_stop();
}
