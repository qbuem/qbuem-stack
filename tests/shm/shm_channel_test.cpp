/**
 * @file shm_channel_test.cpp
 * @brief SHMChannel, SHMBus, SHMSource and SHMSink: within a process, between processes, and with
 *        memory that somebody else has written to.
 */

#include "test.hpp"

#include "reactor_kinds.hpp"

#include <qbuem/core/dispatcher.hpp>
#include <qbuem/pipeline/static_pipeline.hpp>
#include <qbuem/shm/shm_bus.hpp>
#include <qbuem/shm/shm_channel.hpp>

#include <fcntl.h>
#include <future>
#include <sys/resource.h>
#include <atomic>
#include <chrono>
#include <csignal>
#include <numeric>
#include <string>
#include <sys/wait.h>
#include <thread>
#include <vector>

using namespace qbuem;
using namespace qbuem::shm;
using namespace std::chrono_literals;

namespace {

struct Msg {
  uint64_t from;
  uint64_t n;
  uint64_t check;
  static Msg make(uint64_t from, uint64_t n) { return {from, n, ~(from * 1'000'003 + n)}; }
  [[nodiscard]] bool good() const { return check == ~(from * 1'000'003 + n); }
};
using Channel = SHMChannel<Msg>;

/// A name of its own for each test, gone afterwards.
struct Name {
  std::string s = "qt" + std::to_string(::getpid()) + "." + std::to_string(++count);
  ~Name() { (void)Channel::unlink(s); }
  operator std::string_view() const { return s; } // NOLINT
  static inline int count = 0;
};

Channel::Ptr made(const Name &n, size_t capacity) {
  auto r = Channel::create(n, capacity);
  EXPECT_TRUE(r) << r.error().message();
  return r ? std::move(*r) : nullptr;
}
Channel::Ptr opened(const Name &n) {
  auto r = Channel::open(n);
  EXPECT_TRUE(r) << r.error().message();
  return r ? std::move(*r) : nullptr;
}

template <typename Pred>
bool eventually(Pred p, std::chrono::milliseconds limit = 20s) {
  for (const auto end = std::chrono::steady_clock::now() + limit; std::chrono::steady_clock::now() < end;) {
    if (p()) return true;
    std::this_thread::sleep_for(1ms);
  }
  return p();
}

struct Loop {
  Dispatcher d;
  std::jthread t;
  explicit Loop(size_t n = 1, ReactorKind kind = ReactorKind::Default) : d(n, kind), t([this] { d.run(); }) {}
  ~Loop() { d.stop(); }
};

} // namespace

// ── The ring ─────────────────────────────────────────────────────────────────

TEST(SHMChannel, KeepsOrderUntilFull) {
  const Name name;
  auto c = made(name, 5);
  ASSERT_TRUE(c);
  EXPECT_EQ(c->capacity(), 8U);
  EXPECT_FALSE(c->try_recv());
  for (uint64_t round = 0; round < 5; ++round) {
    for (uint64_t i = 0; i < 8; ++i) EXPECT_TRUE(c->try_send(Msg::make(round, i)));
    EXPECT_FALSE(c->try_send(Msg::make(9, 9)));
    EXPECT_EQ(c->size_approx(), 8U);
    for (uint64_t i = 0; i < 8; ++i) {
      auto v = c->try_recv();
      ASSERT_TRUE(v);
      EXPECT_EQ((*v)->from, round);
      EXPECT_EQ((**v).n, i);
    }
    EXPECT_FALSE(c->try_recv());
    EXPECT_EQ(c->size_approx(), 0U);
  }
}

TEST(SHMChannel, AHeldMessageKeepsItsSlot) {
  const Name name;
  auto c = made(name, 2);
  ASSERT_TRUE(c->try_send(Msg::make(0, 0)) && c->try_send(Msg::make(0, 1)));
  {
    auto v = c->try_recv();
    ASSERT_TRUE(v);
    EXPECT_FALSE(c->try_send(Msg::make(0, 2)));
    auto moved = std::move(*v);
    EXPECT_FALSE(c->try_send(Msg::make(0, 2)));
    EXPECT_EQ(moved->n, 0U);
    EXPECT_TRUE(*v == nullptr); // NOLINT(bugprone-use-after-move)
  }
  EXPECT_TRUE(c->try_send(Msg::make(0, 2)));
}

TEST(SHMChannel, WritesInPlace) {
  const Name name;
  auto c = made(name, 4);
  EXPECT_TRUE(c->try_send_with([](Msg &m) { m = Msg::make(3, 4); }));
  EXPECT_TRUE((*c->try_recv())->good());
}

TEST(SHMChannel, CapacityOfOne) {
  const Name name;
  auto c = made(name, 1);
  for (uint64_t i = 0; i < 10; ++i) {
    EXPECT_TRUE(c->try_send(Msg::make(0, i)));
    EXPECT_FALSE(c->try_send(Msg::make(0, i)));
    EXPECT_EQ((*c->try_recv())->n, i);
    EXPECT_FALSE(c->try_recv());
  }
}

TEST(SHMChannel, ClosedKeepsWhatWasSent) {
  const Name name;
  auto c = made(name, 4);
  auto peer = opened(name);
  EXPECT_TRUE(c->try_send(Msg::make(0, 7)));
  c->close();
  EXPECT_FALSE(peer->is_open());
  EXPECT_FALSE(peer->try_send(Msg::make(0, 8)));
  EXPECT_EQ((*peer->try_recv())->n, 7U);
  EXPECT_FALSE(peer->try_recv());
}

TEST(SHMChannel, ViewsAndSegmentsMove) {
  const Name name;
  const auto c = made(name, 2);
  ASSERT_TRUE(c->try_send(Msg::make(1, 1)));
  ASSERT_TRUE(c->try_send(Msg::make(1, 2)));
  auto a = c->try_recv();
  auto b = c->try_recv();
  ASSERT_TRUE(a && b);
  EXPECT_FALSE(c->try_send(Msg::make(1, 3)));
  *a = std::move(*b);
  EXPECT_EQ((*a)->n, 2U);
  EXPECT_TRUE(c->try_send(Msg::make(1, 3))) << "the slot of the first is free, though the second object still exists";

  const Name x;
  auto s = SHMSegment::create(x, 100);
  ASSERT_TRUE(s);
  EXPECT_TRUE(s->valid());
  SHMSegment other;
  EXPECT_FALSE(other.valid());
  other = std::move(*s);
  EXPECT_TRUE(other.valid());
  EXPECT_EQ(SHMSegment::create(x, 100).error(), std::errc::file_exists);
  EXPECT_TRUE(SHMSegment::unlink(x));
  EXPECT_TRUE(SHMSegment::unlink(x)) << "nothing to do";
  EXPECT_EQ(SHMSegment::open(x).error(), std::errc::no_such_file_or_directory);
  EXPECT_FALSE(SHMSegment::create(x, size_t{1} << 60U));
  EXPECT_EQ(SHMSegment::open(x).error(), std::errc::no_such_file_or_directory) << "nothing is left behind";
}

struct alignas(256) Wide {
  uint64_t x[40]; // NOLINT
};
TEST(SHMChannel, LargeAlignedMessages) {
  const Name name;
  auto c = SHMChannel<Wide>::create(name, 4);
  ASSERT_TRUE(c);
  Wide w{};
  for (size_t i = 0; i < 40; ++i) w.x[i] = i;
  for (int i = 0; i < 4; ++i) EXPECT_TRUE((*c)->try_send(w));
  for (int i = 0; i < 4; ++i) {
    auto v = (*c)->try_recv();
    ASSERT_TRUE(v);
    EXPECT_EQ(reinterpret_cast<uintptr_t>(v->get()) % 256, 0U);
    EXPECT_EQ((*v)->x[39], 39U);
  }
}

// ── Names ────────────────────────────────────────────────────────────────────

TEST(SHMChannel, OpenNeedsAChannel) {
  const Name name;
  auto r = Channel::open(name);
  ASSERT_FALSE(r);
  EXPECT_EQ(r.error(), std::errc::no_such_file_or_directory);
  EXPECT_TRUE(Channel::unlink(name));
  EXPECT_FALSE(Channel::create(name, 0));
  EXPECT_FALSE(Channel::create(name, SIZE_MAX));
}

TEST(SHMChannel, CreateReplaces) {
  const Name name;
  auto a = made(name, 4);
  EXPECT_TRUE(a->try_send(Msg::make(1, 1)));
  auto b = made(name, 4);
  EXPECT_FALSE(opened(name)->try_recv());
  EXPECT_TRUE(a->try_recv()); // still usable for those who have it
}

TEST(SHMChannel, PeersInAnyOrder) {
  const Name name;
  std::vector<Channel::Ptr> all(8);
  {
    std::vector<std::jthread> ts;
    for (auto &c : all) ts.emplace_back([&] {
      if (auto r = Channel::open_or_create(name, 16)) c = std::move(*r);
    });
  }
  for (auto &c : all) ASSERT_TRUE(c);
  for (uint64_t i = 0; i < 8; ++i) EXPECT_TRUE(all[i]->try_send(Msg::make(0, i)));
  for (uint64_t i = 0; i < 8; ++i) EXPECT_EQ((*all[7 - i]->try_recv())->n, i);
  all[0]->close();
  EXPECT_TRUE((*Channel::open_or_create(name, 16))->is_open());
}

// ── Waiting ──────────────────────────────────────────────────────────────────

class SHMWaiting : public ::testing::TestWithParam<NamedReactor> {
protected:
  ReactorKind kind = GetParam().second;
};
INSTANTIATE_TEST_SUITE_P(Reactors, SHMWaiting, ::testing::ValuesIn(kinds()), [](const auto &i) { return i.param.first; });

namespace {

Task<void> receive_all(Channel &c, std::atomic<uint64_t> &sum, std::atomic<int> &bad, std::atomic<int> &done) {
  while (auto v = co_await c.recv()) {
    if (!(*v)->good()) ++bad;
    sum += (*v)->n;
  }
  ++done;
}
Task<void> send_some(Channel &c, uint64_t from, uint64_t n, std::atomic<int> &done) {
  for (uint64_t i = 1; i <= n; ++i) (void)co_await c.send(Msg::make(from, i));
  ++done;
}

} // namespace

TEST_P(SHMWaiting, WakesQuickly) {
  using Clock = std::chrono::steady_clock;
  const Name name;
  auto c = made(name, 4);
  auto peer = opened(name);
  // The receiver takes the time. If this thread were to spin until then it might occupy the very
  // CPU on which the receiver is to run.
  std::vector<Clock::time_point> arrived;
  std::atomic<bool> done{false};
  Loop loop(1, kind);
  loop.d.spawn([](Channel &ch, std::vector<Clock::time_point> &times, std::atomic<bool> &d) -> Task<void> {
    while (auto v = co_await ch.recv()) times.push_back((*v)->good() ? Clock::now() : Clock::time_point{});
    d = true;
  }(*c, arrived, done));
  std::vector<Clock::time_point> sent;
  for (uint64_t i = 0; i < 50; ++i) {
    std::this_thread::sleep_for(2ms); // so that it sleeps
    sent.push_back(Clock::now());
    // It is full only if the receiver has had no CPU for four rounds. A lost wake-up would keep it full.
    ASSERT_TRUE(eventually([&] { return peer->try_send(Msg::make(0, i)); }));
  }
  peer->close();
  ASSERT_TRUE(eventually([&] { return done.load(); }));
  ASSERT_EQ(arrived.size(), sent.size());
  std::vector<double> us;
  for (size_t i = 0; i < sent.size(); ++i)
    us.push_back(std::chrono::duration<double, std::micro>(arrived[i] - sent[i]).count());
  std::ranges::sort(us);
  RecordProperty("median_us", std::to_string(us[25]));
  EXPECT_GE(us[0], 0);
  EXPECT_LT(us[25], 900.0); // not found by looking every millisecond or second
}

// Somebody takes the byte that is to wake a receiver, and dies: the message is found nevertheless.
TEST_P(SHMWaiting, AWakeUpThatIsStolen) {
  const Name name;
  auto c = made(name, 4);
  auto peer = opened(name);
  const int thief = ::open(shm::detail::fifo_path(std::string(name), "r").c_str(), O_RDWR | O_NONBLOCK);
  ASSERT_GE(thief, 0);
  std::atomic<bool> stop{false};
  std::thread stealing([&] {
    char b = 0;
    while (!stop) (void)!::read(thief, &b, 1);
  });
  std::atomic<uint64_t> sum{0};
  std::atomic<int> bad{0};
  std::atomic<int> done{0};
  Loop loop(1, kind);
  loop.d.spawn(receive_all(*c, sum, bad, done));
  for (uint64_t i = 1; i <= 2; ++i) {
    std::this_thread::sleep_for(20ms); // it sleeps
    ASSERT_TRUE(peer->try_send(Msg::make(0, i)));
    EXPECT_TRUE(eventually([&] { return sum == i * (i + 1) / 2; }, 5s)) << i;
  }
  stop = true;
  stealing.join();
  ::close(thief);
  c->close();
  EXPECT_TRUE(eventually([&] { return done == 1; }));
  EXPECT_EQ(bad, 0);
}

// Without a descriptor to wait with it looks every millisecond.
TEST_P(SHMWaiting, WithoutDescriptors) {
  const Name name;
  auto c = made(name, 4);
  auto peer = opened(name);
  std::atomic<uint64_t> sum{0};
  std::atomic<int> bad{0};
  std::atomic<int> done{0};
  Loop loop(1, kind);
  std::promise<void> runs;
  loop.d.post([&] { runs.set_value(); });
  runs.get_future().wait();
  rlimit before{};
  ASSERT_EQ(::getrlimit(RLIMIT_NOFILE, &before), 0);
  const int next = ::dup(0); // the lowest that is free
  ::close(next);
  const rlimit tight{static_cast<rlim_t>(next), before.rlim_max};
  ASSERT_EQ(::setrlimit(RLIMIT_NOFILE, &tight), 0);
  loop.d.spawn(receive_all(*c, sum, bad, done));
  std::this_thread::sleep_for(20ms);
  EXPECT_TRUE(peer->try_send(Msg::make(0, 7)));
  EXPECT_TRUE(eventually([&] { return sum == 7; }, 500ms));
  ASSERT_EQ(::setrlimit(RLIMIT_NOFILE, &before), 0);
  c->close();
  EXPECT_TRUE(eventually([&] { return done == 1; }));
  EXPECT_EQ(bad, 0);
}

TEST_P(SHMWaiting, ManySendersAndReceivers) {
  const Name name;
  auto a = made(name, 4); // small: both sides wait all the time
  auto b = opened(name);
  std::atomic<uint64_t> sum{0};
  std::atomic<int> bad{0};
  std::atomic<int> received{0};
  std::atomic<int> sent{0};
  b->set_spin(10us); // and a does not
  constexpr uint64_t kEach = 3000;
  Loop loop(4, kind);
  for (int i = 0; i < 6; ++i) loop.d.spawn(receive_all(i % 2 ? *a : *b, sum, bad, received));
  for (uint64_t i = 0; i < 6; ++i) loop.d.spawn(send_some(i % 2 ? *a : *b, i, kEach, sent));
  ASSERT_TRUE(eventually([&] { return sent == 6; }));
  a->close();
  ASSERT_TRUE(eventually([&] { return received == 6; }));
  EXPECT_EQ(sum, 6 * (kEach * (kEach + 1) / 2));
  EXPECT_EQ(bad, 0);
}

TEST_P(SHMWaiting, ReactorsThatLookAroundBeforeTheySleep) {
  const Name name;
  auto a = made(name, 4);
  auto b = opened(name);
  std::atomic<uint64_t> sum{0};
  std::atomic<int> bad{0};
  std::atomic<int> received{0};
  std::atomic<int> sent{0};
  constexpr uint64_t kEach = 3000;
  Loop busy(2, kind);
  Loop lazy(2, kind);
  busy.d.set_busy_poll(20us);
  for (int i = 0; i < 6; ++i) (i % 2 ? busy : lazy).d.spawn(receive_all(i % 2 ? *a : *b, sum, bad, received));
  for (uint64_t i = 0; i < 6; ++i) (i % 2 ? lazy : busy).d.spawn(send_some(i % 2 ? *a : *b, i, kEach, sent));
  ASSERT_TRUE(eventually([&] { return sent == 6; }));
  a->close();
  ASSERT_TRUE(eventually([&] { return received == 6; }));
  EXPECT_EQ(sum, 6 * (kEach * (kEach + 1) / 2));
  EXPECT_EQ(bad, 0);
}

TEST_P(SHMWaiting, DestroyedInEveryStageOfWaiting) {
  const Name name;
  auto c = made(name, 4);
  const auto r = make_reactor(kind);
  Reactor::set_current(r.get());
  const auto wait_once = [](Channel &ch) -> Task<void> { (void)co_await ch.recv(); };
  for (const int polls : {0, 1, 2}) {
    for (const bool message : {false, true}) {
      auto t = std::make_unique<Task<void>>(wait_once(*c));
      t->handle.resume();
      if (polls == 1) (void)r->poll(0); // still being asked
      if (polls == 2) (void)r->poll(1); // asleep
      if (message) (void)c->try_send(Msg::make(0, 1));
      t.reset();
      (void)r->poll(0);
      if (message) EXPECT_TRUE(c->try_recv()) << polls;
      EXPECT_FALSE(c->try_recv());
    }
  }
  Reactor::set_current(nullptr);
}

TEST_P(SHMWaiting, CloseEndsAllWaiting) {
  const Name name;
  auto c = made(name, 1);
  const Name full_name;
  auto full = made(full_name, 1);
  ASSERT_TRUE(full->try_send(Msg::make(0, 0)));
  std::atomic<uint64_t> sum{0};
  std::atomic<int> bad{0};
  std::atomic<int> done{0};
  Loop loop(2, kind);
  for (int i = 0; i < 10; ++i) loop.d.spawn(receive_all(*c, sum, bad, done));
  for (int i = 0; i < 10; ++i) loop.d.spawn(send_some(*full, 0, 1, done));
  std::this_thread::sleep_for(20ms);
  EXPECT_EQ(done, 0);
  const auto t = std::chrono::steady_clock::now();
  opened(name)->close();
  opened(full_name)->close();
  EXPECT_TRUE(eventually([&] { return done == 20; }));
  EXPECT_LT(std::chrono::steady_clock::now() - t, 700ms);
}

TEST_P(SHMWaiting, StopIsLocal) {
  const Name name;
  auto c = made(name, 4);
  auto other = opened(name);
  std::atomic<uint64_t> sum{0};
  std::atomic<int> bad{0};
  std::atomic<int> done{0};
  std::atomic<int> other_done{0};
  Loop loop(2, kind);
  for (int i = 0; i < 5; ++i) loop.d.spawn(receive_all(*c, sum, bad, done));
  loop.d.spawn(receive_all(*other, sum, bad, other_done));
  std::this_thread::sleep_for(20ms);
  const auto t = std::chrono::steady_clock::now();
  c->stop();
  EXPECT_TRUE(eventually([&] { return done == 5; }));
  EXPECT_LT(std::chrono::steady_clock::now() - t, 700ms);
  EXPECT_EQ(other_done, 0);
  EXPECT_TRUE(c->try_send(Msg::make(0, 5)));
  EXPECT_TRUE(eventually([&] { return sum == 5; }));
  c->close();
  EXPECT_TRUE(eventually([&] { return other_done == 1; }));
}

TEST_P(SHMWaiting, StopAndCloseAtAnyMoment) {
  for (int round = 0; round < 60; ++round) {
    const Name name;
    auto c = made(name, 2);
    std::atomic<uint64_t> sum{0};
    std::atomic<int> bad{0};
    std::atomic<int> done{0};
    Loop loop(2, kind);
    for (int i = 0; i < 3; ++i) loop.d.spawn(receive_all(*c, sum, bad, done));
    loop.d.spawn(send_some(*c, 0, 200, done));
    std::this_thread::sleep_for(std::chrono::microseconds(round * 7));
    if (round % 2 == 0) c->stop();
    else c->close();
    ASSERT_TRUE(eventually([&] { return done == 4; })) << round;
    EXPECT_EQ(bad, 0);
  }
}

TEST(SHMChannel, WithoutAReactorTheThreadWaits) {
  const Name name;
  auto c = made(name, 2);
  std::atomic<uint64_t> sum{0};
  std::atomic<int> bad{0};
  std::atomic<int> done{0};
  std::jthread receiver([&] { receive_all(*c, sum, bad, done).resume(); });
  std::jthread sender([&] {
    std::this_thread::sleep_for(5ms);
    send_some(*c, 0, 1000, done).resume();
    c->close();
  });
  sender.join();
  receiver.join();
  EXPECT_EQ(done, 2);
  EXPECT_EQ(sum, 500'500U);
}

// ── Processes ────────────────────────────────────────────────────────────────

namespace {

// In the child: no checks, no exit handlers.
template <typename F>
pid_t in_child(F f) {
  const pid_t p = ::fork();
  if (p == 0) {
    f();
    ::_exit(0);
  }
  return p;
}
int exit_code(pid_t p) {
  int status = 0;
  ::waitpid(p, &status, 0);
  return WIFEXITED(status) ? WEXITSTATUS(status) : 1000 + WTERMSIG(status);
}

} // namespace

TEST(SHMProcesses, SendersInOthers) {
  const Name name;
  auto c = made(name, 8);
  std::vector<pid_t> children;
  constexpr uint64_t kEach = 20'000;
  for (uint64_t i = 0; i < 3; ++i)
    children.push_back(in_child([&, i] {
      auto mine = Channel::open(name);
      if (!mine) ::_exit(3);
      std::atomic<int> done{0};
      send_some(**mine, i, kEach, done).resume();
      if (done != 1) ::_exit(4);
    }));
  std::vector<uint64_t> next(3, 1);
  [](Channel &ch, std::vector<uint64_t> &seen) -> Task<void> {
    for (uint64_t i = 0; i < 3 * kEach; ++i) {
      auto v = co_await ch.recv();
      EXPECT_TRUE((*v)->good());
      EXPECT_EQ((*v)->n, seen[(*v)->from]++); // each sender's messages in order
    }
  }(*c, next).resume();
  for (const pid_t p : children) EXPECT_EQ(exit_code(p), 0);
  for (const uint64_t n : next) EXPECT_EQ(n, kEach + 1);
  EXPECT_FALSE(c->try_recv());
}

TEST(SHMProcesses, ASleeperThatIsKilledTakesNothingWithIt) {
  const Name name;
  auto c = made(name, 8);
  for (int round = 0; round < 5; ++round) {
    const pid_t p = in_child([&] {
      auto mine = Channel::open(name);
      if (!mine) ::_exit(3);
      [](Channel &ch) -> Task<void> { (void)co_await ch.recv(); }(**mine).resume();
    });
    std::this_thread::sleep_for(30ms); // asleep
    ::kill(p, SIGKILL);
    EXPECT_EQ(exit_code(p), 1000 + SIGKILL);
    std::atomic<uint64_t> sum{0};
    std::atomic<int> bad{0};
    std::atomic<int> done{0};
    Loop loop;
    auto mine = opened(name);
    loop.d.spawn(receive_all(*mine, sum, bad, done));
    std::this_thread::sleep_for(5ms);
    for (uint64_t i = 1; i <= 100; ++i)
      while (!c->try_send(Msg::make(0, i))) std::this_thread::yield();
    EXPECT_TRUE(eventually([&] { return sum == 5050; }));
    mine->stop();
    EXPECT_TRUE(eventually([&] { return done == 1; }));
  }
}

TEST(SHMProcesses, KilledWhileItSendsOrReads) {
  const Name name;
  auto c = made(name, 4);
  uint64_t sent = 0;
  for (int round = 0; round < 12; ++round) {
    const bool sending = round % 2 == 0;
    ASSERT_TRUE(c->try_send(Msg::make(0, ++sent)));
    int ready[2];
    ASSERT_EQ(::pipe(ready), 0);
    const pid_t p = in_child([&] {
      auto mine = Channel::open(name);
      if (!mine) ::_exit(3);
      const auto stay = [&] {
        (void)!::write(ready[1], "x", 1);
        for (;;) ::pause();
      };
      if (sending) (void)(*mine)->try_send_with([&](Msg &) { stay(); });
      auto v = (*mine)->try_recv();
      stay();
    });
    char x = 0;
    ASSERT_EQ(::read(ready[0], &x, 1), 1);
    ::close(ready[0]);
    ::close(ready[1]);
    ASSERT_TRUE(c->try_send(Msg::make(0, ++sent)));
    if (sending) {
      EXPECT_EQ((*c->try_recv())->n, sent - 1);
      for (int i = 0; i < 30; ++i) { // it still runs, so everybody waits for it
        EXPECT_FALSE(c->try_recv());
        std::this_thread::sleep_for(1ms);
      }
    } else {
      EXPECT_EQ((*c->try_recv())->n, sent); // the one before has been received, by the other
    }
    ::kill(p, SIGKILL);
    siginfo_t info{};
    ASSERT_EQ(::waitid(P_PID, static_cast<id_t>(p), &info, WEXITED | WNOWAIT), 0); // ended, but still a zombie
    if (sending) {
      std::optional<SHMView<Msg>> v;
      EXPECT_TRUE(eventually([&] { return (v = c->try_recv()).has_value(); }));
      ASSERT_TRUE(v);
      EXPECT_EQ((*v)->n, sent);
    }
    // All slots can be used again.
    for (int i = 0; i < 4; ++i) EXPECT_TRUE(eventually([&] { return c->try_send(Msg::make(0, ++sent)) || (--sent, false); })) << i;
    for (int i = 0; i < 4; ++i) EXPECT_TRUE(c->try_recv()) << i;
    EXPECT_EQ(exit_code(p), 1000 + SIGKILL);
  }
}

TEST(SHMProcesses, ASleeperGoesOnWhenTheSenderIsKilled) {
  const Name name;
  auto c = made(name, 4);
  int ready[2];
  ASSERT_EQ(::pipe(ready), 0);
  const pid_t p = in_child([&] {
    auto mine = Channel::open(name);
    if (!mine) ::_exit(3);
    (void)(*mine)->try_send_with([&](Msg &) {
      (void)!::write(ready[1], "x", 1);
      for (;;) ::pause();
    });
  });
  char x = 0;
  ASSERT_EQ(::read(ready[0], &x, 1), 1);
  ::close(ready[0]);
  ::close(ready[1]);
  std::atomic<uint64_t> sum{0};
  std::atomic<int> bad{0};
  std::atomic<int> done{0};
  {
    Loop loop;
    loop.d.spawn(receive_all(*c, sum, bad, done));
    ASSERT_TRUE(c->try_send(Msg::make(0, 7)));
    std::this_thread::sleep_for(50ms);
    EXPECT_EQ(sum, 0U);
    ::kill(p, SIGKILL);
    EXPECT_EQ(exit_code(p), 1000 + SIGKILL);
    EXPECT_TRUE(eventually([&] { return sum == 7; }));
    c->close();
    EXPECT_TRUE(eventually([&] { return done == 1; }));
  }
}

TEST(SHMProcesses, KilledAtAnyMoment) {
  const Name name;
  auto c = made(name, 8);
  std::atomic<bool> stop{false};
  std::atomic<uint64_t> got{0};
  std::atomic<int> wrong{0};
  std::jthread reader([&] {
    while (!stop)
      if (auto v = c->try_recv()) {
        if (!(*v)->good()) ++wrong;
        ++got;
      }
  });
  for (int round = 0; round < 40; ++round) {
    std::vector<pid_t> children;
    for (uint64_t k = 0; k < 2; ++k)
      children.push_back(in_child([&] {
        auto mine = Channel::open(name);
        if (!mine) ::_exit(3);
        for (uint64_t i = 0;; ++i) {
          (void)(*mine)->try_send(Msg::make(k, i));
          if (k == 1) (void)(*mine)->try_recv();
        }
      }));
    std::this_thread::sleep_for(std::chrono::microseconds(3000 + round * 137));
    for (const pid_t p : children) ::kill(p, SIGKILL);
    for (const pid_t p : children) EXPECT_EQ(exit_code(p), 1000 + SIGKILL);
    const uint64_t before = got;
    for (int i = 0; i < 20; ++i) EXPECT_TRUE(eventually([&] { return c->try_send(Msg::make(9, 9)); }));
    EXPECT_TRUE(eventually([&] { return got >= before + 12; })) << round; // all but what may still be in the ring
  }
  stop = true;
  reader.join();
  EXPECT_EQ(wrong, 0);
}

TEST(SHMProcesses, PlacesOfThoseThatEndedAreUsedAgain) {
  const Name name;
  auto c = made(name, 8);
  std::vector<Channel::Ptr> all;
  for (size_t i = 1; i < kSHMMaxUsers; ++i) all.push_back(opened(name));
  EXPECT_EQ(Channel::open(name).error(), std::errc::no_buffer_space);
  all.pop_back();
  EXPECT_EQ(exit_code(in_child([&] {
              auto mine = Channel::open(name);
              ::_exit(mine ? 7 : 3); // does not leave the list
            })),
            7);
  EXPECT_TRUE(Channel::open(name));
}

TEST(SHMChannel, Batches) {
  const Name name;
  auto c = made(name, 8);
  std::vector<Msg> in;
  for (uint64_t i = 0; i < 20; ++i) in.push_back(Msg::make(1, i));
  std::vector<Msg> out(20);
  EXPECT_EQ(c->try_recv_batch(out), 0U);
  uint64_t next = 0;
  for (size_t sent = 0; sent < in.size();) {
    sent += c->send_batch(std::span<const Msg>(in).subspan(sent));
    const size_t n = c->try_recv_batch(std::span<Msg>(out).first(5));
    EXPECT_EQ(n, std::min<size_t>(5, sent - next));
    for (size_t i = 0; i < n; ++i) EXPECT_EQ(out[i].n, next++);
  }
  const size_t rest = c->try_recv_batch(out);
  EXPECT_EQ(next + rest, 20U);
  c->close();
  EXPECT_EQ(c->send_batch(in), 0U);
}

// ── Memory that others have written to ───────────────────────────────────────

namespace {

struct Forged {
  Name name;
  Channel::Ptr channel = made(name, 8);
  SHMSegment seg = std::move(*SHMSegment::open(name));
  SHMHeader &header() { return *static_cast<SHMHeader *>(seg.base()); }
  bool opens() { return Channel::open(name).has_value(); }
};

} // namespace

TEST(SHMSecurity, OpenChecksTheHeader) {
  Forged f;
  SHMHeader &h = f.header();
  EXPECT_TRUE(f.opens());
  for (const uint64_t capacity : {0ULL, 7ULL, 1ULL << 20U, 1ULL << 63U, ~0ULL}) {
    h.capacity = capacity;
    EXPECT_FALSE(f.opens()) << capacity;
  }
  h.capacity = 8;
  ++h.slot_size;
  EXPECT_FALSE(f.opens());
  --h.slot_size;
  ++h.value_size;
  EXPECT_FALSE(f.opens());
  --h.value_size;
  h.magic = 1;
  EXPECT_FALSE(f.opens());
  h.magic = 0;
  EXPECT_EQ(Channel::open(f.name).error(), std::errc::resource_unavailable_try_again);
  EXPECT_TRUE(Channel::open_or_create(f.name, 8)); // half made, and nobody makes it: another takes its place
}

TEST(SHMSecurity, OpenChecksTheSize) {
  const Name name;
  auto seg = SHMSegment::create(name, 1);
  ASSERT_TRUE(seg);
  EXPECT_FALSE(Channel::open(name));
  EXPECT_FALSE(SHMSegment::create(name, 1)); // exists
}

TEST(SHMSecurity, OtherTypeOfMessage) {
  Forged f;
  EXPECT_FALSE((SHMChannel<uint64_t>::open(f.name)));
  EXPECT_FALSE((SHMChannel<uint64_t>::open_or_create(f.name, 8)));
}

TEST(SHMSecurity, AnyPositionStaysInTheRing) {
  Forged f;
  for (const uint64_t pos : {~0ULL, 1ULL << 63U, 12345678901ULL}) {
    f.header().tail = pos;
    f.header().head = pos;
    (void)f.channel->try_send(Msg::make(0, 0)); // ASan would tell
    (void)f.channel->try_recv();
    EXPECT_LE(f.channel->size_approx(), 8U);
  }
}

// ── SHMBus ───────────────────────────────────────────────────────────────────

TEST(SHMBus, Topics) {
  SHMBus bus;
  EXPECT_TRUE(bus.declare<Msg>("a", TopicScope::LOCAL_ONLY, 32));
  EXPECT_FALSE(bus.declare<Msg>("a", TopicScope::LOCAL_ONLY, 32));
  EXPECT_TRUE(bus.has_topic("a"));
  EXPECT_FALSE(bus.has_topic("b"));
  EXPECT_EQ(bus.subscribe<Msg>("b"), nullptr);
  EXPECT_FALSE(bus.try_publish("b", Msg{}));
  struct SameSize { uint64_t x[3]; }; // NOLINT
  EXPECT_FALSE(bus.try_publish("a", SameSize{}));
  EXPECT_EQ(bus.subscribe<SameSize>("a"), nullptr);
  const std::string base(100, 'x'); // names that differ only at the end
  EXPECT_TRUE(bus.declare<Msg>(base + "1", TopicScope::LOCAL_ONLY));
  EXPECT_TRUE(bus.declare<Msg>(base + "2", TopicScope::LOCAL_ONLY));
  for (int i = 0; bus.topic_count() < SHMBus::kMaxTopics; ++i)
    ASSERT_TRUE(bus.declare<Msg>("t" + std::to_string(i), TopicScope::LOCAL_ONLY));
  EXPECT_FALSE(bus.declare<Msg>("one too many", TopicScope::LOCAL_ONLY));
}

TEST(SHMBus, LocalMessagesOfAnyType) {
  SHMBus bus;
  ASSERT_TRUE(bus.declare<std::string>("s", TopicScope::LOCAL_ONLY, 4));
  EXPECT_FALSE(bus.declare<std::string>("shared", TopicScope::SYSTEM_WIDE, 4));
  auto one = bus.subscribe<std::string>("s");
  auto two = bus.subscribe<std::string>("s");
  EXPECT_EQ(one->topic(), "s");
  EXPECT_EQ(one->scope(), TopicScope::LOCAL_ONLY);
  EXPECT_TRUE(bus.try_publish("s", std::string("first")));
  EXPECT_TRUE(bus.try_publish("s", std::string("second")));
  auto a = one->try_recv();
  auto b = two->try_recv();
  ASSERT_TRUE(a && b);
  EXPECT_EQ(**a, "first"); // each message to one subscriber
  EXPECT_EQ(**b, "second");
  EXPECT_FALSE(one->try_recv());
}

TEST(SHMBus, ReachesOtherProcesses) {
  const Name name;
  SHMBus bus;
  ASSERT_TRUE(bus.declare<Msg>(name, TopicScope::SYSTEM_WIDE, 4));
  const pid_t p = in_child([&] {
    SHMBus mine;
    if (!mine.declare<Msg>(name, TopicScope::SYSTEM_WIDE, 4)) ::_exit(3);
    bool ok = false;
    [](SHMBus &b, const Name &n, bool &o) -> Task<void> {
      for (uint64_t i = 1; i <= 100; ++i) o = (co_await b.publish(n.s, Msg::make(1, i))).has_value();
    }(mine, name, ok).resume();
    if (!ok) ::_exit(4);
    mine.close<Msg>(name);
  });
  uint64_t sum = 0;
  auto sub = bus.subscribe<Msg>(name);
  EXPECT_EQ(sub->scope(), TopicScope::SYSTEM_WIDE);
  [](ISubscription<Msg> &s, uint64_t &total) -> Task<void> {
    while (auto m = co_await s.recv()) total += (*m)->n;
  }(*sub, sum).resume();
  EXPECT_EQ(exit_code(p), 0);
  EXPECT_EQ(sum, 5050U);
}

// ── Pipelines ────────────────────────────────────────────────────────────────

TEST(SHMPipeline, SourceAndSink) {
  const Name in_name;
  const Name out_name;
  auto in = made(in_name, 8);
  Loop loop(2);
  auto pipeline = PipelineBuilder<Msg, Msg>{}
                      .with_source(SHMSource<Msg>(in_name))
                      .add<Msg>([](Msg m) -> Task<Result<Msg>> { co_return Msg::make(m.from + 1, m.n); })
                      .with_sink(SHMSink<Msg>(out_name, 8))
                      .build();
  ASSERT_TRUE(pipeline.start(loop.d));
  auto out = opened(out_name);
  uint64_t sum = 0;
  std::jthread producer([&] {
    for (uint64_t i = 1; i <= 1000; ++i)
      while (!in->try_send(Msg::make(0, i))) std::this_thread::yield();
  });
  [](Channel &c, uint64_t &total) -> Task<void> {
    for (int i = 0; i < 1000; ++i) {
      auto v = co_await c.recv();
      EXPECT_TRUE((*v)->good());
      EXPECT_EQ((*v)->from, 1U);
      total += (*v)->n;
    }
  }(*out, sum).resume();
  EXPECT_EQ(sum, 500'500U);
  // The source sleeps now. Stopping must not need another message, nor close the channel.
  std::atomic<bool> drained{false};
  loop.d.spawn([](auto &p, std::atomic<bool> &d) -> Task<void> {
    co_await p.drain();
    d = true;
  }(pipeline, drained));
  EXPECT_TRUE(eventually([&] { return drained.load(); }));
  EXPECT_TRUE(in->is_open());
}

// By a process that writes where it should not. The messages are lost, but nobody hangs.
TEST(ShmDamaged, AChannelIsNotReadForEver) {
  const std::string name = "cd" + std::to_string(::getpid());
  auto c = SHMChannel<int>::create(name, 8);
  auto seg = SHMSegment::open(name);
  ASSERT_TRUE(c && seg);
  auto *slots = reinterpret_cast<SHMSlot<int> *>(static_cast<std::byte *>(seg->base()) + SHMChannel<int>::segment_size(8) - 8 * sizeof(SHMSlot<int>));
  for (int i = 0; i < 8; ++i) slots[i].seq.store(uint64_t{1} << 60U);
  EXPECT_FALSE((*c)->try_recv());
  EXPECT_FALSE((*c)->try_send(1));
  EXPECT_TRUE(SHMChannel<int>::unlink(name));
}
