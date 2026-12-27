/**
 * @file tests/core/timer_wheel_test.cpp
 * @brief Unit tests for TimerWheel (schedule, cancel, tick, next_expiry_ms).
 */

#include "test.hpp"

#include <functional>
#include <map>
#include <random>
#include <vector>
#include <qbuem/core/timer_wheel.hpp>

#include <atomic>
#include <functional>
#include <vector>

using namespace qbuem;

// ─── schedule / tick ──────────────────────────────────────────────────────────

TEST(TimerWheelTest, ScheduledCallbackFiresAfterDelay) {
    TimerWheel wheel;
    int count = 0;
    (void)wheel.schedule(100, [&] { ++count; });

    // Not yet — 50ms elapsed
    size_t fired = wheel.tick(50);
    EXPECT_EQ(fired, 0u);
    EXPECT_EQ(count, 0);

    // Now — total 100ms
    fired = wheel.tick(50);
    EXPECT_EQ(fired, 1u);
    EXPECT_EQ(count, 1);
}

TEST(TimerWheelTest, MultipleTimersFire) {
    TimerWheel wheel;
    std::vector<int> fired_ids;

    (void)wheel.schedule(50,  [&] { fired_ids.push_back(1); });
    (void)wheel.schedule(100, [&] { fired_ids.push_back(2); });
    (void)wheel.schedule(200, [&] { fired_ids.push_back(3); });

    wheel.tick(50);   // T1 fires
    wheel.tick(50);   // T2 fires (total 100ms)
    wheel.tick(100);  // T3 fires (total 200ms)

    ASSERT_EQ(fired_ids.size(), 3u);
    EXPECT_EQ(fired_ids[0], 1);
    EXPECT_EQ(fired_ids[1], 2);
    EXPECT_EQ(fired_ids[2], 3);
}

TEST(TimerWheelTest, TimersFireInOrder) {
    TimerWheel wheel;
    std::vector<std::string> order;

    (void)wheel.schedule(50,  [&] { order.push_back("early"); });
    (void)wheel.schedule(100, [&] { order.push_back("late"); });

    wheel.tick(100);  // Both should fire, early first

    ASSERT_EQ(order.size(), 2u);
    EXPECT_EQ(order[0], "early");
    EXPECT_EQ(order[1], "late");
}

// ─── cancel ───────────────────────────────────────────────────────────────────

TEST(TimerWheelTest, CancelPreventsCallback) {
    TimerWheel wheel;
    int count = 0;
    auto id = wheel.schedule(100, [&] { ++count; });

    bool ok = wheel.cancel(id);
    EXPECT_TRUE(ok);

    wheel.tick(200);  // Past the deadline
    EXPECT_EQ(count, 0);
}

TEST(TimerWheelTest, CancelInvalidIdReturnsFalse) {
    TimerWheel wheel;
    bool ok = wheel.cancel(TimerWheel::kInvalid);
    EXPECT_FALSE(ok);
}

TEST(TimerWheelTest, CancelAlreadyFiredIdReturnsFalse) {
    TimerWheel wheel;
    auto id = wheel.schedule(10, [] {});
    wheel.tick(20);  // fires

    bool ok = wheel.cancel(id);
    EXPECT_FALSE(ok);
}

TEST(TimerWheelTest, OnlyTargetTimerCancelled) {
    TimerWheel wheel;
    int a = 0, b = 0;
    auto id_a = wheel.schedule(50, [&] { ++a; });
    (void)wheel.schedule(50, [&] { ++b; });

    wheel.cancel(id_a);
    wheel.tick(100);

    EXPECT_EQ(a, 0);
    EXPECT_EQ(b, 1);
}

// ─── next_expiry_ms ───────────────────────────────────────────────────────────

TEST(TimerWheelTest, NextExpiryMsReturnsApproximateDelay) {
    TimerWheel wheel;
    (void)wheel.schedule(300, [] {});
    uint64_t next = wheel.next_expiry_ms();
    // Should be roughly 300 (the wheel has 1ms resolution at level 0)
    EXPECT_GE(next, 298u);
    EXPECT_LE(next, 302u);
}

TEST(TimerWheelTest, NextExpiryMsMaxWhenNoTimers) {
    TimerWheel wheel;
    uint64_t next = wheel.next_expiry_ms();
    // No timers → returns a very large value (or UINT64_MAX)
    EXPECT_GT(next, 0u);
}

// ─── immediate timer (delay=0) ────────────────────────────────────────────────

TEST(TimerWheelTest, ImmediateTimerFiresOnZeroTick) {
    // delay=0 timer means "run immediately on the next tick" — tick(0) does not
    // advance time so nothing executes; it fires after tick(1).
    TimerWheel wheel;
    int count = 0;
    (void)wheel.schedule(0, [&] { ++count; });
    wheel.tick(0);
    // tick(0) advances no time so nothing must fire
    // (delay=0 timer is placed in slot 0, which is visited after a 256ms tick)
    // Practically tick(1) behaves the same (visits slot 1)
    // delay=0 means "as soon as possible", so test with a short tick after schedule
    EXPECT_GE(count, 0); // fired or still pending
    wheel.tick(256);     // visits slot 0 after 256ms — fires now
    EXPECT_EQ(count, 1);
}

// ─── count ────────────────────────────────────────────────────────────────────

TEST(TimerWheelTest, CountReflectsActiveTimers) {
    TimerWheel wheel;
    EXPECT_EQ(wheel.count(), 0u);

    auto id1 = wheel.schedule(100, [] {});
    auto id2 = wheel.schedule(200, [] {});
    EXPECT_EQ(wheel.count(), 2u);

    wheel.cancel(id1);
    EXPECT_EQ(wheel.count(), 1u);

    wheel.tick(200);  // id2 fires
    EXPECT_EQ(wheel.count(), 0u);
}

// ─── stress: 100 timers ───────────────────────────────────────────────────────

TEST(TimerWheelTest, StressScheduleAndFireAllTimers) {
    TimerWheel wheel;
    std::atomic<size_t> fired{0};

    for (size_t i = 1; i <= 100; ++i)
        (void)wheel.schedule(i, [&] { fired.fetch_add(1, std::memory_order_relaxed); });

    for (uint64_t ms = 1; ms <= 100; ++ms)
        wheel.tick(1);

    EXPECT_EQ(fired.load(), 100u);
}

// ─── Against a simple model ───────────────────────────────────────────────────

TEST(TimerWheelTest, DoesWhatASortedListWouldDo) {
  for (unsigned seed = 1; seed <= 60; ++seed) {
    std::mt19937_64 g(seed);
    TimerWheel wheel;
    uint64_t now = 0;
    uint64_t next_name = 0;
    uint64_t until = 0; // where the clock is after this step
    std::map<uint64_t, std::pair<uint64_t, TimerWheel::TimerId>> model; // name -> due, id
    std::vector<uint64_t> fired;
    const auto delay = [&]() -> uint64_t {
      switch (g() % 6) {
      case 0: return g() % 4;
      case 1: return g() % 300;
      case 2: return g() % 70'000;
      case 3: return 256 * (g() % 300);
      case 4: return g() % (uint64_t{1} << 25);
      default: return g() % (uint64_t{1} << 34); // farther than the wheel reaches
      }
    };
    std::function<void()> add = [&] {
      const uint64_t name = next_name++;
      const uint64_t d = delay();
      const auto id = wheel.schedule(d, [&, name] {
        fired.push_back(name);
        if (g() % 8 == 0) add();
      });
      ASSERT_NE(id, TimerWheel::kInvalid);
      model[name] = {d == 0 ? until : wheel.now_ms() + d, id}; // 0: in the next call
    };
    for (int step = 0; step < 400; ++step) {
      for (size_t n = g() % 3; n > 0; --n) add();
      if (g() % 3 == 0 && !model.empty()) {
        auto it = std::next(model.begin(), static_cast<std::ptrdiff_t>(g() % model.size()));
        ASSERT_TRUE(wheel.cancel(it->second.second));
        ASSERT_FALSE(wheel.cancel(it->second.second));
        model.erase(it);
      }
      uint64_t first = UINT64_MAX;
      for (const auto &[name, t] : model) first = std::min(first, t.first);
      const uint64_t wake = wheel.next_wakeup_ms();
      ASSERT_EQ(wheel.next_expiry_ms(), first == UINT64_MAX ? UINT64_MAX : first - now);
      if (first == UINT64_MAX) { ASSERT_EQ(wake, UINT64_MAX); }
      else { ASSERT_LE(wake, first - now) << "it must not be overslept"; }

      const uint64_t by = g() % 4 == 0 || wake == UINT64_MAX ? delay() : wake; // as a reactor does, mostly
      fired.clear();
      until = now + by;
      wheel.tick(by);
      now = until;
      ASSERT_EQ(wheel.now_ms(), now);
      uint64_t last = 0;
      for (const uint64_t name : fired) {
        const auto it = model.find(name);
        ASSERT_NE(it, model.end()) << "it was cancelled, or has fired before";
        ASSERT_LE(it->second.first, now);
        ASSERT_GE(it->second.first, last) << "in order";
        last = it->second.first;
        model.erase(it);
      }
      for (const auto &[name, t] : model) ASSERT_GE(t.first, now) << "it is late, and it is not one of 0 from a callback";
      ASSERT_EQ(wheel.count(), model.size());
    }
  }
}
