// How often each feature takes memory, once it is warm. These numbers do not depend on the machine:
// one that grows is a step back, and is found here instead of in a profile some day.

#include "test.hpp"

#include <qbuem/core/awaiters.hpp>
#include <qbuem/core/cancel.hpp>
#include <qbuem/core/dispatcher.hpp>
#include <qbuem/core/offload_pool.hpp>
#include <qbuem/core/timer_wheel.hpp>
#include <qbuem/db/connection_pool.hpp>
#include <qbuem/db/smart_cache.hpp>
#include <qbuem/http/backoff.hpp>
#include <qbuem/http/parser.hpp>
#include <qbuem/http/response.hpp>
#include <qbuem/http/router.hpp>
#include <qbuem/pipeline/async_channel.hpp>
#include <qbuem/pipeline/spsc_channel.hpp>
#include <qbuem/pipeline/static_pipeline.hpp>
#include <qbuem/pipeline/task_group.hpp>
#include <qbuem/shm/shm_call.hpp>

#include <atomic>
#include <cstdlib>
#include <future>
#include <new>
#include <string>
#include <thread>
#include <unistd.h>

using namespace qbuem;
using namespace std::chrono_literals;

namespace {
std::atomic<uint64_t> g_taken{0};
}

#ifndef QBUEM_NO_RECYCLER // the sanitizers have their own operator new, and see every allocation
void *operator new(std::size_t n) {
  g_taken.fetch_add(1, std::memory_order_relaxed);
  if (void *p = std::malloc(n == 0 ? 1 : n)) return p;
  throw std::bad_alloc();
}
void operator delete(void *p) noexcept { std::free(p); }
void operator delete(void *p, std::size_t /*n*/) noexcept { std::free(p); }

namespace {

constexpr int kWarmUp = 200;
constexpr int kTimes = 2'000;

/// Allocations of `f()` when it has run some times, in all of `kTimes` runs.
template <typename F>
uint64_t taken_by(F f) {
  for (int i = 0; i < kWarmUp; ++i) f();
  const uint64_t before = g_taken;
  for (int i = 0; i < kTimes; ++i) f();
  return g_taken - before;
}

/// The same for what is awaited, on a reactor.
template <typename F>
uint64_t taken_by_awaiting(F make) {
  Dispatcher d(1);
  std::promise<uint64_t> result;
  d.spawn([](F &f, std::promise<uint64_t> &r) -> Task<void> {
    for (int i = 0; i < kWarmUp; ++i) co_await f();
    const uint64_t before = g_taken;
    for (int i = 0; i < kTimes; ++i) co_await f();
    r.set_value(g_taken - before);
  }(make, result));
  std::jthread loop([&] { d.run(); });
  auto f = result.get_future();
  const bool in_time = f.wait_for(30s) == std::future_status::ready;
  d.stop();
  EXPECT_TRUE(in_time);
  return in_time ? f.get() : UINT64_MAX;
}

Task<int> later(int v) {
  co_await sleep(1us);
  co_return v;
}

TEST(Allocations, HttpRequestAndResponse) {
  const std::string text = "GET /users/42?x=1 HTTP/1.1\r\nHost: a.example\r\nAccept: */*\r\nCookie: a=b\r\n\r\n";
  Router router;
  router.add_route(Method::Get, "/users/:id", [](const Request &, Response &res) { res.body("ok"); });
  Request req;
  Response res;
  HttpParser parser;
  EXPECT_EQ(taken_by([&] {
              parser.reset();
              ASSERT_EQ(parser.parse(text, req).value_or(0), text.size());
              res.clear();
              RouteParams params;
              ASSERT_NE(router.find(req.method(), req.path(), params), nullptr);
              res.header("Content-Type", "text/plain").body("a body that is longer than a short string can be");
            }),
            0U);
}

TEST(Allocations, ChannelsAndTimers) {
  AsyncChannel<int> many(64);
  SpscChannel<int> two(64);
  EXPECT_EQ(taken_by([&] {
              for (int i = 0; i < 40; ++i) ASSERT_TRUE(many.try_send(i) && two.try_send(i));
              for (int i = 0; i < 40; ++i) ASSERT_TRUE(many.try_recv() && two.try_recv());
            }),
            0U);
  TimerWheel wheel;
  EXPECT_EQ(taken_by([&] {
              ASSERT_TRUE(wheel.cancel(wheel.schedule(500, [] {})));
              (void)wheel.schedule(1, [] {});
              wheel.tick(1);
            }),
            0U);
  SmartCache<int, 64> cache;
  EXPECT_EQ(taken_by([&] {
              cache.put("a key that is longer than a short string", 1, 1'000'000'000);
              ASSERT_TRUE(cache.get("a key that is longer than a short string").has_value());
            }),
            0U);
}

TEST(Allocations, Coroutines) {
  EXPECT_EQ(taken_by_awaiting([] { return later(1); }), 0U);
  EXPECT_EQ(taken_by_awaiting([] { return backoff::async_sleep(0ms); }), 0U);
  EXPECT_EQ(taken_by_awaiting([]() -> Task<void> { (void)co_await with_timeout(later(1), 1s); }), 0U);
  EXPECT_EQ(taken_by_awaiting([]() -> Task<void> {
              TaskGroup g;
              for (int i = 0; i < 8; ++i) g.spawn([]() -> Task<Result<void>> { co_await sleep(1us); co_return Result<void>{}; }());
              (void)co_await g.join();
            }),
            0U);
}

TEST(Allocations, OffloadPool) {
  OffloadPool pool(1);
  EXPECT_EQ(taken_by_awaiting([&] { return pool.run([] { return 1; }); }), 0U);
}

TEST(Allocations, SharedMemoryCalls) {
  const std::string name = "alloc" + std::to_string(::getpid());
  auto server = shm::SHMServer::create(name);
  auto client = shm::SHMClient::open(name);
  ASSERT_TRUE(server && client);
  std::optional<Task<void>> serves;
  int n = 0;
  uint64_t before = 0;
  uint64_t taken = UINT64_MAX;
  (void)taken_by_awaiting([&]() -> Task<void> {
              if (!serves) {
                serves = (*server)->serve([](std::string_view t) -> Task<std::string_view> { co_return t; });
                (void)serves->resume();
              }
              (void)co_await (*client)->call("some text");
              const auto r = co_await (*client)->call<int>(5);
              EXPECT_EQ(r.value_or(0), 5);
              if (++n == kWarmUp) before = g_taken;
              if (n < kWarmUp + kTimes) co_return;
              taken = g_taken - before; // without what it takes to end
              (*server)->stop();
              while (!serves->handle.done()) co_await sleep(1ms);
            });
  EXPECT_EQ(taken, 0U);
  (void)shm::SHMServer::unlink(name);
}

TEST(Allocations, Pipeline) {
  Dispatcher d(1);
  auto p = PipelineBuilder<int>{}.add([](int x) { return x + 1; }).add([](int x) -> Task<Result<int>> { co_return x * 2; }).build();
  ASSERT_TRUE(p.start(d).has_value());
  std::promise<uint64_t> result;
  d.spawn([](auto in, auto out, std::promise<uint64_t> &r) -> Task<void> {
    uint64_t before = 0;
    for (int i = 0; i < kWarmUp + kTimes; ++i) {
      if (i == kWarmUp) before = g_taken;
      (void)co_await in->send({i, {}});
      const auto got = co_await out->recv();
      EXPECT_TRUE(got && got->value == (i + 1) * 2);
    }
    r.set_value(g_taken - before);
  }(p.input(), p.output(), result));
  std::jthread loop([&] { d.run(); });
  EXPECT_EQ(result.get_future().get(), 0U);
  p.stop();
  d.stop();
}

struct Nothing final : db::IConnection {
  [[nodiscard]] db::ConnectionState state() const noexcept override { return db::ConnectionState::Idle; }
  Step<Result<std::unique_ptr<db::IStatement>>> prepare(std::string_view /*sql*/) override { co_return nullptr; }
  Step<Result<std::unique_ptr<db::IResultSet>>> query(std::string_view /*sql*/, std::span<const db::Value> /*p*/) override { co_return nullptr; }
  Step<Result<std::unique_ptr<db::ITransaction>>> begin(db::IsolationLevel /*level*/) override { co_return nullptr; }
  Step<Result<void>> close() override { co_return Result<void>{}; }
  Step<bool> ping() override { co_return true; }
};
TEST(Allocations, ConnectionPool) {
  db::ConnectionPool pool([]() -> Task<Result<std::unique_ptr<db::IConnection>>> { co_return std::make_unique<Nothing>(); }, {.min_size = 0, .max_size = 1});
  EXPECT_EQ(taken_by_awaiting([&]() -> Task<void> {
              auto first = co_await pool.acquire();
              auto second = pool.acquire(); // has to wait
              EXPECT_FALSE(second.start());
              first->reset();
              EXPECT_TRUE((co_await second).has_value());
            }),
            0U);
}

} // namespace
#else
TEST(Allocations, AreCounted) { SKIP_TEST() << "the sanitizers have their own operator new"; }
#endif
