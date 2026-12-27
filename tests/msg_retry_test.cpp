/**
 * @file msg_retry_test.cpp
 * @brief retry(): which errors are tried again, for how long, and what a circuit breaker makes of it. And services that go away for a while.
 */

#include "msg_link_test.hpp"

#include <qbuem/msg/retry.hpp>

#include <stdexcept>
#include <vector>

using namespace link_test;

namespace {
Result<int> no(std::errc e) { return unexpected(std::make_error_code(e)); }
const RetryOptions kQuick{.first_pause = 1ms, .longest_pause = 4ms};
} // namespace

TEST(Retry, OnlyWhatIsSafe) {
  Loop loop;
  loop.run([]() -> Task<void> {
    int calls = 0;
    const auto fails = [&calls](std::errc e, int times) {
      calls = 0;
      return [&calls, e, times](std::chrono::nanoseconds) -> Task<Result<int>> { co_return ++calls <= times ? no(e) : Result<int>(7); };
    };
    auto r = co_await retry(fails(std::errc::no_buffer_space, 2), kQuick);
    EXPECT_TRUE(r && *r == 7);
    EXPECT_EQ(calls, 3);
    r = co_await retry(fails(std::errc::not_connected, 3), kQuick); // once too often
    EXPECT_TRUE(is(r, std::errc::not_connected));
    EXPECT_EQ(calls, 3);
    for (const auto e : {std::errc::timed_out, std::errc::connection_reset, std::errc::permission_denied, std::errc::message_size}) {
      r = co_await retry(fails(e, 1), kQuick); // it may have been done, or will never be
      EXPECT_TRUE(is(r, e));
      EXPECT_EQ(calls, 1);
    }
    auto twice_does_no_harm = kQuick;
    twice_does_no_harm.again = [](std::error_code e) { return may_pass(e) || e == std::errc::timed_out; };
    r = co_await retry(fails(std::errc::connection_reset, 1), twice_does_no_harm);
    EXPECT_TRUE(r && calls == 2);
    // A function that does not wait
    calls = 0;
    r = co_await retry([&](auto) { return ++calls < 2 ? no(std::errc::connection_refused) : Result<int>(1); }, kQuick);
    EXPECT_TRUE(r && calls == 2);
    // Exceptions
    bool thrown = false;
    try {
      (void)co_await retry([&](auto) -> Result<int> { throw std::runtime_error("a mistake"); }, kQuick);
    } catch (const std::runtime_error &) {
      thrown = true;
    }
    EXPECT_TRUE(thrown);
    r = co_await retry([&](auto) -> Result<int> { throw std::bad_alloc(); }, kQuick);
    EXPECT_TRUE(is(r, std::errc::not_enough_memory));
  });
}

TEST(Retry, OneLimitForEverything) {
  Loop loop;
  loop.run([]() -> Task<void> {
    std::vector<std::chrono::nanoseconds> left;
    auto o = kQuick;
    o.attempts = 1'000'000;
    o.limit = 50ms;
    const auto begin = std::chrono::steady_clock::now();
    const auto r = co_await retry([&](std::chrono::nanoseconds t) {
      left.push_back(t);
      return no(std::errc::not_connected);
    }, o);
    const auto time = std::chrono::steady_clock::now() - begin;
    EXPECT_TRUE(is(r, std::errc::not_connected)); // the reason, and not that the time is over
    EXPECT_LT(time, 5s);
    EXPECT_GT(left.size(), 3U);
    EXPECT_LE(left.size(), 100U); // with pauses
    EXPECT_LE(left.front(), 50ms);
    for (size_t i = 1; i < left.size(); ++i) EXPECT_LT(left[i], left[i - 1]);
    o.limit = 0ms;
    EXPECT_TRUE(is(co_await retry([&](auto) { return Result<int>(1); }, o), std::errc::timed_out));
    // For ever, until somebody stops it
    std::stop_source stop;
    o.limit = std::chrono::nanoseconds::max();
    o.longest_pause = 1h;
    o.first_pause = 1h;
    o.stop = stop.get_token();
    std::jthread later([&] {
      std::this_thread::sleep_for(20ms);
      stop.request_stop();
    });
    EXPECT_TRUE(is(co_await retry([&](auto) { return no(std::errc::not_connected); }, o), std::errc::operation_canceled));
  });
}

TEST(Retry, ABreakerSparesTheServiceThatIsDown) {
  Loop loop;
  loop.run([]() -> Task<void> {
    CircuitBreaker breaker({.failure_threshold = 4, .success_threshold = 1, .timeout = 30ms});
    auto o = kQuick;
    o.breaker = &breaker;
    int calls = 0;
    bool works = false;
    const auto ask = [&](std::chrono::nanoseconds) -> Task<Result<int>> {
      ++calls;
      co_return works ? Result<int>(1) : no(std::errc::not_connected);
    };
    EXPECT_TRUE(is(co_await retry(ask, o), std::errc::not_connected));
    EXPECT_EQ(calls, 3);
    EXPECT_TRUE(is(co_await retry(ask, o), std::errc::not_connected)); // opens at the fourth failure, and it does not go on
    EXPECT_EQ(calls, 4);
    for (int i = 0; i < 100; ++i) {
      if (breaker.state() != CircuitBreakerState::Open) break;
      (void)co_await retry(ask, o);
    }
    EXPECT_LE(calls, 6); // not a hundred more
    works = true;
    co_await sleep(50ms);
    EXPECT_TRUE(co_await retry(ask, o));
    EXPECT_TRUE(breaker.state() == CircuitBreakerState::Closed);
    // A "no" of a service that works does not open it.
    for (int i = 0; i < 20; ++i) (void)co_await retry([](auto) { return no(std::errc::permission_denied); }, o);
    EXPECT_TRUE(breaker.state() == CircuitBreakerState::Closed);
  });
}

namespace down {
struct Double {
  using Answer = int64_t;
  int64_t n = 0;
};
using Api = Protocol<Double>;
struct Module {
  static int64_t on(Double &m) { return 2 * m.n; }
};
} // namespace down

/// The service is replaced by a new one again and again. Whoever asks with retry() does not notice.
TEST(Retry, AServiceIsReplacedWhileItIsAsked) {
  const std::string where = place("unix", a_name());
  auto server = std::make_unique<ServerOf<down::Api, down::Module>>(where);
  ClientOf<down::Api> client(where);
  ASSERT_TRUE(client.ready());
  std::atomic<bool> over{false};
  std::atomic<int> right{0};
  std::atomic<int> wrong{0};
  std::thread asks([&] {
    client.loop.run([&]() -> Task<void> {
      const RetryOptions o{.attempts = 1000, .limit = 15s, .first_pause = 1ms, .longest_pause = 20ms, .again = &may_pass}; // to double something twice does no harm
      for (int64_t i = 0; !over; ++i) {
        const auto r = co_await retry([&](auto left) { return client.to.ask(down::Double{i}, left); }, o);
        ++(r && *r == 2 * i ? right : wrong);
      }
    });
  });
  for (int round = 0; round < 5; ++round) {
    const int before = right;
    EXPECT_TRUE(eventually([&] { return right > before + 10; })) << round;
    server.reset();
    std::this_thread::sleep_for(20ms);
    server = std::make_unique<ServerOf<down::Api, down::Module>>(where);
  }
  over = true;
  asks.join();
  EXPECT_GT(right, 50);
  EXPECT_EQ(wrong, 0);
}
