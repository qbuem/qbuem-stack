// A coroutine is destroyed while it waits, for each thing one can wait for. What it waited for
// happens afterwards, and must neither resume the coroutine nor be lost for the others.

#include "test.hpp"

#include "reactor_kinds.hpp"

#include <qbuem/core/cancel.hpp>
#include <qbuem/core/offload_pool.hpp>
#include <qbuem/db/connection_pool.hpp>
#include <qbuem/net/tcp_listener.hpp>
#include <qbuem/net/tcp_stream.hpp>
#include <qbuem/channel/async_channel.hpp>
#include <qbuem/channel/priority_channel.hpp>
#include <qbuem/channel/spsc_channel.hpp>
#include <qbuem/shm/shm_channel.hpp>

#include <atomic>
#include <random>
#include <stdexcept>
#include <thread>

using namespace qbuem;
using namespace std::chrono_literals;

namespace {

class Cancel : public testing::TestWithParam<NamedReactor> {
protected:
  std::unique_ptr<Reactor> reactor = make_reactor(GetParam().second);
  void SetUp() override { Reactor::set_current(reactor.get()); }
  void TearDown() override {
    reactor.reset();
    Reactor::set_current(nullptr);
  }
  void poll(int rounds = 5) {
    for (int i = 0; i < rounds; ++i) (void)reactor->poll(1);
  }
  template <typename P>
  bool poll_until(P p) {
    const auto end = std::chrono::steady_clock::now() + 5s;
    while (!p() && std::chrono::steady_clock::now() < end) (void)reactor->poll(1);
    return p();
  }
  template <typename T>
  T run(Task<T> t) {
    t.resume();
    return finish(std::move(t));
  }
  template <typename T>
  T run(Step<T> s) {
    if (s.start()) return s.await_resume();
    return finish(Task<T>(std::move(s)));
  }
  template <typename T>
  T finish(Task<T> t) { // that has been started
    EXPECT_TRUE(poll_until([&] { return t.await_ready(); }));
    return t.await_resume();
  }
};

struct Pair {
  Pair() {
    EXPECT_EQ(::socketpair(AF_UNIX, SOCK_STREAM, 0, fd), 0);
    for (const int f : fd) EXPECT_EQ(net::set_nonblock_cloexec(f), 0);
  }
  ~Pair() {
    for (const int f : fd) ::close(f);
  }
  int fd[2]{};
};

template <typename T>
Task<void> take(T awaitable, bool &resumed) {
  (void)co_await awaitable;
  resumed = true;
}

TEST_P(Cancel, Sockets) {
  const Pair p;
  char c = 0;
  bool resumed = false;
  {
    auto t = [](int fd, char *b, bool &r) -> Task<void> {
      (void)co_await async_recv(fd, b, 1);
      r = true;
    }(p.fd[0], &c, resumed);
    t.resume();
    poll();
  }
  ASSERT_EQ(::write(p.fd[1], "a", 1), 1);
  poll();
  EXPECT_FALSE(resumed);
  // The next one finds the byte, and a wait after that works as well.
  EXPECT_EQ(run([](int fd, char *b) -> Task<ssize_t> { co_return (co_await async_recv(fd, b, 1)).value; }(p.fd[0], &c)), 1);
  EXPECT_EQ(c, 'a');
  auto again = [](int fd, char *b) -> Task<ssize_t> { co_return co_await AsyncRead{fd, b, 1}; }(p.fd[0], &c);
  again.resume();
  poll();
  ASSERT_EQ(::write(p.fd[1], "b", 1), 1);
  EXPECT_EQ(finish(std::move(again)), 1);
  EXPECT_EQ(c, 'b');
}

TEST_P(Cancel, StreamsReuseTheirRegistration) {
  Pair p;
  TcpStream s(std::exchange(p.fd[0], -1));
  std::array<std::byte, 8> b{};
  for (int i = 0; i < 300; ++i) {
    bool resumed = false;
    {
      auto t = [](TcpStream &x, std::span<std::byte> out, bool &r) -> Task<void> {
        (void)co_await x.read(out);
        r = true;
      }(s, b, resumed);
      t.resume();
      if (i % 2 == 0) poll(1);
    }
    ASSERT_EQ(::write(p.fd[1], "x", 1), 1);
    if (i % 3 == 0) poll(1);
    ASSERT_FALSE(resumed);
    const auto n = run([](TcpStream &x, std::span<std::byte> out) -> Task<Result<size_t>> { co_return co_await x.read(out); }(s, b));
    ASSERT_TRUE(n);
    ASSERT_EQ(*n, 1U) << i;
  }
}

TEST_P(Cancel, TheTurnOfTheOthers) {
  // After 128 calls that did not wait a coroutine goes through the loop: destroy it there.
  const Pair p;
  for (int i = 0; i < 200; ++i) ASSERT_EQ(::write(p.fd[1], "y", 1), 1);
  int n = 0;
  {
    auto t = [](int fd, int &count) -> Task<void> {
      char c = 0;
      while ((co_await async_recv(fd, &c, 1)).value == 1) ++count;
    }(p.fd[0], n);
    t.resume();
  }
  const int before = n;
  EXPECT_LT(before, 200);
  poll();
  EXPECT_EQ(n, before);
}

TEST_P(Cancel, Sleep) {
  bool resumed = false;
  {
    auto t = take(sleep(5), resumed);
    t.resume();
  }
  std::this_thread::sleep_for(10ms);
  poll();
  EXPECT_FALSE(resumed);
}

template <typename Channel>
void channel_case(Reactor &r, Channel &ch) {
  const auto poll = [&] {
    for (int i = 0; i < 5; ++i) (void)r.poll(1);
  };
  std::vector<int> got;
  const auto receive = [&](int id) {
    auto t = [](Channel &c, std::vector<int> &g, int me) -> Task<void> {
      while (auto v = co_await c.recv()) g.push_back(me * 100 + *v);
    }(ch, got, id);
    t.resume();
    return t;
  };
  auto first = receive(1);
  auto second = receive(2);
  { auto dead = std::move(first); } // while it waits
  ASSERT_TRUE(ch.try_send(1));
  poll();
  EXPECT_EQ(got, std::vector<int>{201});

  // The wake-up is on its way to `second` when it is destroyed: the next one must get it.
  auto third = receive(3);
  ASSERT_TRUE(ch.try_send(2));
  { auto dead = std::move(second); }
  poll();
  EXPECT_EQ(got, (std::vector<int>{201, 302}));

  // Senders, the same way.
  { auto dead = std::move(third); }
  while (ch.try_send(7)) {}
  bool sent = false;
  auto send = [](Channel &c, int v, bool &ok) -> Task<void> {
    const auto r = co_await c.send(v);
    ok = r.has_value();
  };
  bool never = false;
  auto s1 = send(ch, 8, never);
  auto s2 = send(ch, 9, sent);
  s1.resume();
  s2.resume();
  ASSERT_TRUE(ch.try_recv());
  { auto dead = std::move(s1); }
  poll();
  EXPECT_TRUE(sent);
  EXPECT_FALSE(never);
  int last = 0;
  while (auto v = ch.try_recv()) last = *v;
  EXPECT_EQ(last, 9);
  ch.close();
}

TEST_P(Cancel, Channels) {
  AsyncChannel<int> many(4);
  channel_case(*reactor, many);
  PriorityChannel<int> urgent(4);
  bool resumed = false;
  {
    auto t = [](PriorityChannel<int> &c, bool &r) -> Task<void> {
      (void)co_await c.recv();
      r = true;
    }(urgent, resumed);
    t.resume();
  }
  ASSERT_TRUE(urgent.try_send(1));
  poll();
  EXPECT_FALSE(resumed);
}

TEST_P(Cancel, OffloadPool) {
  OffloadPool pool(1);
  std::atomic<bool> go{false};
  std::atomic<int> ran{0};
  bool resumed = false;
  {
    auto t = [](OffloadPool &p, std::atomic<bool> &g, std::atomic<int> &n, bool &r) -> Task<void> {
      co_await p.run([&g, &n] {
        while (!g) std::this_thread::yield();
        ++n;
      });
      r = true;
    }(pool, go, ran, resumed);
    t.resume();
  }
  go = true;
  EXPECT_EQ(run([](OffloadPool &p) -> Task<int> { co_return co_await p.run([] { return 5; }); }(pool)), 5);
  EXPECT_EQ(ran, 1);
  poll();
  EXPECT_FALSE(resumed);
}

TEST_P(Cancel, OffloadPoolPassesOnExceptionsAndTheEnd) {
  OffloadPool pool(2);
  const auto text = [](OffloadPool &p) -> Task<std::string> {
    try {
      co_return co_await p.run([]() -> std::string { throw std::runtime_error("from there"); });
    } catch (const std::exception &e) {
      co_return e.what();
    }
  };
  EXPECT_EQ(run(text(pool)), "from there");
  std::atomic<int> done{0};
  for (int i = 0; i < 100; ++i) EXPECT_TRUE(pool.submit([&done] { ++done; }));
  pool.shutdown();
  EXPECT_EQ(done, 100);
  EXPECT_FALSE(pool.submit([] {}));
  EXPECT_NE(run(text(pool)), "from there");
}

struct FakeConnection final : db::IConnection {
  db::ConnectionState state() const noexcept override { return db::ConnectionState::Idle; }
  Step<bool> ping() override { co_return true; }
  Step<Result<std::unique_ptr<db::IStatement>>> prepare(std::string_view) override { co_return nullptr; }
  Step<Result<std::unique_ptr<db::IResultSet>>> query(std::string_view, std::span<const db::Value>) override { co_return nullptr; }
  Step<Result<std::unique_ptr<db::ITransaction>>> begin(db::IsolationLevel) override { co_return nullptr; }
  Step<Result<void>> close() override { co_return {}; }
};

TEST_P(Cancel, ConnectionPool) {
  db::ConnectionPool pool([]() -> Task<Result<std::unique_ptr<db::IConnection>>> { co_return std::make_unique<FakeConnection>(); },
                          {.min_size = 0, .max_size = 1, .acquire_timeout_ms = 3000});
  auto held = run(pool.acquire());
  ASSERT_TRUE(held);
  auto a = pool.acquire();
  auto b = pool.acquire();
  auto c = pool.acquire();
  EXPECT_FALSE(a.start());
  EXPECT_FALSE(b.start());
  EXPECT_FALSE(c.start());
  { auto dead = std::move(a); }                // in line
  pool.return_connection(std::move(*held));    // to b
  { auto dead = std::move(b); }                // who does not live to see it
  EXPECT_TRUE(poll_until([&] { return c.await_ready(); }));
  auto got = c.await_resume();
  ASSERT_TRUE(got);
  pool.return_connection(std::move(*got));
  EXPECT_EQ(pool.idle_count(), 1U);
  EXPECT_EQ(pool.active_count(), 0U);
}

TEST_P(Cancel, SharedMemory) {
  const std::string name = "qbuem.cancel." + std::to_string(::getpid());
  (void)shm::SHMChannel<int>::unlink(name);
  auto ch = shm::SHMChannel<int>::create(name, 2);
  ASSERT_TRUE(ch);
  bool resumed = false;
  {
    auto t = [](shm::SHMChannel<int> &c, bool &r) -> Task<void> {
      (void)co_await c.recv();
      r = true;
    }(**ch, resumed);
    t.resume();
    poll();
  }
  ASSERT_TRUE((*ch)->try_send(4));
  poll();
  EXPECT_FALSE(resumed);
  EXPECT_TRUE((*ch)->try_recv());
  (void)shm::SHMChannel<int>::unlink(name);
}

// ── with_timeout, with_stop ──────────────────────────────────────────────────

struct Witness {
  int *alive;
  explicit Witness(int &n) : alive(&n) { ++n; }
  Witness(const Witness &) = delete;
  Witness &operator=(const Witness &) = delete;
  ~Witness() { --*alive; }
};

Task<Result<int>> nested(int fd, int depth, int &alive) {
  const Witness w(alive);
  if (depth != 0) co_return co_await nested(fd, depth - 1, alive);
  char c = 0;
  const auto r = co_await async_recv(fd, &c, 1);
  co_return static_cast<int>(r.value);
}

TEST_P(Cancel, WithTimeout) {
  const Pair p;
  int alive = 0;
  auto r = run([](int fd, int &n) -> Task<Result<int>> { co_return co_await with_timeout(nested(fd, 5, n), 20ms); }(p.fd[0], alive));
  ASSERT_FALSE(r);
  EXPECT_EQ(r.error(), std::errc::timed_out);
  EXPECT_EQ(alive, 0);

  auto t = [](int fd, int &n) -> Task<Result<int>> { co_return co_await with_timeout(nested(fd, 5, n), 5s); }(p.fd[0], alive);
  t.resume();
  ASSERT_EQ(::write(p.fd[1], "z", 1), 1);
  r = finish(std::move(t));
  ASSERT_TRUE(r);
  EXPECT_EQ(*r, 1);

  // Tasks that are over at once, that throw, that give nothing, and things that are no task.
  EXPECT_EQ(*run([]() -> Task<Result<int>> { co_return co_await with_timeout([]() -> Task<int> { co_return 3; }(), 1s); }()), 3);
  EXPECT_TRUE(run([]() -> Task<Result<void>> { co_return co_await with_timeout(sleep(1), 5s); }()));
  EXPECT_FALSE(run([]() -> Task<Result<void>> { co_return co_await with_timeout(sleep(5000), 1ms); }()));
  EXPECT_FALSE(run([]() -> Task<Result<void>> { co_return co_await with_timeout(sleep(5000), 0ms); }()));
  EXPECT_TRUE(run([]() -> Task<bool> {
    try {
      (void)co_await with_timeout([]() -> Task<int> {
        co_await sleep(1);
        throw std::runtime_error("x");
      }(), 5s);
    } catch (const std::runtime_error &) {
      co_return true;
    }
    co_return false;
  }()));
}

// What channels give to await can be given up like a task: an item is received or stays in the channel.
TEST_P(Cancel, ChannelsWithTimeout) {
  const auto check = [this]<typename C>(C &c) {
    auto r = run([](C &ch) -> Task<Result<std::optional<int>>> { co_return co_await with_timeout(ch.recv(), 2ms); }(c));
    ASSERT_FALSE(r);
    EXPECT_EQ(r.error(), std::errc::timed_out);
    ASSERT_TRUE(c.try_send(7));
    r = run([](C &ch) -> Task<Result<std::optional<int>>> { co_return co_await with_timeout(ch.recv(), 5s); }(c));
    ASSERT_TRUE(r);
    EXPECT_EQ(*r, 7);
    auto waits = [](C &ch) -> Task<Result<std::optional<int>>> { co_return co_await with_timeout(ch.recv(), 5s); }(c);
    waits.resume();
    poll();
    EXPECT_FALSE(waits.await_ready());
    ASSERT_TRUE(c.try_send(8));
    r = finish(std::move(waits));
    ASSERT_TRUE(r);
    EXPECT_EQ(*r, 8);
    while (c.try_send(1)) {}
    EXPECT_EQ(run([](C &ch) -> Task<Result<void>> { co_return co_await with_timeout(ch.send(2), 2ms); }(c)).error(), std::errc::timed_out);
    EXPECT_EQ(c.try_recv(), 1);
    EXPECT_TRUE(run([](C &ch) -> Task<Result<void>> { co_return co_await with_timeout(ch.send(3), 5s); }(c)));
    c.close();
    while (c.try_recv()) {}
    r = run([](C &ch) -> Task<Result<std::optional<int>>> { co_return co_await with_timeout(ch.recv(), 5s); }(c));
    ASSERT_TRUE(r);
    EXPECT_FALSE(*r) << "closed";
  };
  AsyncChannel<int> many(4);
  check(many);
  SpscChannel<int> two(4);
  check(two);
  PriorityChannel<int> levels(4);
  check(levels);

  AsyncChannel<int> c(4);
  std::stop_source source;
  auto t = [](AsyncChannel<int> &ch, std::stop_token s) -> Task<Result<std::optional<int>>> {
    co_return co_await with_stop(ch.recv_until(std::chrono::steady_clock::now() + 60s), s);
  }(c, source.get_token());
  t.resume();
  poll();
  source.request_stop();
  EXPECT_EQ(finish(std::move(t)).error(), std::errc::operation_canceled);
}

// The time is over at the moment when something arrives, again and again.
TEST_P(Cancel, NoItemIsLostByATimeout) {
  constexpr int kItems = 20'000;
  AsyncChannel<int> c(8);
  std::atomic<int> late = 0;
  std::jthread sender([&] {
    for (int i = 1; i <= kItems; ++i) {
      if (i % 1000 == 0) // however slow the receiver is, it is made to wait
        for (const int before = late; late == before;) std::this_thread::yield();
      while (!c.try_send(i)) std::this_thread::yield();
      if (i % 16 == 0) std::this_thread::sleep_for(std::chrono::microseconds(i % 97));
    }
    c.close();
  });
  int last = 0;
  auto t = [](AsyncChannel<int> &ch, std::atomic<int> &timeouts, int &n) -> Task<bool> {
    while (true) {
      const auto r = co_await with_timeout(ch.recv(), std::chrono::microseconds(1 + n % 60));
      if (!r) ++timeouts;
      else if (!*r) co_return true;
      else if (**r != ++n) co_return false;
    }
  }(c, late, last);
  t.resume();
  const auto end = std::chrono::steady_clock::now() + 60s;
  while (!t.await_ready() && std::chrono::steady_clock::now() < end) (void)reactor->poll(1);
  ASSERT_TRUE(t.await_ready());
  EXPECT_TRUE(t.await_resume());
  EXPECT_EQ(last, kItems);
  EXPECT_GE(late, kItems / 1000);
}

TEST_P(Cancel, WithStop) {
  std::stop_source source;
  auto t = [](std::stop_token s) -> Task<Result<void>> { co_return co_await with_stop(sleep(60'000), s); }(source.get_token());
  t.resume();
  poll();
  EXPECT_FALSE(t.await_ready());
  std::jthread([&] { source.request_stop(); }).join();
  auto r = finish(std::move(t));
  ASSERT_FALSE(r);
  EXPECT_EQ(r.error(), std::errc::operation_canceled);
  r = run([](std::stop_token s) -> Task<Result<void>> { co_return co_await with_stop(sleep(60'000), s); }(source.get_token()));
  EXPECT_EQ(r.error(), std::errc::operation_canceled);
}

TEST_P(Cancel, OneInTheOther) {
  // Whichever comes first.
  std::stop_source source;
  auto both = [](std::stop_token s, std::chrono::milliseconds inner, std::chrono::milliseconds outer) -> Task<Result<void>> {
    co_return co_await with_timeout(with_timeout(with_stop(sleep(60'000), s), inner), outer);
  };
  EXPECT_EQ(run(both(source.get_token(), 5ms, 60s)).error(), std::errc::timed_out);
  EXPECT_EQ(run(both(source.get_token(), 60s, 5ms)).error(), std::errc::timed_out);
  auto other = [](std::stop_token s, std::chrono::milliseconds limit) -> Task<Result<void>> {
    co_return co_await with_stop(with_timeout(sleep(60'000), limit), s);
  };
  EXPECT_EQ(run(other(source.get_token(), 5ms)).error(), std::errc::timed_out);
  auto t = other(source.get_token(), 60s);
  t.resume();
  source.request_stop(); // in this thread
  EXPECT_EQ(finish(std::move(t)).error(), std::errc::operation_canceled);
  EXPECT_EQ(run(both(source.get_token(), 60s, 60s)).error(), std::errc::operation_canceled);
}

TEST_P(Cancel, WhatIsReadyIsNotGivenUp) {
  std::stop_source source;
  source.request_stop();
  auto r = run([](std::stop_token s) -> Task<Result<int>> {
    bool is_ready = false; // sleep(0) lets others go first if the time of this turn is over, and then it can be given up
    for (int i = 0; i < 100 && !is_ready; ++i) {
      co_await yield();
      is_ready = (co_await with_stop(sleep(0), s)).has_value();
    }
    EXPECT_TRUE(is_ready);
    EXPECT_EQ(*co_await with_timeout(Step<int>(4), 0ms), 4);
    EXPECT_EQ((co_await with_stop(Step<Result<int>>(std::unexpected(std::make_error_code(std::errc::io_error))), s)).error(), std::errc::io_error);
    co_return co_await with_timeout(with_stop(Step<Result<int>>(5), s), 0ms);
  }(source.get_token()));
  ASSERT_TRUE(r);
  EXPECT_EQ(*r, 5);
}

TEST_P(Cancel, StopComesWhenItIsOver) {
  // What the stop has posted is still in the queue when nobody waits any more.
  std::stop_source source;
  {
    auto t = [](std::stop_token s) -> Task<Result<void>> { co_return co_await with_stop(sleep(60'000), s); }(source.get_token());
    t.resume();
    poll();
    source.request_stop();
  }
  poll();
}

TEST_P(Cancel, StopRacesWithTheEnd) {
  for (int i = 0; i < 300; ++i) {
    std::stop_source source;
    auto t = [](std::stop_token s) -> Task<Result<void>> {
      co_return co_await with_timeout(with_stop(sleep(1), s), 1ms);
    }(source.get_token());
    t.resume();
    std::jthread stopper([&] { source.request_stop(); });
    (void)finish(std::move(t));
  }
  poll();
}

TEST_P(Cancel, ConnectingToNowhere) {
  // The connection attempt goes on until the time is over, and its socket is closed.
  auto listener = TcpListener::bind(*SocketAddr::from_ipv4("127.0.0.1", 0));
  ASSERT_TRUE(listener);
  auto r = run([](TcpListener &l) -> Task<Result<TcpStream>> { co_return co_await with_timeout(l.accept(), 20ms); }(*listener));
  ASSERT_FALSE(r);
  EXPECT_EQ(r.error(), std::errc::timed_out);
}

INSTANTIATE_TEST_SUITE_P(, Cancel, testing::ValuesIn(kinds()), [](const auto &i) { return i.param.first; });

// Coroutines come and go while other threads send to them.
TEST(CancelStress, Channel) {
  AsyncChannel<int> ch(64);
  constexpr int kItems = 20'000;
  std::atomic<int> received{0};
  std::vector<std::jthread> threads;
  for (int s = 0; s < 2; ++s)
    threads.emplace_back([&] {
      for (int i = 0; i < kItems; ++i)
        while (!ch.try_send(i)) std::this_thread::yield();
    });
  for (int r = 0; r < 2; ++r)
    threads.emplace_back([&, r] {
      const auto reactor = make_reactor(ReactorKind::Default);
      Reactor::set_current(reactor.get());
      std::vector<Task<void>> tasks;
      std::minstd_rand random(static_cast<unsigned>(r) + 1);
      const auto receiver = [](AsyncChannel<int> &c, std::atomic<int> &n) -> Task<void> {
        while (co_await c.recv()) ++n;
      };
      for (int i = 0; i < 8; ++i) tasks.push_back(receiver(ch, received));
      for (auto &t : tasks) t.resume();
      const auto end = std::chrono::steady_clock::now() + 60s;
      while (received < 2 * kItems && std::chrono::steady_clock::now() < end) {
        auto &t = tasks[random() % tasks.size()];
        t = receiver(ch, received);
        t.resume();
        (void)reactor->poll(0);
      }
      tasks.clear();
      (void)reactor->poll(0);
      Reactor::set_current(nullptr);
    });
  threads.clear();
  EXPECT_EQ(received, 2 * kItems);
}

/// GCC 14 ended with an internal error at the first line of this that has a limit. So it is compiled for each awaiter.
TEST(CancelText, EverythingThatCanBeAwaited) {
  const auto reactor = make_reactor(ReactorKind::Default);
  Reactor::set_current(reactor.get());
  bool done = false;
  OffloadPool pool(1);
  auto all = [](OffloadPool &threads, bool &over) -> Task<void> {
    const auto text = [](std::string s) -> Task<std::string> { co_return s; };
    const auto slow = [](std::string s) -> Task<Result<std::string>> {
      co_await sleep(1);
      co_return s;
    };
    std::stop_source stop;
    EXPECT_EQ(*co_await with_timeout(text("a"), 10s), "a");
    EXPECT_EQ(*co_await with_timeout(slow("b"), 10s), "b");
    EXPECT_EQ(*co_await with_stop(slow("c"), stop.get_token()), "c");
    EXPECT_EQ(*co_await with_timeout(with_stop(text("d"), stop.get_token()), 10s), "d");
    EXPECT_EQ(*co_await with_timeout(threads.run([] { return std::string("e"); }), 10s), "e");
    AsyncChannel<std::string> many(4);
    PriorityChannel<std::string> urgent(4);
    SpscChannel<std::string> one(4);
    EXPECT_TRUE(co_await with_timeout(many.send("f"), 10s));
    EXPECT_TRUE(urgent.try_send("g"));
    EXPECT_TRUE(co_await with_timeout(one.send("h"), 10s));
    EXPECT_EQ(**co_await with_timeout(many.recv(), 10s), "f");
    EXPECT_EQ(**co_await with_timeout(urgent.recv(), 10s), "g");
    EXPECT_EQ(**co_await with_timeout(one.recv(), 10s), "h");
    EXPECT_EQ((co_await with_timeout(many.recv(), 1ms)).error(), std::errc::timed_out);
    over = true;
  }(pool, done);
  all.resume();
  for (const auto end = std::chrono::steady_clock::now() + 30s; !done && std::chrono::steady_clock::now() < end;) (void)reactor->poll(1);
  EXPECT_TRUE(done);
  Reactor::set_current(nullptr);
}

} // namespace
