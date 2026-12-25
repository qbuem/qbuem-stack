// Signals with rates of their own: which values belong together, which signal is silent, and a recording once more.

#include "test.hpp"

#include <qbuem/core/awaiters.hpp>
#include <qbuem/core/dispatcher.hpp>
#include <qbuem/core/time_source.hpp>
#include <qbuem/io/file_stream.hpp>
#include <qbuem/pipeline/batch_action.hpp>
#include <qbuem/pipeline/event_actions.hpp>
#include <qbuem/pipeline/signals.hpp>
#include <qbuem/pipeline/static_pipeline.hpp>
#include <qbuem/pipeline/windowed_action.hpp>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <memory>
#include <optional>
#include <random>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

using namespace qbuem;
using namespace std::chrono_literals;

struct Place {
  double x = 0;
  double y = 0;
};
static Place interpolate(const Place &a, const Place &b, double part) { return {std::lerp(a.x, b.x, part), std::lerp(a.y, b.y, part)}; }

namespace {

using At = std::chrono::steady_clock::time_point;
At ms(int64_t n) { return At(std::chrono::milliseconds(n)); }
template <typename T>
Timed<T> timed(int64_t at, T value) {
  return {ms(at), std::move(value)};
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

// ── Align ────────────────────────────────────────────────────────────────────

TEST(Align, PicksWhatIsNearest) {
  Align<int, int> a({.most_apart = 10ms, .most_wait = 100ms});
  a.other<0>(timed(0, 1));
  a.other<0>(timed(10, 2));
  a.lead(timed(4, 100));
  auto m = a.take();
  ASSERT_TRUE(m);
  EXPECT_EQ(m->at, ms(4));
  EXPECT_EQ(m->lead, 100);
  ASSERT_TRUE(m->is_complete());
  EXPECT_EQ(m->other<0>()->value, 1);
  EXPECT_EQ(m->at - m->other<0>()->at, 4ms);
  a.lead(timed(6, 101));
  EXPECT_EQ(a.take()->other<0>()->value, 2);
  a.lead(timed(10, 102));
  EXPECT_EQ(a.take()->other<0>()->value, 2) << "the same time";
  EXPECT_FALSE(a.take());
  EXPECT_EQ(a.incomplete(), 0U);
}

TEST(Align, WaitsForTheOneThatIsBehind) {
  Align<int, int, double> a({.most_apart = 20ms, .most_wait = 100ms});
  a.other<0>(timed(0, 1));
  a.other<1>(timed(0, 0.5));
  a.lead(timed(10, 7));
  EXPECT_FALSE(a.take()) << "a nearer one may come";
  a.other<0>(timed(12, 2));
  EXPECT_FALSE(a.take());
  EXPECT_EQ(a.waiting(), 1U);
  a.other<1>(timed(11, 1.5));
  const auto m = a.take();
  ASSERT_TRUE(m);
  EXPECT_EQ(m->other<0>()->value, 2);
  EXPECT_EQ(m->other<1>()->value, 1.5);
  EXPECT_EQ(a.waiting(), 0U);
}

TEST(Align, TakesTheLastOneBefore) {
  Align<int, int> a({.pick = Pick::Before, .most_apart = 50ms});
  a.other<0>(timed(100, 1));
  a.other<0>(timed(121, 2));
  a.lead(timed(120, 0));
  EXPECT_EQ(a.take()->other<0>()->value, 1) << "2 was not known yet";
  a.lead(timed(121, 0));
  EXPECT_EQ(a.take()->other<0>()->value, 2);
  Align<int, int> early({.pick = Pick::Before});
  early.other<0>(timed(5, 1));
  early.lead(timed(4, 0));
  EXPECT_FALSE(early.take()->is_complete()) << "nothing was known";
}

TEST(Align, ComputesWhatIsBetween) {
  Align<int, double, Place, int> a({.pick = Pick::Between, .most_apart = 100ms});
  a.other<0>(timed(0, 10.0));
  a.other<0>(timed(40, 20.0));
  a.other<1>(timed(0, Place{0, 4}));
  a.other<1>(timed(20, Place{8, 0}));
  a.other<2>(timed(0, 1)); // cannot be computed
  a.other<2>(timed(20, 2));
  a.lead(timed(10, 0));
  auto m = a.take();
  ASSERT_TRUE(m && m->is_complete());
  EXPECT_DOUBLE_EQ(m->other<0>()->value, 12.5);
  EXPECT_EQ(m->other<0>()->at, ms(10));
  EXPECT_DOUBLE_EQ(m->other<1>()->value.x, 4);
  EXPECT_DOUBLE_EQ(m->other<1>()->value.y, 2);
  EXPECT_EQ(m->other<2>()->value, 1);
  a.lead(timed(20, 0));
  m = a.take();
  EXPECT_DOUBLE_EQ(m->other<0>()->value, 15);
  EXPECT_DOUBLE_EQ(m->other<1>()->value.x, 8) << "exactly that one, with nothing after it";
}

TEST(Align, WhatIsTooFarAwayIsMissing) {
  Align<int, int> a({.most_apart = 10ms, .most_wait = 50ms});
  a.other<0>(timed(0, 1));
  a.other<0>(timed(100, 2));
  a.lead(timed(50, 0));
  const auto m = a.take();
  ASSERT_TRUE(m);
  EXPECT_FALSE(m->is_complete());
  EXPECT_FALSE(m->other<0>());
  EXPECT_EQ(a.incomplete(), 1U);
  a.lead(timed(95, 0));
  EXPECT_EQ(a.take()->other<0>()->value, 2) << "only one after it is near";
}

TEST(Align, DoesNotWaitForASilentOne) {
  Align<int, int, int> a({.most_apart = 20ms, .most_wait = 100ms});
  int given = 0;
  int64_t longest = 0;
  for (int64_t t = 0; t <= 1000; t += 10) {
    if (t <= 300 || t >= 800) a.other<0>(timed(t, static_cast<int>(t)));
    a.other<1>(timed(t, static_cast<int>(t)));
    a.lead(timed(t, static_cast<int>(t)));
    while (auto m = a.take()) {
      ++given;
      longest = std::max<int64_t>(longest, (ms(t) - m->at) / 1ms);
      EXPECT_TRUE(m->other<1>());
      EXPECT_EQ(m->other<0>().has_value(), m->at <= ms(320) || m->at >= ms(800)) << m->lead;
      if (t > 420 && t < 800) EXPECT_EQ(m->at, ms(t)) << "it is known to be silent";
    }
  }
  EXPECT_EQ(given, 101);
  EXPECT_EQ(longest, 100);
}

TEST(Align, NeverHeardOf) {
  Align<int, int> a({.most_wait = 30ms});
  a.lead(timed(0, 1));
  EXPECT_FALSE(a.take());
  a.lead(timed(20, 2));
  EXPECT_FALSE(a.take());
  a.lead(timed(30, 3));
  EXPECT_EQ(a.take()->lead, 1);
  EXPECT_FALSE(a.take());
  a.lead(timed(31, 4));
  int n = 0;
  while (a.take()) ++n;
  EXPECT_EQ(n, 3);
  EXPECT_EQ(a.incomplete(), 4U);
}

TEST(Align, OutOfOrder) {
  Align<int, int> a({.most_apart = 5ms, .most_wait = 100ms});
  for (const int t : {30, 10, 20, 0, 40}) a.other<0>(timed(t, t));
  for (const int t : {31, 11, 21}) a.lead(timed(t, t));
  std::vector<int> leads;
  while (auto m = a.take()) {
    leads.push_back(m->lead);
    ASSERT_TRUE(m->other<0>());
    EXPECT_EQ(m->other<0>()->value, m->lead - 1);
  }
  EXPECT_EQ(leads, (std::vector<int>{11, 21, 31}));
  a.lead(timed(15, 15));
  EXPECT_FALSE(a.take());
  EXPECT_EQ(a.late(), 1U);
}

TEST(Align, WaitsForOlderOnesIfAsked) {
  Align<int, int> a({.pick = Pick::Between, .most_apart = 50ms, .out_of_order = 20ms});
  a.other<0>(timed(0, 0));
  a.lead(timed(10, 0));
  a.lead(timed(100, 0));
  a.other<0>(timed(40, 40));
  EXPECT_FALSE(a.take()) << "one between 10 and 40 may still come";
  a.other<0>(timed(59, 59));
  EXPECT_FALSE(a.take());
  a.other<0>(timed(12, 12));
  EXPECT_EQ(a.take()->other<0>()->value, 12);
  a.other<0>(timed(130, 130));
  EXPECT_FALSE(a.take()) << "nor is it known that no other lead comes before 100";
  a.lead(timed(120, 0));
  EXPECT_FALSE(a.take()) << "30 ms away is the nearest, a nearer one may come";
  a.other<0>(timed(150, 150));
  EXPECT_EQ(a.take()->other<0>()->value, 130);
}

TEST(Align, EndsAreNotWaitedFor) {
  Align<int, int> a({.most_apart = 5ms});
  a.other<0>(timed(0, 1));
  a.lead(timed(3, 1));
  EXPECT_FALSE(a.take());
  a.other_ended<0>();
  EXPECT_EQ(a.take()->other<0>()->value, 1);

  Align<int, int> b;
  b.lead(timed(3, 1));
  b.lead_ended();
  EXPECT_TRUE(b.take());

  Align<int, int> c({.most_wait = AlignOptions::kNoLimit});
  c.lead(timed(0, 1));
  c.lead(timed(1'000'000, 1));
  c.lead_ended();
  EXPECT_FALSE(c.take()) << "a recording: the other one is only read later";
  c.other<0>(timed(1, 5));
  EXPECT_EQ(c.take()->other<0>()->value, 5);
  EXPECT_FALSE(c.take());
  c.other_ended<0>();
  EXPECT_FALSE(c.take()->is_complete());
}

TEST(Align, TimesThatNobodyHas) {
  Align<int, int> a({.most_apart = AlignOptions::kNoLimit, .most_wait = 1s});
  a.other<0>({At::min(), 1});
  a.lead({At::max(), 2});
  EXPECT_TRUE(a.take()) << "no overflow";
  a.lead({At::min(), 2});
  EXPECT_EQ(a.late(), 1U);
}

/// The same as the slow way: look at all values.
TEST(Align, LikeLookingAtEverything) {
  std::mt19937 random(7);
  for (int round = 0; round < 200; ++round) {
    const Pick pick = round % 2 == 0 ? Pick::Nearest : Pick::Before;
    struct Event {
      int64_t arrives;
      int64_t at;
      bool lead;
    };
    std::vector<Event> events;
    const auto up_to = [&](int n) { return static_cast<int64_t>(random() % static_cast<unsigned>(n)); };
    std::vector<int64_t> others;
    for (int i = 0; i < 100; ++i) {
      const int64_t l = i * 10 + up_to(5);
      const int64_t o = i * 10 + up_to(9);
      events.push_back({l * 100 + up_to(1500), l, true});
      events.push_back({o * 100 + up_to(1500), o, false}); // up to 15 ms late, so out of order as well
      others.push_back(o);
    }
    std::ranges::stable_sort(events, {}, &Event::arrives);
    Align<int64_t, int64_t> a({.pick = pick, .most_apart = 7ms, .most_wait = 60ms, .out_of_order = 15ms});
    int64_t last = -1;
    int n = 0;
    const auto look = [&] {
      while (auto m = a.take()) {
        ++n;
        EXPECT_LE(last, m->lead);
        last = m->lead;
        std::optional<int64_t> best;
        for (const int64_t o : others) {
          const int64_t d = std::abs(o - m->lead);
          if (d > 7 || (pick == Pick::Before && o > m->lead)) continue;
          if (!best || d < std::abs(*best - m->lead)) best = d == 0 ? m->lead : o;
        }
        ASSERT_EQ(m->other<0>().has_value(), best.has_value());
        if (best) EXPECT_EQ(std::abs(m->other<0>()->value - m->lead), std::abs(*best - m->lead));
      }
    };
    for (const Event &e : events) {
      if (e.lead) a.lead(timed(e.at, e.at));
      else a.other<0>(timed(e.at, e.at));
      look();
    }
    a.lead_ended();
    look();
    EXPECT_EQ(n, 100);
    EXPECT_EQ(a.late(), 0U);
  }
}

namespace {
template <typename T>
Stream<Timed<T>> stream_of(std::vector<Timed<T>> all) {
  auto [s, c] = make_stream<Timed<T>>();
  detail::start_here([](std::vector<Timed<T>> v, std::shared_ptr<AsyncChannel<Timed<T>>> to) -> Task<void> {
    for (auto &t : v)
      if (!co_await to->send(std::move(t))) co_return;
    to->close();
  }(std::move(all), c));
  return std::move(s);
}
} // namespace

TEST(Align, Streams) {
  in_reactor([](Dispatcher &) -> Task<void> {
    std::vector<Timed<int>> pictures;
    std::vector<Timed<double>> speed;
    std::vector<Timed<std::string>> mode;
    for (int i = 0; i < 1000; ++i) pictures.push_back(timed(i * 33 + 1, i));
    for (int i = 0; i < 3301; ++i) speed.push_back(timed(i * 10, i * 10.0));
    for (int i = 0; i < 34; ++i) mode.push_back(timed(i * 1000, std::to_string(i)));
    auto moments = stream_align({.pick = Pick::Between, .most_apart = 1s, .most_wait = AlignOptions::kNoLimit}, stream_of(pictures), stream_of(speed), stream_of(mode));
    int n = 0;
    while (auto m = co_await moments.next()) {
      EXPECT_EQ(m->lead, n++);
      if (!m->is_complete()) {
        ADD_FAILURE() << n;
        co_return;
      }
      EXPECT_NEAR(m->other<0>()->value, static_cast<double>(m->at.time_since_epoch() / 1ms), 1e-6);
    }
    EXPECT_EQ(n, 1000);
  });
}

TEST(Align, NobodyReadsTheStream) {
  in_reactor([](Dispatcher &) -> Task<void> {
    std::vector<Timed<int>> many;
    for (int i = 0; i < 5000; ++i) many.push_back(timed(i, i));
    {
      auto moments = stream_align({}, stream_of(many), stream_of(many));
      EXPECT_TRUE((co_await moments.next()).has_value());
    }
    co_await sleep(5); // everything behind it ends, see the leak check of the sanitizer
    auto moments = stream_align({}, stream_of(many), stream_of(std::vector<Timed<int>>{}));
    int n = 0;
    while (auto m = co_await moments.next()) n += m->is_complete() ? 0 : 1;
    EXPECT_EQ(n, 5000) << "without the other signal";
  });
}

// ── SignalWatch ──────────────────────────────────────────────────────────────

namespace {
struct Seen {
  std::vector<std::string> all;
  auto told() {
    return [this](const SignalWatch::Change &c) { all.push_back(std::to_string(c.signal) + (c.lost ? " lost " : " back ") + std::to_string(c.last.time_since_epoch() / 1ms)); };
  }
};
} // namespace

TEST(SignalWatch, TellsEachChangeOnce) {
  Seen seen;
  SignalWatch w({20ms, 100ms}, seen.told(), {.begin = ms(0)});
  w.look(ms(20));
  EXPECT_TRUE(seen.all.empty()) << "just in time";
  w.look(ms(21));
  w.look(ms(30));
  EXPECT_TRUE(w.is_lost(0));
  EXPECT_FALSE(w.is_lost(1));
  EXPECT_EQ(w.lost(), 1U);
  w.seen(0, ms(35));
  w.seen(0, ms(36));
  w.seen(1, ms(36));
  w.look(ms(56));
  w.look(ms(57));
  w.seen(0, ms(30)); // it was sent before and comes later
  EXPECT_TRUE(w.is_lost(0));
  w.look(ms(200));
  EXPECT_EQ(seen.all, (std::vector<std::string>{"0 lost 0", "0 back 35", "0 lost 36", "1 lost 36"}));
  EXPECT_EQ(w.lost(), 2U);
}

TEST(SignalWatch, RunsByItself) {
  const auto time = std::make_shared<ManualClock>();
  std::atomic<int> lost{0};
  std::atomic<int> back{0};
  SignalWatch w({20ms, 500ms}, [&](const SignalWatch::Change &c) { ++(c.lost ? lost : back); }, {.time = time});
  in_reactor([&](Dispatcher &d) -> Task<void> {
    std::stop_source stop;
    d.spawn(w.run(stop.get_token()));
    const auto until = [](auto condition) -> Task<bool> {
      for (int i = 0; i < 5000 && !condition(); ++i) co_await sleep(1);
      co_return condition();
    };
    EXPECT_TRUE(co_await until([&] { return time->sleepers() == 1; }));
    time->advance(15ms);
    w.seen(0);
    time->advance(15ms);
    co_await sleep(5);
    EXPECT_EQ(lost.load(), 0);
    time->advance(6ms);
    EXPECT_TRUE(co_await until([&] { return lost == 1; }));
    w.seen(0);
    EXPECT_EQ(back.load(), 1);
    time->advance(1s);
    EXPECT_TRUE(co_await until([&] { return lost == 3; }));
    EXPECT_EQ(w.lost(), 2U);
    stop.request_stop();
    EXPECT_TRUE(co_await until([&] { return time->sleepers() == 0; }));
  });
}

TEST(SignalWatch, NothingToWatchAndLimitsWithoutEnd) {
  in_reactor([](Dispatcher &) -> Task<void> {
    SignalWatch none({}, [](const SignalWatch::Change &) { ADD_FAILURE(); });
    SignalWatch never({std::chrono::nanoseconds::max()}, [](const SignalWatch::Change &) { ADD_FAILURE(); });
    std::stop_source stop;
    EXPECT_FALSE((co_await with_timeout(none.run(stop.get_token()), 5ms)).has_value());
    EXPECT_FALSE((co_await with_timeout(never.run(stop.get_token()), 5ms)).has_value());
    stop.request_stop();
    co_await none.run(stop.get_token());
  });
}

/// lost and back in turn, whatever the threads do.
TEST(SignalWatch, ManyThreads) {
  std::vector<int> state(4, 0); // guarded by the watch
  std::atomic<bool> wrong{false};
  std::atomic<int> changes{0};
  SignalWatch w(std::vector<std::chrono::nanoseconds>(4, 20us), [&](const SignalWatch::Change &c) {
    if ((state[c.signal] == 1) == c.lost) wrong = true;
    state[c.signal] = c.lost ? 1 : 0;
    ++changes;
  });
  std::atomic<bool> stop{false};
  std::vector<std::jthread> threads;
  for (std::size_t i = 0; i < 4; ++i)
    threads.emplace_back([&, i] {
      for (int k = 0; k < 20'000; ++k) {
        w.seen(i);
        if (k % 64 == 0) std::this_thread::sleep_for(30us);
      }
    });
  std::jthread looks([&] {
    while (!stop) w.look(std::chrono::steady_clock::now());
  });
  threads.clear();
  stop = true;
  looks.join();
  EXPECT_FALSE(wrong.load());
  EXPECT_GT(changes.load(), 0);
  std::this_thread::sleep_for(1ms);
  w.look(std::chrono::steady_clock::now());
  EXPECT_EQ(w.lost(), 4U);
}

// ── Replay ───────────────────────────────────────────────────────────────────

namespace {
struct Recorded {
  std::chrono::steady_clock::time_point at;
  int n;
};
/// Gives what is in a vector: at once, or after it had to wait.
struct FromList {
  std::vector<Recorded> all;
  bool waits = false;
  std::size_t i = 0;
  std::shared_ptr<bool> closed = std::make_shared<bool>(false);
  Result<void> init() {
    i = 0;
    return {};
  }
  Step<std::optional<Recorded>> next() {
    auto item = i < all.size() ? std::optional(all[i++]) : std::nullopt;
    if (!waits) return item;
    return [](std::optional<Recorded> r) -> Task<std::optional<Recorded>> {
      co_await sleep(1);
      co_return r;
    }(item);
  }
  void close() { *closed = true; }
};
auto time_of() {
  return [](const Recorded &r) { return r.at; };
}
Task<void> until_somebody_sleeps(const ManualClock &time) {
  while (time.sleepers() == 0) co_await sleep(1);
}
} // namespace

TEST(Replay, KeepsThePace) {
  for (const bool waits : {false, true}) {
    in_reactor([&](Dispatcher &d) -> Task<void> {
      const auto time = std::make_shared<ManualClock>();
      const auto begin = time->now();
      // One goes back in time, and there is a long pause.
      Replay replay(FromList{.all = {{ms(1000), 0}, {ms(1100), 1}, {ms(1100), 2}, {ms(1050), 3}, {ms(1200), 4}, {ms(90'000), 5}}, .waits = waits}, time_of(),
                    {.speed = 2, .most_pause = 1s, .time = time});
      EXPECT_TRUE(replay.init());
      std::vector<std::pair<int, int64_t>> got;
      std::atomic<bool> done{false};
      d.spawn([](auto &from, auto &to, ManualClock &t, TimeSource::TimePoint t0, std::atomic<bool> &end) -> Task<void> {
        while (auto r = co_await from.next()) to.emplace_back(r->n, (t.now() - t0) / 1ms);
        end = true;
      }(replay, got, *time, begin, done));
      while (!done) {
        while (!done && time->sleepers() == 0) co_await sleep(1); // nobody will any more after the last one
        time->advance(10ms);
        co_await sleep(3);
      }
      EXPECT_EQ(got.size(), 6U);
      const std::vector<int64_t> due{0, 50, 50, 50, 100, 600};
      for (std::size_t i = 0; i < got.size(); ++i) {
        EXPECT_EQ(got[i].first, static_cast<int>(i));
        EXPECT_GE(got[i].second, due[i]);
        EXPECT_LE(got[i].second, due[i] + 30) << "delays do not add up";
      }
    });
  }
}

TEST(Replay, WithoutWaiting) {
  in_reactor([](Dispatcher &) -> Task<void> {
    for (const bool waits : {false, true}) {
      Replay replay(FromList{.all = {{ms(0), 0}, {ms(1'000'000), 1}}, .waits = waits}, [](const Recorded &r) { return r.at.time_since_epoch(); }, {.speed = 0});
      for (int round = 0; round < 2; ++round) {
        EXPECT_TRUE(replay.init());
        int n = 0;
        while (co_await replay.next()) ++n;
        EXPECT_EQ(n, 2);
      }
    }
  });
}

TEST(Replay, CanBeStoppedWhileItWaits) {
  in_reactor([](Dispatcher &d) -> Task<void> {
    FromList list{.all = {{ms(0), 0}, {ms(3'600'000), 1}, {ms(7'200'000), 2}}};
    const auto closed = list.closed;
    const auto time = std::make_shared<ManualClock>();
    auto p = PipelineBuilder<Recorded>{}.with_source(Replay(std::move(list), time_of(), {.time = time})).build();
    EXPECT_TRUE(p.start(d));
    co_await until_somebody_sleeps(*time);
    co_await p.drain();
    EXPECT_TRUE(*closed);
    EXPECT_EQ(time->sleepers(), 0);
  });
}

/// Recorded by one pipeline, and played by another one.
TEST(Replay, FromAFile) {
  const std::string file = testing::TempDir() + "qbuem-replay-" + std::to_string(::getpid());
  in_reactor([&](Dispatcher &d) -> Task<void> {
    auto save = PipelineBuilder<Recorded>{}.with_sink(FileSink<Recorded>(file)).build();
    EXPECT_TRUE(save.start(d));
    for (int i = 0; i < 100; ++i) EXPECT_TRUE(co_await save.push(Recorded{ms(i), i}));
    co_await save.drain();
    std::vector<int> got;
    const auto begin = std::chrono::steady_clock::now();
    auto again = PipelineBuilder<Recorded>{}
                     .with_source(Replay(FileSource<Recorded>(file), time_of(), {.speed = 10}))
                     .add<int>([&](Recorded r) -> Result<int> {
                       got.push_back(r.n);
                       return r.n;
                     })
                     .build();
    EXPECT_TRUE(again.start(d));
    const auto out = again.output();
    int n = 0;
    while (co_await out->recv()) ++n;
    EXPECT_EQ(n, 100);
    EXPECT_GE(std::chrono::steady_clock::now() - begin, 9ms) << "99 ms, ten times as fast";
    EXPECT_TRUE(std::ranges::is_sorted(got));
  });
  std::remove(file.c_str());
}

// ── Stages by a clock of the test ────────────────────────────────────────────

TEST(ManualTime, Debounce) {
  in_reactor([](Dispatcher &d) -> Task<void> {
    const auto time = std::make_shared<ManualClock>();
    DebounceAction<int> stage({.gap = 1h, .time = time});
    const auto out = std::make_shared<AsyncChannel<ContextualItem<int>>>(8);
    stage.start(d, out);
    EXPECT_TRUE(co_await stage.push(1));
    co_await until_somebody_sleeps(*time);
    EXPECT_TRUE(co_await stage.push(2));
    co_await sleep(10);
    EXPECT_FALSE(out->try_recv()) << "no hour has passed";
    time->advance(1h);
    const auto got = co_await out->recv();
    EXPECT_EQ(got->value, 2);
    EXPECT_TRUE(co_await stage.push(3));
    co_await stage.drain();
    EXPECT_EQ(out->try_recv()->value, 3) << "the end does not wait for an hour";
  });
}

TEST(ManualTime, Throttle) {
  in_reactor([](Dispatcher &d) -> Task<void> {
    const auto time = std::make_shared<ManualClock>();
    ThrottleAction<int> stage({.rate_per_sec = 1, .burst = 1, .time = time});
    const auto out = std::make_shared<AsyncChannel<ContextualItem<int>>>(8);
    stage.start(d, out);
    for (int i = 0; i < 3; ++i) EXPECT_TRUE(co_await stage.push(i));
    for (int i = 0; i < 3; ++i) {
      EXPECT_EQ((co_await out->recv())->value, i);
      if (i == 2) break;
      co_await until_somebody_sleeps(*time);
      EXPECT_FALSE(out->try_recv());
      time->advance(1s);
    }
    co_await stage.drain();
  });
}

TEST(ManualTime, Batch) {
  in_reactor([](Dispatcher &d) -> Task<void> {
    const auto time = std::make_shared<ManualClock>();
    BatchAction<int, std::size_t> stage([](std::vector<int> v, ActionEnv) -> Task<Result<std::vector<std::size_t>>> { co_return std::vector{v.size()}; },
                                        {.max_batch_size = 10, .max_wait_ms = 3'600'000, .time = time});
    stage.start(d);
    for (int i = 0; i < 3; ++i) EXPECT_TRUE(co_await stage.push(i));
    co_await until_somebody_sleeps(*time);
    co_await sleep(5);
    EXPECT_FALSE(stage.output()->try_recv());
    time->advance(1h);
    EXPECT_EQ((co_await stage.output()->recv())->value, 3U);
    co_await stage.drain();
  });
}

TEST(ManualTime, Window) {
  in_reactor([](Dispatcher &d) -> Task<void> {
    const auto time = std::make_shared<ManualClock>(); // begins at one hour
    using Action = WindowedAction<int, int, int, std::pair<int64_t, int>>;
    Action stage({.size = 60s,
                  .key_fn = [](const int &) { return 0; },
                  .acc_fn = [](int &sum, const int &i) { sum += i; },
                  .emit_fn = [](int, int sum, std::chrono::system_clock::time_point start) { return std::pair(static_cast<int64_t>(start.time_since_epoch() / 1min), sum); },
                  .time = time});
    const auto out = std::make_shared<AsyncChannel<ContextualItem<std::pair<int64_t, int>>>>(8);
    stage.start(d, out);
    for (int minute = 0; minute < 3; ++minute) {
      for (int i = 0; i < 4; ++i) EXPECT_TRUE(co_await stage.push(1 + minute));
      co_await until_somebody_sleeps(*time);
      co_await sleep(5);
      time->advance(1min);
      const auto got = co_await out->recv();
      EXPECT_EQ(got->value, (std::pair<int64_t, int>(60 + minute, 4 * (1 + minute))));
    }
    co_await stage.drain();
  });
}

TEST(ManualTime, SystemTime) {
  in_reactor([](Dispatcher &) -> Task<void> {
    const auto time = system_time();
    const auto begin = time->now();
    co_await time->sleep_until(begin - 1s);
    co_await time->sleep_until(begin + 3ms);
    EXPECT_GE(std::chrono::steady_clock::now(), begin + 3ms);
  });
}
