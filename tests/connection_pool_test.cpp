/**
 * @file connection_pool_test.cpp
 * @brief ConnectionPool with waiting, failures, time limits and several threads.
 */

#include <qbuem/core/awaiters.hpp>
#include <qbuem/core/dispatcher.hpp>
#include <qbuem/db/connection_pool.hpp>

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <stdexcept>
#include <thread>
#include <vector>

using namespace qbuem;
using namespace qbuem::db;
using namespace std::chrono_literals;

namespace {

/// A database that counts.
struct Server {
  std::atomic<int> open{0};
  std::atomic<int> most_open{0};
  std::atomic<int> made{0};
  std::atomic<int> pings{0};
  std::atomic<bool> refuses{false};
  std::atomic<bool> throws{false};
  std::atomic<bool> alive{true};
  std::atomic<int> connect_ms{0};
};

struct Fake final : IConnection {
  explicit Fake(Server &s) : server(s) {
    const int n = ++server.open;
    int most = server.most_open;
    while (n > most && !server.most_open.compare_exchange_weak(most, n)) {}
    ++server.made;
  }
  ~Fake() override { --server.open; }
  [[nodiscard]] ConnectionState state() const noexcept override { return st; }
  Step<Result<std::unique_ptr<IStatement>>> prepare(std::string_view) override { co_return std::unexpected(std::make_error_code(std::errc::not_supported)); }
  Step<Result<std::unique_ptr<IResultSet>>> query(std::string_view, std::span<const Value>) override { co_return std::unexpected(std::make_error_code(std::errc::not_supported)); }
  Step<Result<std::unique_ptr<ITransaction>>> begin(IsolationLevel) override { co_return std::unexpected(std::make_error_code(std::errc::not_supported)); }
  Step<Result<void>> close() override { co_return Result<void>{}; }
  Step<bool> ping() override {
    ++server.pings;
    co_return server.alive.load();
  }
  void rest() noexcept override { ++rested; }
  [[nodiscard]] std::string_view error_message() const noexcept override { return {reinterpret_cast<const char *>(this), sizeof(*this)}; }
  Server &server;
  ConnectionState st = ConnectionState::Idle;
  int rested = 0;
  std::atomic<int> users{0};
};

/// The one behind what the pool gives out.
Fake &fake_of(IConnection &c) { return *const_cast<Fake *>(reinterpret_cast<const Fake *>(c.error_message().data())); }

ConnectionPool::ConnFactory factory(Server &s) {
  return [&s]() -> Task<Result<std::unique_ptr<IConnection>>> {
    if (s.connect_ms > 0) co_await sleep(s.connect_ms);
    if (s.throws) throw std::runtime_error("no");
    if (s.refuses) co_return std::unexpected(std::make_error_code(std::errc::connection_refused));
    co_return std::unique_ptr<IConnection>(std::make_unique<Fake>(s));
  };
}

/// Runs coroutines, and waits until all are done.
struct Loop {
  Dispatcher d;
  std::jthread t;
  std::atomic<int> running{0};
  explicit Loop(size_t n = 1) : d(n), t([this] { d.run(); }) {}
  ~Loop() { d.stop(); }
  template <typename F>
  void start(F f) {
    ++running;
    d.spawn(run(std::move(f), running));
  }
  template <typename F>
  void run(F f) {
    start(std::move(f));
    wait();
  }
  void wait() {
    for (const auto end = std::chrono::steady_clock::now() + 30s; running != 0;) {
      if (std::chrono::steady_clock::now() > end) {
        ADD_FAILURE() << "still running: " << running;
        std::abort();
      }
      std::this_thread::sleep_for(1ms);
    }
  }
  template <typename F>
  static Task<void> run(F f, std::atomic<int> &n) {
    co_await f();
    --n;
  }
};

} // namespace

TEST(ConnectionPool, EverythingGoesToTheConnection) {
  Server s;
  ConnectionPool pool(factory(s), {.min_size = 0, .max_size = 1});
  Loop loop;
  loop.run([&]() -> Task<void> {
    auto c = co_await PooledConnection::acquire(pool);
    EXPECT_TRUE(c && c->valid());
    if (!c) co_return;
    // What Fake says to all three, and not what one says that has ended.
    EXPECT_EQ((co_await (*c)->prepare("x")).error(), std::errc::not_supported);
    EXPECT_EQ((co_await (*c)->query("x", {})).error(), std::errc::not_supported);
    EXPECT_EQ((co_await (*c)->begin(IsolationLevel::Serializable)).error(), std::errc::not_supported);
    EXPECT_EQ(&std::as_const(*c).get(), &c->get());
  });
}

TEST(ConnectionPool, WaitersAreServedInOrder) {
  Server s;
  ConnectionPool pool(factory(s), {.min_size = 0, .max_size = 1});
  std::vector<int> order;
  Loop loop;
  for (int i = 0; i < 5; ++i)
    loop.start([&, i]() -> Task<void> {
      auto c = co_await PooledConnection::acquire(pool);
      EXPECT_TRUE(c);
      order.push_back(i);
      co_await sleep(2);
    });
  loop.wait();
  EXPECT_EQ(order, (std::vector{0, 1, 2, 3, 4}));
  EXPECT_EQ(s.made, 1);
  EXPECT_EQ(pool.active_count(), 0U);
  EXPECT_EQ(pool.idle_count(), 1U);
}

TEST(ConnectionPool, NeverMoreThanTheLimit) {
  Server s;
  s.connect_ms = 1; // many ask for a connection while the first ones are being made
  ConnectionPool pool(factory(s), {.min_size = 0, .max_size = 3});
  std::atomic<int> shared{0};
  Loop loop(4);
  for (int i = 0; i < 60; ++i)
    loop.start([&, i]() -> Task<void> {
      for (int k = 0; k < 40; ++k) {
        auto c = co_await PooledConnection::acquire(pool);
        if (!c) {
          ADD_FAILURE() << c.error().message();
          co_return;
        }
        Fake &fake = fake_of(c->get());
        if (++fake.users != 1) ++shared;
        if (k % 4 == 0) co_await sleep(1);
        if ((i + k) % 11 == 0) fake.st = ConnectionState::Closed;
        --fake.users;
      }
    });
  loop.wait();
  EXPECT_EQ(shared, 0);
  EXPECT_LE(s.most_open, 3);
  EXPECT_GT(s.made, 3);
  EXPECT_EQ(pool.active_count(), 0U);
}

TEST(ConnectionPool, WaitingHasALimit) {
  Server s;
  ConnectionPool pool(factory(s), {.min_size = 0, .max_size = 1, .acquire_timeout_ms = 30});
  Loop loop;
  loop.run([&]() -> Task<void> {
    auto first = co_await PooledConnection::acquire(pool);
    const auto t = std::chrono::steady_clock::now();
    auto second = co_await PooledConnection::acquire(pool);
    EXPECT_FALSE(second);
    if (!second) EXPECT_EQ(second.error(), std::errc::timed_out);
    EXPECT_GE(std::chrono::steady_clock::now() - t, 28ms);
    first->release();
    EXPECT_TRUE(co_await PooledConnection::acquire(pool));
  });
}

TEST(ConnectionPool, TimeoutAndHandoverAtTheSameTime) {
  Server s;
  ConnectionPool pool(factory(s), {.min_size = 0, .max_size = 1, .acquire_timeout_ms = 2});
  std::atomic<int> got{0};
  std::atomic<int> late{0};
  Loop loop(3);
  for (int i = 0; i < 30; ++i)
    loop.start([&]() -> Task<void> {
      for (int k = 0; k < 30; ++k) {
        auto c = co_await PooledConnection::acquire(pool);
        ++(c ? got : late);
        if (c) co_await sleep(k % 3);
      }
    });
  loop.wait();
  EXPECT_EQ(got + late, 900);
  EXPECT_GT(got, 0);
  EXPECT_GT(late, 0);
  EXPECT_EQ(pool.active_count(), 0U); // none was lost
}

TEST(ConnectionPool, AFailedConnectionFreesItsPlace) {
  Server s;
  s.refuses = true;
  ConnectionPool pool(factory(s), {.min_size = 0, .max_size = 1});
  Loop loop;
  loop.run([&]() -> Task<void> {
    for (int i = 0; i < 3; ++i) {
      auto c = co_await pool.acquire();
      EXPECT_FALSE(c);
      if (!c) EXPECT_EQ(c.error(), std::errc::connection_refused);
    }
    s.throws = true;
    bool thrown = false;
    try {
      (void)co_await pool.acquire();
    } catch (const std::runtime_error &) {
      thrown = true;
    }
    EXPECT_TRUE(thrown);
    EXPECT_EQ(pool.active_count(), 0U);
    s.refuses = s.throws = false;
    EXPECT_TRUE(co_await PooledConnection::acquire(pool));
  });
}

TEST(ConnectionPool, BrokenOnesAreNotUsedAgain) {
  Server s;
  ConnectionPool pool(factory(s), {.min_size = 0, .max_size = 1});
  Loop loop;
  loop.start([&]() -> Task<void> {
    auto c = co_await PooledConnection::acquire(pool);
    co_await sleep(10);
    fake_of(c->get()).st = ConnectionState::Transaction; // forgotten
  });
  loop.start([&]() -> Task<void> { // waits; gets the place, not the connection
    auto c = co_await PooledConnection::acquire(pool);
    EXPECT_TRUE(c);
    EXPECT_EQ(s.made, 2);
  });
  loop.wait();
  EXPECT_EQ(s.most_open, 1);
}

TEST(ConnectionPool, AsksAfterAPause) {
  Server s;
  ConnectionPool pool(factory(s), {.min_size = 0, .max_size = 2, .check_after_ms = 20});
  Loop loop;
  loop.run([&]() -> Task<void> {
    (void)co_await PooledConnection::acquire(pool);
    (void)co_await PooledConnection::acquire(pool);
    EXPECT_EQ(s.pings, 0);
    co_await sleep(30);
    (void)co_await PooledConnection::acquire(pool);
    EXPECT_EQ(s.pings, 1);
    EXPECT_EQ(s.made, 1);
    s.alive = false;
    co_await sleep(30);
    EXPECT_TRUE(co_await PooledConnection::acquire(pool));
    EXPECT_EQ(s.made, 2);
    EXPECT_EQ(s.open, 1);
  });
}

TEST(ConnectionPool, ClosesWhatNobodyNeeds) {
  Server s;
  ConnectionPool pool(factory(s), {.min_size = 1, .max_size = 4, .idle_timeout_ms = 30});
  Loop loop;
  loop.run([&]() -> Task<void> {
    {
      std::vector<PooledConnection> all;
      for (int i = 0; i < 4; ++i) all.push_back(std::move(*co_await PooledConnection::acquire(pool)));
    }
    EXPECT_EQ(pool.idle_count(), 4U);
    co_await sleep(100); // without anybody using the pool
    EXPECT_EQ(pool.idle_count(), 1U);
    EXPECT_EQ(s.open, 1);
  });
}

TEST(ConnectionPool, WarmupAndDrain) {
  Server s;
  auto pool = std::make_unique<ConnectionPool>(factory(s), PoolConfig{.min_size = 3, .max_size = 3});
  Loop loop;
  std::atomic<int> cancelled{0};
  loop.run([&]() -> Task<void> { EXPECT_TRUE(co_await pool->warmup()); });
  EXPECT_EQ(s.open, 3);
  std::vector<PooledConnection> held;
  loop.run([&]() -> Task<void> {
    for (int i = 0; i < 3; ++i) held.push_back(std::move(*co_await PooledConnection::acquire(*pool)));
  });
  EXPECT_EQ(s.made, 3);
  for (int i = 0; i < 4; ++i)
    loop.start([&]() -> Task<void> {
      auto c = co_await pool->acquire();
      if (!c && c.error() == std::errc::operation_canceled) ++cancelled;
    });
  std::this_thread::sleep_for(10ms);
  loop.run([&]() -> Task<void> { co_await pool->drain(); });
  EXPECT_EQ(cancelled, 4);
  EXPECT_EQ(s.open, 3); // still in use
  held.clear();
  EXPECT_EQ(s.open, 0);
  EXPECT_EQ(pool->active_count(), 0U);
}

TEST(ConnectionPool, AssignmentGivesTheOldOneBack) {
  Server s;
  ConnectionPool pool(factory(s), {.min_size = 0, .max_size = 2});
  Loop loop;
  loop.run([&]() -> Task<void> {
    auto a = std::move(*co_await PooledConnection::acquire(pool));
    a = std::move(*co_await PooledConnection::acquire(pool));
    EXPECT_EQ(pool.active_count(), 1U);
    EXPECT_EQ(pool.idle_count(), 1U);
  });
}

TEST(ConnectionPool, DroppedOnesComeBackToo) {
  Server s;
  auto pool = std::make_unique<ConnectionPool>(factory(s), PoolConfig{.min_size = 0, .max_size = 1});
  Loop loop;
  std::unique_ptr<IConnection> kept;
  loop.run([&]() -> Task<void> {
    for (int i = 0; i < 3; ++i) EXPECT_TRUE(co_await pool->acquire()); // without PooledConnection
    EXPECT_EQ(pool->active_count(), 0U);
    EXPECT_EQ(s.made, 1);
    auto c = std::move(*co_await pool->acquire());
    EXPECT_TRUE(co_await c->close()); // now
    EXPECT_EQ(pool->idle_count(), 1U);
    EXPECT_EQ(c->state(), ConnectionState::Closed);
    EXPECT_EQ((co_await c->query("SELECT 1")).error(), std::errc::not_connected);
    EXPECT_FALSE(co_await c->ping());
    kept = std::move(*co_await pool->acquire());
    EXPECT_EQ(fake_of(*kept).rested, 4); // each time that it came back
  });
  pool.reset(); // the user of a connection may outlive it
  EXPECT_EQ(s.open, 1);
  kept.reset();
  EXPECT_EQ(s.open, 0);
}

// Those in the middle, at the front and at the end of the line go away; the others keep their order.
TEST(ConnectionPool, LeavingTheLineAnywhere) {
  Server server;
  ConnectionPool pool(factory(server), {.min_size = 0, .max_size = 1, .acquire_timeout_ms = 20'000});
  Loop loop;
  std::vector<int> order;
  loop.run([&]() -> Task<void> {
    auto first = co_await pool.acquire();
    EXPECT_TRUE(first.has_value());
    std::vector<Step<Result<std::unique_ptr<IConnection>>>> waiting;
    for (int i = 0; i < 9; ++i) {
      waiting.push_back(pool.acquire());
      EXPECT_FALSE(waiting.back().start());
    }
    for (const size_t gone : {8U, 4U, 5U, 0U}) waiting.erase(waiting.begin() + static_cast<std::ptrdiff_t>(gone));
    first->reset();
    for (auto &w : waiting) {
      auto c = co_await w;
      EXPECT_TRUE(c.has_value());
      order.push_back(fake_of(**c).rested); // one more each time it has been given back
    }
    EXPECT_EQ(pool.active_count(), 0U);
  });
  EXPECT_EQ(order, (std::vector{1, 2, 3, 4, 5}));
  EXPECT_EQ(server.made, 1);
}

// The memory of what the pool gives out goes from thread to thread, and outlives the pool.
TEST(ConnectionPool, GivenBackInAnotherThread) {
  Server server;
  std::vector<std::unique_ptr<IConnection>> kept;
  {
    ConnectionPool pool(factory(server), {.min_size = 0, .max_size = 4});
    Loop loop;
    for (int round = 0; round < 50; ++round) {
      std::vector<std::unique_ptr<IConnection>> mine;
      loop.run([&]() -> Task<void> {
        for (int i = 0; i < 4; ++i) mine.push_back(std::move(*co_await pool.acquire()));
      });
      if (round == 49) kept = std::move(mine);
      std::jthread([&] { mine.clear(); }).join();
    }
  }
  EXPECT_EQ(server.made, 4);
  EXPECT_EQ(server.open, 4);
  kept.clear();
  EXPECT_EQ(server.open, 0);
}
