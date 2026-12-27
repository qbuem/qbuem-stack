/**
 * @file shm_broadcast_test.cpp
 * @brief SHMPublisher and SHMSubscriber: what arrives, what is reported as lost, processes that are killed.
 */

#include "test.hpp"

#include "reactor_kinds.hpp"

#include <qbuem/core/dispatcher.hpp>
#include <qbuem/pipeline/static_pipeline.hpp>
#include <qbuem/shm/shm_broadcast.hpp>
#include <qbuem/shm/shm_bus.hpp>

#include <array>
#include <atomic>
#include <chrono>
#include <csignal>
#include <string>
#include <sys/wait.h>
#include <thread>
#include <vector>

using namespace qbuem;
using namespace qbuem::shm;
using namespace std::chrono_literals;

namespace {

/// Of a size that is not a multiple of eight, and any mixture of two of them is noticed.
struct Tick {
  uint32_t n = 0;
  std::array<uint32_t, 20> same{};
  static Tick make(uint32_t n) {
    Tick t;
    t.n = n;
    t.same.fill(n * 2654435761U);
    return t;
  }
  [[nodiscard]] bool good() const {
    for (const uint32_t s : same)
      if (s != n * 2654435761U) return false;
    return true;
  }
};
static_assert(sizeof(Tick) % 8 == 4);
using Publisher = SHMPublisher<Tick>;
using Subscriber = SHMSubscriber<Tick>;

struct Name {
  std::string s = "qb" + std::to_string(::getpid()) + "." + std::to_string(++count);
  ~Name() { (void)Publisher::unlink(s); }
  operator std::string_view() const { return s; } // NOLINT
  static inline int count = 0;
};
Publisher::Ptr publisher(const Name &n, size_t capacity) {
  auto r = Publisher::create(n, capacity);
  EXPECT_TRUE(r) << r.error().message();
  return r ? std::move(*r) : nullptr;
}
Subscriber::Ptr subscriber(const Name &n, Subscriber::From from = Subscriber::From::Next) {
  auto r = Subscriber::open(n, from);
  EXPECT_TRUE(r) << r.error().message();
  return r ? std::move(*r) : nullptr;
}
template <typename Pred>
bool eventually(Pred p, std::chrono::milliseconds limit = 20s) {
  for (const auto end = std::chrono::steady_clock::now() + limit; std::chrono::steady_clock::now() < end;) {
    if (p()) return true;
    std::this_thread::sleep_for(200us);
  }
  return p();
}
struct Loop {
  Dispatcher d;
  std::jthread t;
  explicit Loop(size_t n = 1, ReactorKind kind = ReactorKind::Default) : d(n, kind), t([this] { d.run(); }) {}
  ~Loop() { d.stop(); }
};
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

struct Seen {
  std::atomic<uint64_t> got{0};
  std::atomic<uint32_t> last{0};
  std::atomic<int> bad{0};
  std::atomic<int> done{0};
};
Task<void> listen(Subscriber &s, Seen &seen) {
  uint32_t last = 0;
  while (auto t = co_await s.recv()) {
    if (!t->good() || t->n <= last) ++seen.bad;
    last = t->n;
    seen.last = last;
    ++seen.got;
  }
  ++seen.done;
}

} // namespace

TEST(SHMBroadcast, EveryoneGetsEverything) {
  const Name name;
  EXPECT_EQ(Subscriber::open(name).error(), std::errc::no_such_file_or_directory);
  auto out = publisher(name, 5);
  EXPECT_EQ(out->capacity(), 8U);
  out->publish(Tick::make(1));
  auto a = subscriber(name);
  auto b = subscriber(name, Subscriber::From::Oldest);
  EXPECT_FALSE(a->try_recv());
  EXPECT_EQ(b->try_recv()->n, 1U);
  for (uint32_t i = 2; i <= 200; ++i) {
    out->publish(Tick::make(i));
    for (auto *s : {a.get(), b.get()}) {
      const auto t = s->try_recv();
      ASSERT_TRUE(t);
      EXPECT_TRUE(t->n == i && t->good());
      EXPECT_FALSE(s->try_recv());
    }
  }
  EXPECT_EQ(a->lost() + b->lost(), 0U);
  EXPECT_EQ(out->count(), 200U);
}

TEST(SHMBroadcast, CountsWhatIsLost) {
  const Name name;
  auto out = publisher(name, 8);
  auto in = subscriber(name);
  uint32_t sent = 0;
  uint64_t got = 0;
  uint32_t last = 0;
  for (const uint32_t burst : {8U, 9U, 1U, 100U, 7U, 16U, 1000U, 0U, 3U}) {
    for (uint32_t i = 0; i < burst; ++i) out->publish(Tick::make(++sent));
    while (const auto t = in->try_recv()) {
      ++got;
      EXPECT_GT(t->n, last);
      EXPECT_TRUE(t->good());
      last = t->n;
      EXPECT_EQ(got + in->lost(), last);
    }
    EXPECT_EQ(last, sent);
  }
  EXPECT_GT(in->lost(), 1000U);
}

TEST(SHMBroadcast, OnlyTheLatest) {
  const Name name;
  auto out = publisher(name, 8);
  auto in = subscriber(name);
  EXPECT_FALSE(in->try_recv_latest());
  uint32_t sent = 0;
  for (const uint32_t burst : {1U, 2U, 8U, 50U}) {
    for (uint32_t i = 0; i < burst; ++i) out->publish(Tick::make(++sent));
    EXPECT_EQ(in->try_recv_latest()->n, sent);
    EXPECT_FALSE(in->try_recv_latest());
  }
  EXPECT_EQ(in->lost(), 0U);
}

TEST(SHMBroadcast, OnePublisherAtATime) {
  const Name name;
  auto out = publisher(name, 8);
  EXPECT_EQ(Publisher::create(name, 8).error(), std::errc::address_in_use);
  auto in = subscriber(name);
  out->publish(Tick::make(1));
  out->close();
  out.reset();
  out = publisher(name, 64);
  EXPECT_EQ(out->capacity(), 8U); // the same ring
  EXPECT_TRUE(in->is_open());
  out->publish(Tick::make(2));
  EXPECT_EQ(in->try_recv()->n, 1U);
  EXPECT_EQ(in->try_recv()->n, 2U);
  EXPECT_EQ((SHMPublisher<uint64_t>::create(name, 8)).error(), std::errc::invalid_argument);
  EXPECT_FALSE((SHMSubscriber<uint64_t>::open(name)));
  EXPECT_FALSE(Publisher::create(name, 0));
}

TEST(SHMBroadcast, PlacesForSubscribers) {
  const Name name;
  auto out = publisher(name, 8);
  std::vector<Subscriber::Ptr> all;
  for (size_t i = 0; i < kSHMMaxSubscribers; ++i) all.push_back(subscriber(name));
  EXPECT_EQ(Subscriber::open(name).error(), std::errc::no_buffer_space);
  all.erase(all.begin() + 7);
  EXPECT_EQ(exit_code(in_child([&] {
              auto mine = Subscriber::open(name);
              ::_exit(mine ? 7 : 3); // killed, as good as
            })),
            7);
  all.push_back(subscriber(name));
  out->publish(Tick::make(1));
  for (auto &s : all) EXPECT_EQ(s->try_recv()->n, 1U);
}

// Never a mixture of two messages, however fast the publisher is.
TEST(SHMBroadcast, OverwrittenWhileItIsRead) {
  const Name name;
  auto out = publisher(name, 2);
  std::atomic<bool> stop{false};
  std::atomic<int> bad{0};
  std::atomic<uint64_t> got{0};
  std::vector<std::jthread> readers;
  for (int i = 0; i < 3; ++i)
    readers.emplace_back([&, in = subscriber(name)] {
      uint32_t last = 0;
      while (!stop)
        if (const auto t = in->try_recv()) {
          if (!t->good() || t->n <= last) ++bad;
          last = t->n;
          ++got;
        }
    });
  uint32_t n = 0;
  for (const auto end = std::chrono::steady_clock::now() + 1s; std::chrono::steady_clock::now() < end;)
    for (int i = 0; i < 100; ++i) out->publish(Tick::make(++n));
  EXPECT_TRUE(eventually([&] {
    out->publish(Tick::make(++n));
    return got > 100;
  }));
  stop = true;
  readers.clear();
  EXPECT_EQ(bad, 0);
}

class SHMBroadcastWaiting : public ::testing::TestWithParam<NamedReactor> {};
INSTANTIATE_TEST_SUITE_P(Reactors, SHMBroadcastWaiting, ::testing::ValuesIn(kinds()), [](const auto &i) { return i.param.first; });

TEST_P(SHMBroadcastWaiting, AllAreWokenEachTime) {
  const Name name;
  auto out = publisher(name, 64);
  std::array<Seen, 5> seen;
  std::vector<Subscriber::Ptr> in;
  for (size_t i = 0; i < seen.size(); ++i) in.push_back(subscriber(name));
  {
    Loop loop(2, GetParam().second);
    for (size_t i = 0; i < seen.size(); ++i) loop.d.spawn_on(i % 2, listen(*in[i], seen[i]));
    for (uint32_t n = 1; n <= 300; ++n) {
      if (n % 3 == 0) std::this_thread::sleep_for(300us); // so that they sleep
      const auto began = std::chrono::steady_clock::now();
      out->publish(Tick::make(n));
      for (auto &s : seen) ASSERT_TRUE(eventually([&] { return s.last == n; }));
      EXPECT_LT(std::chrono::steady_clock::now() - began, 900ms) << n; // nobody had to look by itself
    }
    out->close();
    for (auto &s : seen) EXPECT_TRUE(eventually([&] { return s.done == 1; }));
  }
  for (auto &s : seen) {
    EXPECT_EQ(s.got, 300U);
    EXPECT_EQ(s.bad, 0);
  }
}

TEST_P(SHMBroadcastWaiting, StopEndsOneOnly) {
  const Name name;
  auto out = publisher(name, 8);
  Seen a;
  Seen b;
  auto x = subscriber(name);
  auto y = subscriber(name);
  Loop loop(1, GetParam().second);
  loop.d.spawn(listen(*x, a));
  loop.d.spawn(listen(*y, b));
  std::this_thread::sleep_for(5ms);
  x->stop();
  EXPECT_TRUE(eventually([&] { return a.done == 1; }));
  out->publish(Tick::make(1));
  EXPECT_TRUE(eventually([&] { return b.last == 1; }));
  EXPECT_EQ(b.done, 0);
  out->close();
  EXPECT_TRUE(eventually([&] { return b.done == 1; }));
}

TEST(SHMBroadcast, PublishersThatAreKilled) {
  const Name name;
  (void)publisher(name, 64);
  Seen seen;
  auto in = subscriber(name);
  EXPECT_FALSE(in->has_publisher());
  {
    Loop loop;
    loop.d.spawn(listen(*in, seen));
    uint64_t total = 0;
    for (int round = 0; round < 30; ++round) {
      const pid_t p = in_child([&] {
        auto out = Publisher::create(name, 64);
        if (!out) ::_exit(3);
        for (;;) (*out)->publish(Tick::make(static_cast<uint32_t>((*out)->count()) + 1));
      });
      std::this_thread::sleep_for(std::chrono::microseconds(2000 + round * 171));
      ::kill(p, SIGKILL);
      EXPECT_EQ(exit_code(p), 1000 + SIGKILL);
      auto out = publisher(name, 64);
      ASSERT_TRUE(out);
      EXPECT_GE(out->count(), total);
      out->publish(Tick::make(static_cast<uint32_t>(out->count()) + 1));
      total = out->count();
      EXPECT_TRUE(eventually([&] { return seen.last == total; })) << round;
    }
    in->stop();
    EXPECT_TRUE(eventually([&] { return seen.done == 1; }));
    EXPECT_EQ(seen.got + in->lost(), total);
  }
  EXPECT_EQ(seen.bad, 0);
}

TEST(SHMBroadcast, SubscribersThatAreKilled) {
  const Name name;
  auto out = publisher(name, 64);
  auto in = subscriber(name);
  uint32_t n = 0;
  for (int round = 0; round < 80; ++round) { // more than there are places
    const pid_t p = in_child([&] {
      auto mine = Subscriber::open(name);
      if (!mine) ::_exit(3);
      [](Subscriber &s) -> Task<void> {
        while (co_await s.recv()) {}
      }(**mine).resume(); // sleeps
    });
    std::this_thread::sleep_for(3ms);
    out->publish(Tick::make(++n));
    ::kill(p, SIGKILL);
    EXPECT_EQ(exit_code(p), 1000 + SIGKILL);
    out->publish(Tick::make(++n));
    EXPECT_EQ(in->try_recv()->n, n - 1);
    EXPECT_EQ(in->try_recv()->n, n);
  }
}

TEST(SHMBroadcast, ForgedMemory) {
  const Name name;
  auto out = publisher(name, 8);
  auto seg = std::move(*SHMSegment::open(name));
  auto &h = *static_cast<SHMBroadcastHeader *>(seg.base());
  for (const uint64_t capacity : {0ULL, 1ULL, 7ULL, 1ULL << 20U, 1ULL << 63U, ~0ULL}) {
    h.capacity = capacity;
    EXPECT_FALSE(Subscriber::open(name)) << capacity;
  }
  h.capacity = 8;
  h.magic = 0;
  EXPECT_EQ(Subscriber::open(name).error(), std::errc::resource_unavailable_try_again);
  EXPECT_FALSE(Publisher::create(name, 8)); // half made: gives up after a while
  h.magic = kSHMBroadcastMagic;
  auto in = subscriber(name);
  for (const uint64_t tail : {~0ULL, 1ULL << 63U, 12345678901ULL}) {
    h.tail = tail;
    (void)in->try_recv(); // ASan would tell
    (void)in->try_recv_latest();
  }
}

TEST(SHMBroadcast, BetweenPipelines) {
  const Name name;
  const Name result;
  auto last = publisher(result, 1024);
  auto in = subscriber(result);
  last.reset();
  auto out = publisher(name, 1024);
  Loop loop;
  auto pipeline = PipelineBuilder<Tick, Tick>{}
                      .with_source(SHMBroadcastSource<Tick>(name))
                      .add([](Tick t) { return Tick::make(t.n * 2); })
                      .with_sink(SHMBroadcastSink<Tick>(result))
                      .build();
  ASSERT_TRUE(pipeline.start(loop.d));
  for (uint32_t i = 1; i <= 100; ++i) out->publish(Tick::make(i));
  for (uint32_t i = 1; i <= 100; ++i) {
    std::optional<Tick> t;
    ASSERT_TRUE(eventually([&] { return (t = in->try_recv()).has_value(); }));
    EXPECT_EQ(t->n, 2 * i);
  }
  out->close();
  std::atomic<bool> done{false};
  loop.d.spawn([](auto &p, std::atomic<bool> &d) -> Task<void> {
    co_await p.drain();
    d = true;
  }(pipeline, done));
  EXPECT_TRUE(eventually([&] { return done.load(); }));
}

// By a process that writes where it should not. The messages are lost, but nobody hangs.
TEST(ShmDamaged, ABroadcastIsNotReadForEver) {
  const std::string name = "bd" + std::to_string(::getpid());
  auto out = SHMPublisher<int>::create(name, 8);
  auto in = SHMSubscriber<int>::open(name);
  auto seg = SHMSegment::open(name);
  ASSERT_TRUE(out && in && seg);
  using Slot = shm::detail::BroadcastSlot<int>;
  auto *slots = reinterpret_cast<Slot *>(static_cast<std::byte *>(seg->base()) + shm::detail::BroadcastRing<int>::kRing);
  for (int i = 0; i < 8; ++i) slots[i].seq.store(uint64_t{1} << 60U);
  EXPECT_FALSE((*in)->try_recv());
  EXPECT_FALSE((*in)->try_recv_latest());
  EXPECT_TRUE(SHMPublisher<int>::unlink(name));
}
