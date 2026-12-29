// One set of expectations for every reactor of the platform: kqueue, or epoll and io_uring.
// A program must not be able to tell which one it runs on.

#include "test.hpp"

#include <limits>
#include <qbuem/core/exact_sleep.hpp>
#include <qbuem/core/awaiters.hpp>
#include <qbuem/core/dispatcher.hpp>
#include <qbuem/core/platform_reactor.hpp>
#include <qbuem/core/task.hpp>
#include <qbuem/net/tcp_stream.hpp>

#include <array>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <fcntl.h>
#include <functional>
#include <memory>
#include <random>
#include <string>
#include <sys/resource.h>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <vector>

using namespace qbuem;
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

namespace {

double ms_since(Clock::time_point t) { return std::chrono::duration<double, std::milli>(Clock::now() - t).count(); }

double cpu_ms() {
  rusage u{};
  getrusage(RUSAGE_SELF, &u);
  const auto ms = [](const timeval &t) { return static_cast<double>(t.tv_sec) * 1e3 + static_cast<double>(t.tv_usec) / 1e3; };
  return ms(u.ru_utime) + ms(u.ru_stime);
}

struct Pair {
  int a = -1;
  int b = -1;
  Pair() {
    std::array<int, 2> s{};
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, s.data()) != 0) return;
    a = s[0];
    b = s[1];
    fcntl(a, F_SETFL, O_NONBLOCK);
    fcntl(b, F_SETFL, O_NONBLOCK);
  }
  Pair(Pair &&o) noexcept : a(std::exchange(o.a, -1)), b(std::exchange(o.b, -1)) {}
  Pair(const Pair &) = delete;
  Pair &operator=(const Pair &) = delete;
  Pair &operator=(Pair &&) = delete;
  ~Pair() {
    close_a();
    close_b();
  }
  void close_a() { if (a >= 0) close(std::exchange(a, -1)); }
  void close_b() { if (b >= 0) close(std::exchange(b, -1)); }
};

void put(int fd, std::string_view s = "x") { ASSERT_EQ(write(fd, s.data(), s.size()), static_cast<ssize_t>(s.size())); }

size_t drain(int fd) {
  std::array<char, 4096> buf{};
  size_t total = 0;
  for (ssize_t n = 0; (n = read(fd, buf.data(), buf.size())) > 0;) total += static_cast<size_t>(n);
  return total;
}

void allow_many_files() {
  rlimit l{};
  getrlimit(RLIMIT_NOFILE, &l);
  l.rlim_cur = std::min<rlim_t>(l.rlim_max, 20000);
  setrlimit(RLIMIT_NOFILE, &l);
}

/// Every test runs with a reactor that sleeps at once, and with one that looks around before.
struct Variant {
  ReactorKind kind;
  std::chrono::nanoseconds busy;
};

class ReactorTest : public testing::TestWithParam<Variant> {
protected:
  void SetUp() override {
    r = make_reactor(kind());
    if (kind() == ReactorKind::IoUring && r->name() != "io_uring")
      SKIP_TEST() << "io_uring is not available here";
    r->set_busy_poll(GetParam().busy);
    Reactor::set_current(r.get());
  }
  void TearDown() override { Reactor::set_current(nullptr); }
  static ReactorKind kind() { return GetParam().kind; }

  bool pump(const std::function<bool()> &done, int budget_ms = 2000) {
    const auto start = Clock::now();
    while (!done() && ms_since(start) < budget_ms) EXPECT_TRUE(r->poll(5));
    return done();
  }
  void pump_for(int ms) { pump([] { return false; }, ms); }

  std::unique_ptr<Reactor> r;
};

INSTANTIATE_TEST_SUITE_P(All, ReactorTest,
#ifdef QBUEM_HAS_IOURING
                         testing::Values(Variant{ReactorKind::Default, 0ns}, Variant{ReactorKind::Default, 200us},
                                         Variant{ReactorKind::IoUring, 0ns}, Variant{ReactorKind::IoUring, 200us}),
#else
                         testing::Values(Variant{ReactorKind::Default, 0ns}, Variant{ReactorKind::Default, 200us}),
#endif
                         [](const auto &i) {
                           return std::string(i.param.kind == ReactorKind::Default ? "Default" : "IoUring") +
                                  (i.param.busy > 0ns ? "Busy" : "");
                         });

// ─── Timers ──────────────────────────────────────────────────────────────────

// What a thread posts may lead to the end of the reactor before that thread has left post().
TEST_P(ReactorTest, MayEndAsSoonAsAPostHasRun) {
  std::atomic<Reactor *> next{nullptr};
  std::atomic<bool> over{false};
  std::thread poster([&] {
    while (!over)
      if (Reactor *to = next.exchange(nullptr)) to->post([to] { to->stop(); });
  });
  for (int i = 0; i < 2000; ++i) {
    const auto one = make_reactor(kind());
    one->set_busy_poll(GetParam().busy);
    next = one.get();
    while (one->is_running()) (void)one->poll(i % 2 == 0 ? 1000 : 0);
  }
  over = true;
  poster.join();
}

TEST_P(ReactorTest, TimerOfZeroRunsInTheNextRound) {
  bool fired = false;
  ASSERT_TRUE(r->register_timer(0, [&](int) { fired = true; }));
  EXPECT_FALSE(fired);
  ASSERT_TRUE(r->poll(1000));
  EXPECT_TRUE(fired);
}

TEST_P(ReactorTest, TimerIsNeverEarlyAlsoWhenSetAfterALongWait) {
  double after = -1;
  Clock::time_point start;
  std::jthread t([&] {
    std::this_thread::sleep_for(80ms);
    r->post([&] {
      start = Clock::now();
      ASSERT_TRUE(r->register_timer(40, [&](int) { after = ms_since(start); }));
    });
  });
  while (after < 0) ASSERT_TRUE(r->poll(-1));
  EXPECT_GE(after, 40.0);
}

TEST_P(ReactorTest, TimersAroundASlotOfTheWheelFireInOrderAndOnTime) {
  std::vector<int> order;
  std::vector<std::pair<double, int>> due; // on a busy computer the later ones may be set milliseconds after the first
  const auto start = Clock::now();
  for (const int ms : {300, 257, 256, 255, 1, 128}) {
    ASSERT_TRUE(r->register_timer(ms, [&, ms](int) {
      EXPECT_GE(ms_since(start), ms);
      order.push_back(ms);
    }));
    due.emplace_back(ms_since(start) + ms, ms);
  }
  const double cpu = cpu_ms();
  while (order.size() < 6) ASSERT_TRUE(r->poll(-1));
  std::ranges::sort(due);
  double least = 1000;
  for (size_t i = 1; i < due.size(); ++i) least = std::min(least, due[i].first - due[i - 1].first);
  std::vector<int> expected;
  for (const auto &d : due) expected.push_back(d.second);
  if (least > 0.5) EXPECT_EQ(order, expected); // else it is not known which of two is first
  EXPECT_LT(cpu_ms() - cpu, 100) << "the loop must sleep between timers";
}

TEST_P(ReactorTest, TimersAreExactToLessThanAMillisecond) {
  // Some virtual machines cannot do it, or not all the time: so a plain sleep takes turns with it.
  const ExactSleep sleep_exactly;
  int judged = 0;
  for (const auto delay : {50us, 250us, 1000us, 1300us, 7100us}) {
    auto least = std::chrono::nanoseconds::max(); // others may be late because of whatever else runs here
    // Again if all were late: a virtual machine can be like that for a moment, and then only for some of the sleeps. We would always be.
    for (int round = 0; round < 5 && least >= 400us; ++round) {
      std::vector<std::chrono::nanoseconds> system;
      auto now = std::chrono::nanoseconds::max();
      for (int i = 0; i < 40; ++i) {
        const auto start = Clock::now();
        std::chrono::nanoseconds took{};
        ASSERT_TRUE(r->register_timer(delay, [&](int) { took = Clock::now() - start; }));
        while (took.count() == 0) ASSERT_TRUE(r->poll(-1));
        EXPECT_GE(took, delay) << "never early";
        now = std::min(now, took - delay);
        const auto slept = Clock::now();
        sleep_exactly(delay);
        system.push_back(Clock::now() - slept - delay);
      }
      std::ranges::sort(system);
      if (system[system.size() / 2] <= 200us) least = std::min(least, now);
      else if (round == 0) break; // it cannot do it now
    }
    if (least == std::chrono::nanoseconds::max()) continue;
    ++judged;
    EXPECT_LT(least, 400us) << "after " << delay.count() << " us";
  }
  RecordProperty("judged", judged);
  if (judged == 0) SKIP_TEST() << "this system cannot sleep exactly";
}

// What the kernel was told about the first timer has to follow.
TEST_P(ReactorTest, FirstTimerChanges) {
  std::mt19937 g(3);
  for (int round = 0; round < 60; ++round) {
    std::vector<std::pair<int, Clock::time_point>> waiting; // id, due
    size_t fired = 0;
    for (int i = 0; i < 6; ++i) {
      const auto delay = std::chrono::microseconds(g() % 3000);
      const auto due = Clock::now() + delay;
      const auto id = r->register_timer(delay, [&, due](int) {
        EXPECT_GE(Clock::now(), due);
        ++fired;
      });
      ASSERT_TRUE(id);
      waiting.emplace_back(*id, due);
      const size_t before = fired;
      if (g() % 2 == 0) ASSERT_TRUE(r->poll(0)); // it is told now
      if (g() % 3 == 0 && fired == before) {
        const size_t k = g() % waiting.size();
        const auto [gone, at] = waiting[k];
        if (at > Clock::now() + 1ms) { // certainly still there
          ASSERT_TRUE(r->unregister_timer(gone));
          waiting.erase(waiting.begin() + static_cast<std::ptrdiff_t>(k));
        }
      }
    }
    const auto start = Clock::now();
    while (fired < waiting.size()) {
      ASSERT_TRUE(r->poll(500));
      ASSERT_LT(Clock::now() - start, 400ms) << "a timer was overslept";
    }
    EXPECT_EQ(fired, waiting.size());
  }
}

TEST_P(ReactorTest, TimersOfAnyLength) {
  using std::chrono::nanoseconds;
  int fired = 0;
  std::vector<int> ids;
  for (const auto d : {nanoseconds::max(), nanoseconds(std::chrono::hours(24 * 365)), nanoseconds(std::chrono::minutes(74))})
    ids.push_back(*r->register_timer(d, [&](int) { ADD_FAILURE(); }));
  ids.push_back(*r->register_timer(std::numeric_limits<int>::max(), [&](int) { ADD_FAILURE(); }));
  for (const auto d : {nanoseconds::min(), nanoseconds(-1), nanoseconds(0), nanoseconds(1)}) ASSERT_TRUE(r->register_timer(d, [&](int) { ++fired; }));
  ASSERT_TRUE(r->register_timer(-5, [&](int) { ++fired; }));
  EXPECT_TRUE(pump([&] { return fired == 5; }));
  for (const int id : ids) ASSERT_TRUE(r->unregister_timer(id));
}

TEST_P(ReactorTest, TimerCancelsAnotherOfTheSameMoment) {
  int ran = 0;
  int a = 0;
  int b = 0;
  a = *r->register_timer(20, [&](int) { ++ran; (void)r->unregister_timer(b); });
  b = *r->register_timer(20, [&](int) { ++ran; (void)r->unregister_timer(a); });
  pump_for(60);
  EXPECT_EQ(ran, 1);
}

TEST_P(ReactorTest, IdOfAFiredTimerDoesNotCancelALaterOne) {
  const int old = *r->register_timer(0, [](int) {});
  ASSERT_TRUE(r->poll(0));
  int fired = 0;
  for (int i = 0; i < 300; ++i) ASSERT_TRUE(r->register_timer(5, [&](int) { ++fired; }));
  ASSERT_TRUE(r->unregister_timer(old));
  EXPECT_TRUE(pump([&] { return fired == 300; }));
}

// Weeks later the number of a timer that is over must not be that of another one. It came back after 131072 timers.
TEST_P(ReactorTest, NumbersOfTimersDoNotComeBack) {
  std::vector<int> all;
  std::vector<int> now;
  for (const size_t most : {1, 70, 3000, 100}) { // the wheel grows meanwhile
    for (int i = 0; i < 100'000; ++i) {
      const auto id = r->register_timer(100'000, [](int) {});
      ASSERT_TRUE(id);
      ASSERT_GT(*id, 0);
      all.push_back(*id);
      now.push_back(*id);
      if (now.size() < most) continue;
      for (const int n : now) ASSERT_TRUE(r->unregister_timer(n));
      now.clear();
    }
  }
  bool fired = false;
  ASSERT_TRUE(r->register_timer(1, [&](int) { fired = true; }));
  for (const int n : now) ASSERT_TRUE(r->unregister_timer(n));
  for (const int n : all) ASSERT_TRUE(r->unregister_timer(n)); // all over
  std::ranges::sort(all);
  EXPECT_TRUE(std::ranges::adjacent_find(all) == all.end());
  while (!fired) ASSERT_TRUE(r->poll(1000));
}
TEST_P(ReactorTest, TimerCallbackReceivesItsId) {
  int got = 0;
  const int id = *r->register_timer(1, [&](int i) { got = i; });
  EXPECT_GT(id, 0);
  EXPECT_TRUE(pump([&] { return got != 0; }));
  EXPECT_EQ(got, id);
}

TEST_P(ReactorTest, HundredThousandTimers) {
  int fired = 0;
  std::vector<int> ids;
  for (int i = 0; i < 100'000; ++i) {
    const auto id = r->register_timer(i % 50, [&](int) { ++fired; });
    ASSERT_TRUE(id);
    if (i % 2 == 0) ids.push_back(*id);
  }
  for (const int id : ids) ASSERT_TRUE(r->unregister_timer(id));
  EXPECT_TRUE(pump([&] { return fired == 50'000; }, 5000));
  pump_for(20);
  EXPECT_EQ(fired, 50'000);
}

// ─── File descriptors ────────────────────────────────────────────────────────

TEST_P(ReactorTest, DataThatWasThereBeforeTheRegistrationIsReported) {
  Pair p;
  put(p.b);
  int n = 0;
  ASSERT_TRUE(r->register_event(p.a, EventType::Read, [&](int fd) { ++n; drain(fd); }));
  EXPECT_TRUE(pump([&] { return n == 1; }));
  ASSERT_TRUE(r->unregister_event(p.a, EventType::Read));
}

// Whoever watches a socket, and however often: once it is closed the other side has to learn of it.
TEST_P(ReactorTest, ClosingEndsTheConnectionHoweverItWasWatched) {
  for (const EventType type : {EventType::Read, EventType::Write})
    for (const int how : {0, 1, 2, 3}) {
      Pair p;
      int n = 0;
      std::function<void(int)> on = [&](int fd) {
        if (type == EventType::Read) drain(fd);
        ++n;
        if (how == 1 || (how == 2 && n % 3 == 0)) ASSERT_TRUE(r->register_event(fd, type, on)); // from within
      };
      ASSERT_TRUE(r->register_event(p.a, type, on));
      for (int i = 1; i <= 7; ++i) {
        const int before = n;
        if (type == EventType::Read) put(p.b);
        ASSERT_TRUE(r->poll(type == EventType::Read ? 1000 : 1));
        if (type == EventType::Read) { EXPECT_GT(n, before); }
        if (how == 3) ASSERT_TRUE(r->register_event(p.a, type, on)); // from outside
      }
      ASSERT_TRUE(r->unregister_event(p.a, type));
      ::close(std::exchange(p.a, -1));
      pump_for(5);
      std::array<char, 16> rest{};
      EXPECT_EQ(::recv(p.b, rest.data(), rest.size(), MSG_DONTWAIT), 0)
          << "how " << how << (type == EventType::Read ? ", read" : ", write") << ": somebody still holds it";
    }
}

TEST_P(ReactorTest, RegistrationStaysUntilItIsRemoved) {
  Pair p;
  size_t got = 0;
  ASSERT_TRUE(r->register_event(p.a, EventType::Read, [&](int fd) { got += drain(fd); }));
  for (size_t i = 1; i <= 100; ++i) {
    put(p.b);
    ASSERT_TRUE(pump([&] { return got == i; })) << i;
  }
  ASSERT_TRUE(r->unregister_event(p.a, EventType::Read));
  put(p.b);
  pump_for(20);
  EXPECT_EQ(got, 100U);
}

TEST_P(ReactorTest, DataLeftUnreadIsNotReportedAgainUntilMoreArrives) {
  Pair p;
  int n = 0;
  ASSERT_TRUE(r->register_event(p.a, EventType::Read, [&](int) { ++n; }));
  put(p.b);
  ASSERT_TRUE(pump([&] { return n == 1; }));
  pump_for(20);
  EXPECT_LE(n, 2); // once more is allowed, spinning is not
  const int before = n;
  put(p.b);
  EXPECT_TRUE(pump([&] { return n > before; }));
  ASSERT_TRUE(r->unregister_event(p.a, EventType::Read));
}

TEST_P(ReactorTest, UnreadDataIsReportedAgainAfterANewRegistration) {
  Pair p;
  put(p.b, "abc");
  std::string got;
  for (int i = 0; i < 3; ++i) { // one byte each time, as a reader with a small buffer does
    bool ran = false;
    ASSERT_TRUE(r->register_event(p.a, EventType::Read, [&](int fd) {
      char c = 0;
      ASSERT_EQ(read(fd, &c, 1), 1);
      got += c;
      ran = true;
      (void)r->unregister_event(fd, EventType::Read);
    }));
    ASSERT_TRUE(pump([&] { return ran; })) << i;
  }
  EXPECT_EQ(got, "abc");
}

TEST_P(ReactorTest, SecondRegistrationReplacesTheFirst) {
  Pair p;
  int first = 0;
  int second = 0;
  ASSERT_TRUE(r->register_event(p.a, EventType::Read, [&](int) { ++first; }));
  ASSERT_TRUE(r->register_event(p.a, EventType::Read, [&](int fd) { ++second; drain(fd); }));
  put(p.b);
  EXPECT_TRUE(pump([&] { return second > 0; }));
  EXPECT_EQ(first, 0);
  ASSERT_TRUE(r->unregister_event(p.a, EventType::Read));
}

TEST_P(ReactorTest, ReaderAndWriterOfOneFdAreIndependent) {
  Pair p;
  int reads = 0;
  int writes = 0;
  ASSERT_TRUE(r->register_event(p.a, EventType::Read, [&](int fd) { ++reads; drain(fd); }));
  for (int i = 1; i <= 20; ++i) {
    ASSERT_TRUE(r->register_event(p.a, EventType::Write, [&](int fd) {
      ++writes;
      (void)r->unregister_event(fd, EventType::Write);
    }));
    ASSERT_TRUE(pump([&] { return writes == i; }));
    const int before = reads;
    put(p.b);
    ASSERT_TRUE(pump([&] { return reads > before; }));
  }
  ASSERT_TRUE(r->unregister_event(p.a, EventType::Read));
}

TEST_P(ReactorTest, RemovedCallbackDoesNotRunAnyMore) {
  Pair p;
  put(p.b);
  bool removed = false;
  bool late = false;
  const auto both = [&](int fd) {
    late |= removed;
    removed = true;
    (void)r->unregister_event(fd, EventType::Read);
    (void)r->unregister_event(fd, EventType::Write);
  };
  ASSERT_TRUE(r->register_event(p.a, EventType::Read, both));
  ASSERT_TRUE(r->register_event(p.a, EventType::Write, both));
  pump_for(30);
  EXPECT_TRUE(removed);
  EXPECT_FALSE(late);
}

TEST_P(ReactorTest, CallbackMayDestroyWhatItOwns) {
  Pair p;
  put(p.b);
  auto state = std::make_shared<std::string>("still here");
  const std::weak_ptr<std::string> weak = state;
  std::string seen;
  ASSERT_TRUE(r->register_event(p.a, EventType::Read, [&, state](int fd) {
    (void)r->unregister_event(fd, EventType::Read);
    seen = *state; // the callback lives until it returns
  }));
  state.reset();
  ASSERT_TRUE(pump([&] { return !seen.empty(); }));
  EXPECT_EQ(seen, "still here");
  EXPECT_TRUE(weak.expired());
}

TEST_P(ReactorTest, HangUpWakesTheReaderOfAPipe) {
  std::array<int, 2> p{};
  ASSERT_EQ(pipe(p.data()), 0);
  ssize_t n = -1;
  ASSERT_TRUE(r->register_event(p[0], EventType::Read, [&](int fd) {
    char c = 0;
    n = read(fd, &c, 1);
    (void)r->unregister_event(fd, EventType::Read);
  }));
  ASSERT_TRUE(r->poll(1));
  close(p[1]);
  const double cpu = cpu_ms();
  EXPECT_TRUE(pump([&] { return n == 0; }));
  EXPECT_LT(cpu_ms() - cpu, 100);
  close(p[0]);
}

TEST_P(ReactorTest, ClosedPeerWakesAWaitingWriter) {
  Pair p;
  std::array<char, 4096> junk{};
  while (write(p.a, junk.data(), junk.size()) > 0) {}
  bool woke = false;
  ASSERT_TRUE(r->register_event(p.a, EventType::Write, [&](int fd) {
    woke = true;
    (void)r->unregister_event(fd, EventType::Write);
  }));
  pump_for(10);
  EXPECT_FALSE(woke);
  p.close_b();
  EXPECT_TRUE(pump([&] { return woke; }));
}

TEST_P(ReactorTest, BadFdIsAnErrorOrRunsTheCallback) {
  Pair p;
  const int fd = p.a;
  p.close_a();
  bool ran = false;
  const auto ok = r->register_event(fd, EventType::Read, [&](int) { ran = true; });
  EXPECT_TRUE(!ok || pump([&] { return ran; }));
  EXPECT_FALSE(r->register_event(-1, EventType::Read, [](int) {}));
}

TEST_P(ReactorTest, RegularFileIsAlwaysReady) {
  FILE *f = std::tmpfile();
  ASSERT_NE(f, nullptr);
  ASSERT_GT(std::fputs("data", f), 0);
  std::fflush(f);
  std::rewind(f);
  bool ran = false;
  ASSERT_TRUE(r->register_event(fileno(f), EventType::Read, [&](int fd) {
    ran = true;
    (void)r->unregister_event(fd, EventType::Read);
  }));
  EXPECT_TRUE(pump([&] { return ran; }));
  std::fclose(f);
}

TEST_P(ReactorTest, ReusedNumberIsAnotherFile) {
  for (int round = 0; round < 50; ++round) {
    int old = -1;
    {
      Pair p;
      old = p.a;
      ASSERT_TRUE(r->register_event(p.a, EventType::Read, [](int) { ADD_FAILURE() << "event of a closed file"; }));
      ASSERT_TRUE(r->poll(0));
      if (kind() == ReactorKind::IoUring) ASSERT_TRUE(r->unregister_event(p.a, EventType::Read));
    }
    Pair q;
    ASSERT_EQ(q.a, old);
    bool ran = false;
    ASSERT_TRUE(r->register_event(q.a, EventType::Read, [&](int fd) {
      ran = true;
      drain(fd);
      (void)r->unregister_event(fd, EventType::Read);
    }));
    put(q.b);
    ASSERT_TRUE(pump([&] { return ran; })) << round;
  }
}

TEST_P(ReactorTest, FdClosedAndReusedWithinOneRound) {
  // Both are ready in the same round. The first callback replaces the second file.
  Pair p;
  auto q = std::make_unique<Pair>();
  Pair fresh_source;
  put(p.b);
  put(q->b);
  bool wrong = false;
  bool replaced = false;
  int second = q->a;
  const auto swap_other = [&](int fd) {
    drain(fd);
    if (std::exchange(replaced, true)) return;
    (void)r->unregister_event(p.a, EventType::Read);
    (void)r->unregister_event(second, EventType::Read);
    q.reset();
    ASSERT_EQ(dup2(fresh_source.a, second), second);
    (void)r->register_event(second, EventType::Write, [&](int f) { (void)r->unregister_event(f, EventType::Write); });
    (void)r->register_event(second, EventType::Read, [&](int) { wrong = true; }); // nothing was sent
  };
  ASSERT_TRUE(r->register_event(p.a, EventType::Read, swap_other));
  ASSERT_TRUE(r->register_event(second, EventType::Read, [&](int fd) {
    if (!replaced) drain(fd);
    else wrong = true;
  }));
  pump_for(30);
  if (replaced) EXPECT_FALSE(wrong);
  (void)r->unregister_event(second, EventType::Read);
  pump_for(5);
  close(second);
}

TEST_P(ReactorTest, FiveThousandSockets) {
  allow_many_files();
  std::vector<Pair> pairs(5000);
  if (pairs.back().b < 0) SKIP_TEST() << "not enough file descriptors";
  size_t got = 0;
  r->post([&] { // all in one round
    for (auto &p : pairs)
      ASSERT_TRUE(r->register_event(p.a, EventType::Read, [&](int fd) { got += drain(fd); }));
  });
  for (auto &p : pairs) put(p.b);
  EXPECT_TRUE(pump([&] { return got == 5000; }, 5000)) << got;
  for (auto &p : pairs) ASSERT_TRUE(r->unregister_event(p.a, EventType::Read));
  ASSERT_TRUE(r->poll(0));
}

// ─── The loop ────────────────────────────────────────────────────────────────

TEST_P(ReactorTest, PostsOfManyThreadsAllRunInOrderOfEachThread) {
  constexpr int kEach = 20'000;
  std::array<int, 4> next{};
  int ran = 0;
  {
    std::vector<std::jthread> threads;
    for (size_t t = 0; t < next.size(); ++t)
      threads.emplace_back([&, t] {
        for (int i = 0; i < kEach; ++i)
          r->post([&, t, i] {
            EXPECT_EQ(next[t], i);
            next[t] = i + 1;
            ++ran;
          });
      });
    EXPECT_TRUE(pump([&] { return ran == 4 * kEach; }, 20'000)) << ran;
  }
}

TEST_P(ReactorTest, PostWakesALoopThatWaitsForever) {
  for (int i = 0; i < 200; ++i) {
    bool ran = false;
    std::jthread t([&] { r->post([&] { ran = true; }); });
    while (!ran) ASSERT_TRUE(r->poll(-1));
  }
}

TEST_P(ReactorTest, NoPostIsMissedAtTheMomentOfFallingAsleep) {
  // Two reactors wake each other. A lost wake-up would leave both asleep.
  Dispatcher d(2, kind());
  d.set_busy_poll(GetParam().busy / 100);
  std::jthread t([&] { d.run(); });
  std::atomic<int> left{100'000};
  std::function<void(size_t)> hit = [&](size_t to) {
    if (left.fetch_sub(1) > 1) d.post_to(to, [&, to] { hit(1 - to); });
  };
  hit(0);
  const auto start = Clock::now();
  while (left > 0 && ms_since(start) < 60'000) std::this_thread::sleep_for(1ms);
  EXPECT_LE(left, 0);
  d.stop();
}

namespace {
struct Flag final : Reactor::Poller {
  std::atomic<bool> set{false};
  int looks = 0;
  int found = 0;
  int slept = 0;
  bool look() override {
    ++looks;
    if (!set) return false;
    ++found;
    return true;
  }
  void before_sleep() override { ++slept; }
};
} // namespace

TEST_P(ReactorTest, PollerIsAskedUntilItHasFoundSomethingOrTheReactorSleeps) {
  Flag a, b, c;
  for (Flag *f : {&a, &b, &c}) r->add_poller(f);
  ASSERT_TRUE(r->poll(0)); // does not sleep
  EXPECT_TRUE(a.looks > 0 && b.looks > 0 && c.looks > 0);
  EXPECT_EQ(a.slept + b.slept + c.slept, 0);
  b.set = true;
  ASSERT_TRUE(r->poll(0));
  EXPECT_EQ(b.found, 1);
  r->remove_poller(&a);
  const int looks_a = a.looks, looks_b = b.looks;
  ASSERT_TRUE(r->poll(2));
  EXPECT_EQ(a.looks, looks_a);
  EXPECT_EQ(b.looks, looks_b);
  EXPECT_EQ(c.slept, 1);
  const int looks_c = c.looks;
  ASSERT_TRUE(r->poll(1));
  EXPECT_EQ(c.looks, looks_c) << "it has been told that nobody will ask any more";
  EXPECT_EQ(a.slept + b.slept, 0);
}

TEST_P(ReactorTest, TimerSetBeforeSleepIsNotOverslept) {
  struct SetsTimer final : Reactor::Poller {
    Reactor *r = nullptr;
    bool fired = false;
    bool look() override { return false; }
    void before_sleep() override {
      ASSERT_TRUE(r->register_timer(5, [this](int) { fired = true; }));
    }
  } p;
  p.r = r.get();
  r->add_poller(&p);
  const auto start = Clock::now();
  EXPECT_TRUE(pump([&] { return p.fired || (r->poll(2000), p.fired); }));
  EXPECT_LT(ms_since(start), 1500);
}

// Whoever has much to do goes on after the others. That has to include the sockets and timers, not only other posts.
TEST_P(ReactorTest, LongWorkThatGoesOnLeavesRoomForTheRest) {
  int n = 0;
  int ended = 0;
  std::function<void()> work = [&] {
    ++n;
    const auto until = std::chrono::steady_clock::now() + 200us;
    while (std::chrono::steady_clock::now() < until) {}
    if (n < 100) r->post([&] { work(); });
    else ++ended;
  };
  for (int i = 0; i < 5; ++i) r->post([&] { work(); });
  ASSERT_TRUE(r->poll(0).has_value());
  EXPECT_EQ(n, 5) << "each once";
  while (ended < 5) ASSERT_TRUE(r->poll(0).has_value());
}

TEST_P(ReactorTest, PostFromACallbackRunsWithoutWaiting) {
  int depth = 0;
  std::function<void()> again = [&] {
    if (++depth < 1000) r->post(again);
  };
  r->post(again);
  const auto start = Clock::now();
  while (depth < 1000) ASSERT_TRUE(r->poll(1000));
  EXPECT_LT(ms_since(start), 900);
}

TEST_P(ReactorTest, StopEndsAWaitAndIsNotForgotten) {
  EXPECT_TRUE(r->is_running());
  auto start = Clock::now();
  std::jthread t([&] {
    std::this_thread::sleep_for(30ms);
    r->stop();
  });
  ASSERT_TRUE(r->poll(-1));
  EXPECT_FALSE(r->is_running());
  t.join();
  r->stop(); // before the wait
  start = Clock::now();
  ASSERT_TRUE(r->poll(2000));
  EXPECT_LT(ms_since(start), 1000);
}

TEST_P(ReactorTest, ExceptionOfACallbackLosesNoOtherEvent) {
  std::vector<Pair> pairs(20);
  int got = 0;
  for (auto &p : pairs) {
    put(p.b);
    ASSERT_TRUE(r->register_event(p.a, EventType::Read, [&](int fd) {
      drain(fd);
      if (++got % 5 == 0) throw std::runtime_error("callback");
    }));
  }
  int thrown = 0;
  for (int i = 0; i < 100 && got < 20; ++i) {
    try {
      ASSERT_TRUE(r->poll(5));
    } catch (const std::runtime_error &) {
      ++thrown;
    }
  }
  EXPECT_EQ(got, 20);
  EXPECT_EQ(thrown, 4);
  for (auto &p : pairs) (void)r->unregister_event(p.a, EventType::Read);
  (void)r->poll(0);
}

TEST_P(ReactorTest, PollInsideACallbackIsRefused) {
  bool refused = false;
  r->post([&] { refused = !r->poll(0); });
  ASSERT_TRUE(r->poll(0));
  EXPECT_TRUE(refused);
}

TEST_P(ReactorTest, SignalsHaveOneOwner) {
  int first = 0;
  int second = 0;
  EXPECT_EQ(r->register_signal(0, [](int) {}).error(), std::errc::invalid_argument);
  EXPECT_FALSE(r->register_signal(SIGKILL, [](int) {}));
  EXPECT_FALSE(r->register_signal(SIGKILL, [](int) {})) << "it does not remember the failure as success";
  ASSERT_TRUE(r->register_signal(SIGUSR1, [&](int) { ++first; }));
  ASSERT_TRUE(r->register_signal(SIGUSR1, [&](int) { ++second; })) << "replaces it";
  {
    const auto other = make_reactor(kind());
    EXPECT_EQ(other->register_signal(SIGUSR1, [](int) {}).error(), std::errc::device_or_resource_busy);
  }
  ASSERT_EQ(::kill(::getpid(), SIGUSR1), 0);
  EXPECT_TRUE(pump([&] { return second == 1; }));
  EXPECT_EQ(first, 0);
  EXPECT_TRUE(r->unregister_signal(SIGUSR1));
}

TEST_P(ReactorTest, WaitingForRoomEndsAfterATime) {
  Pair p;
  const std::string much(1 << 16, 'x');
  while (write(p.a, much.data(), much.size()) > 0) {}
  int ready = 0;
  int late = 0;
  ASSERT_TRUE(r->register_event(p.a, EventType::Write, [&](int) { ++ready; }));
  ASSERT_TRUE(r->register_write_timeout(p.a, 20, [&](int fd) { late += fd == p.a ? 1 : 100; }));
  EXPECT_TRUE(pump([&] { return late != 0; }));
  EXPECT_EQ(late, 1);
  drain(p.b);
  pump_for(20);
  EXPECT_EQ(ready, 0) << "nobody waits any more";
}

// What an own reactor has to have, and what comes with it.
TEST(ReactorInterface, LeavesOutWhatItCan) {
  struct Own final : Reactor {
    std::vector<int> delays;
    using Reactor::register_timer;
    Result<void> register_event(int, EventType, EventCallback) override { return {}; }
    Result<void> unregister_event(int, EventType) override { return {}; }
    Result<int> register_timer(int ms, EventCallback) override { return delays.push_back(ms), 1; }
    Result<void> unregister_timer(int) override { return {}; }
    Result<void> register_signal(int, EventCallback) override { return {}; }
    Result<void> unregister_signal(int) override { return {}; }
    Result<int> poll(int) override { return 0; }
    void stop() override {}
    bool is_running() const override { return false; }
    void post(PostCallback) override {}
    void set_busy_poll(std::chrono::nanoseconds) noexcept override {}
    void add_poller(Poller *) noexcept override {}
    void remove_poller(Poller *) noexcept override {}
  } own;
  Reactor &r = own;
  EXPECT_EQ(r.name(), "custom");
  EXPECT_EQ(r.run_leftovers(), 0U);
  uint64_t ticket = 5;
  EXPECT_TRUE(r.wait_event(0, EventType::Read, [](int) {}, ticket));
  EXPECT_EQ(ticket, 0U);
  EXPECT_FALSE(r.is_watching(0, EventType::Read, 0));
  EXPECT_TRUE(r.register_timer(1500us, [](int) {}));
  EXPECT_TRUE(r.register_timer(-5s, [](int) {}));
  EXPECT_TRUE(r.register_timer(std::chrono::nanoseconds::max(), [](int) {}));
  EXPECT_EQ(own.delays, (std::vector<int>{2, 0, std::numeric_limits<int>::max()}));
}

TEST_P(ReactorTest, SignalSentToTheProcess) {
  int got = 0;
  ASSERT_TRUE(r->register_signal(SIGUSR1, [&](int s) { got += s == SIGUSR1; }));
  for (int i = 1; i <= 3; ++i) {
    kill(getpid(), SIGUSR1);
    ASSERT_TRUE(pump([&] { return got == i; }));
  }
  const auto other = make_reactor();
  EXPECT_FALSE(other->register_signal(SIGUSR1, [](int) {})) << "one reactor per signal";
  ASSERT_TRUE(r->unregister_signal(SIGUSR1));
  EXPECT_TRUE(other->register_signal(SIGUSR1, [](int) {}));
}

TEST_P(ReactorTest, PostedWorkIsNotLostWhenTheReactorEnds) {
  int ran = 0;
  r->post([&] { ++ran; Reactor::current()->post([&] { ++ran; }); });
  r.reset();
  EXPECT_EQ(ran, 2);
}

// ─── Awaiters ────────────────────────────────────────────────────────────────

TEST_P(ReactorTest, EchoThroughAwaiters) {
  Pair p;
  constexpr size_t kBytes = 8U << 20; // far more than the socket buffer
  size_t received = 0;
  bool intact = true;
  bool written = false;
  auto reader = [](int fd, size_t &n, bool &ok) -> Task<void> {
    std::vector<unsigned char> buf(70'000);
    for (;;) {
      const IoResult r = co_await async_recv(fd, buf.data(), buf.size());
      if (r.value <= 0) break;
      for (ssize_t i = 0; i < r.value; ++i) ok &= buf[static_cast<size_t>(i)] == (n + static_cast<size_t>(i)) % 251;
      n += static_cast<size_t>(r.value);
    }
  }(p.a, received, intact);
  auto writer = [](int fd, bool &done) -> Task<void> {
    std::string all(kBytes, '\0');
    for (size_t i = 0; i < all.size(); ++i) all[i] = static_cast<char>(i % 251);
    done = co_await WriteAll{fd, all.data(), all.size()};
    ::shutdown(fd, SHUT_WR);
  }(p.b, written);
  (void)reader.resume();
  (void)writer.resume();
  EXPECT_TRUE(pump([&] { return reader.handle.done() && writer.handle.done(); }, 20'000));
  EXPECT_TRUE(written);
  EXPECT_TRUE(intact);
  EXPECT_EQ(received, kBytes);
}

Task<void> read_to_end(TcpStream s, size_t buffer, std::string &got, int &open) {
  std::vector<std::byte> buf(buffer);
  for (;;) {
    const auto n = co_await s.read(buf);
    if (!n || *n == 0) break;
    got.append(reinterpret_cast<const char *>(buf.data()), *n);
  }
  --open;
}

// A read that empties the socket lets the next one wait without asking. No byte and no end of
// stream may be missed, however the writes, the close and the loop's rounds fall together.
TEST_P(ReactorTest, StreamsMissNothing) {
  std::mt19937 g(5);
  for (int round = 0; round < 300; ++round) {
    int open = 0;
    std::vector<Pair> pairs(8);
    std::vector<std::string> got(8);
    std::vector<std::string> sent(8);
    std::vector<Task<void>> readers;
    for (size_t i = 0; i < pairs.size(); ++i) {
      ++open;
      readers.push_back(read_to_end(TcpStream(std::exchange(pairs[i].a, -1)), 1 + g() % 64, got[i], open));
      (void)readers.back().resume();
    }
    for (int k = 0; k < 60; ++k) {
      const size_t i = g() % pairs.size();
      if (pairs[i].b < 0) continue;
      if (const auto what = g() % 10; what < 6) {
        const std::string data(1 + g() % 100, static_cast<char>('a' + k % 26));
        put(pairs[i].b, data);
        sent[i] += data;
      } else if (what == 6) {
        put(pairs[i].b, "last"); // data and end in one event
        sent[i] += "last";
        pairs[i].close_b();
      } else {
        ASSERT_TRUE(r->poll(0));
      }
    }
    for (auto &p : pairs) p.close_b();
    ASSERT_TRUE(pump([&] { return open == 0; })) << "round " << round;
    ASSERT_EQ(got, sent);
  }
}

// What has come before the reactor's last round is there at once: a client that has rested sees that way whether the
// server has gone. Reads that are not waited for would not do for that.
TEST_P(ReactorTest, ReadsFindWhatHasComeMeanwhile) {
  for (const bool end : {false, true}) {
    Pair p;
    TcpStream s(std::exchange(p.a, -1));
    std::array<std::byte, 16> buf{};
    int before = 0;
    Task<void> t = [](TcpStream &stream, std::array<std::byte, 16> &b, int &n) -> Task<void> {
      while (true) {
        const auto got = co_await stream.read(b);
        if (!got || *got == 0) break;
        n += static_cast<int>(*got);
        if (n == 3) break;
      }
    }(s, buf, before);
    t.resume();
    for (int i = 0; i < 3; ++i) {
      put(p.b);
      ASSERT_TRUE(pump([&] { return before == i + 1; }));
    }
    EXPECT_TRUE(t.await_ready());
    if (end) p.close_b();
    else put(p.b);
    pump_for(5);
    auto now = s.read(buf);
    ASSERT_TRUE(now.await_ready()) << (end ? "the end" : "a byte");
    EXPECT_EQ(now.await_resume(), size_t{end ? 0U : 1U});
  }
}

// An fd that goes to another thread: this reactor is not even woken by it any more.
TEST_P(ReactorTest, ForgetsAnFd) {
  Pair p;
  uint64_t ticket = 0;
  r->forget(p.a); // of which it knows nothing
  r->forget(-1);
  int woken = 0;
  for (int round = 0; round < 8; ++round) {
    int reads = 0;
    ASSERT_TRUE(r->wait_event(p.a, EventType::Read, [&](int) { ++reads; }, ticket));
    if (round % 2 == 1) (void)r->unregister_event(p.a, EventType::Read); // it may still be watched
    r->forget(p.a);
    EXPECT_FALSE(r->is_watching(p.a, EventType::Read, ticket));
    put(p.b);
    const auto start = std::chrono::steady_clock::now();
    (void)r->poll(0); // whatever was on its way
    EXPECT_EQ(r->poll(20).value_or(-1), 0);
    if (std::chrono::steady_clock::now() - start < 15ms) ++woken;
    EXPECT_EQ(reads, 0);
    ASSERT_TRUE(r->wait_event(p.a, EventType::Read, [&](int) { ++reads; }, ticket)); // what is there is reported
    ASSERT_TRUE(pump([&] { return reads == 1; })) << round;
    EXPECT_EQ(drain(p.a), 1U);
  }
  EXPECT_LE(woken, 3); // a signal does it as well
}

// A reader that relies on its ticket must be told of data also after the other side was used.
TEST_P(ReactorTest, WaitingToWriteDoesNotEndTheWatchForReading) {
  Pair p;
  uint64_t ticket = 0;
  for (int round = 0; round < 50; ++round) {
    int reads = 0;
    const auto on_read = [&](int fd) {
      ++reads;
      (void)r->unregister_event(fd, EventType::Read);
    };
    ASSERT_TRUE(r->wait_event(p.a, EventType::Read, on_read, ticket));
    put(p.b);
    ASSERT_TRUE(pump([&] { return reads == 1; })) << round;
    const bool watched = r->is_watching(p.a, EventType::Read, ticket);
    EXPECT_EQ(drain(p.a), 1U); // empty now

    int writes = 0;
    ASSERT_TRUE(r->register_event(p.a, EventType::Write, [&](int fd) {
      ++writes;
      (void)r->unregister_event(fd, EventType::Write);
    }));
    if (round % 2 == 0) {
      ASSERT_TRUE(pump([&] { return writes == 1; })) << round;
    }

    // As StreamIo does: wait without a look at the socket if it is still watched.
    if (!watched || !r->is_watching(p.a, EventType::Read, ticket)) EXPECT_EQ(drain(p.a), 0U);
    ASSERT_TRUE(r->wait_event(p.a, EventType::Read, on_read, ticket));
    put(p.b);
    ASSERT_TRUE(pump([&] { return reads == 2; }, 500)) << round;
    EXPECT_EQ(drain(p.a), 1U);
    ASSERT_TRUE(pump([&] { return writes == 1; })) << round;
  }
}

// As WebSocket connections do: the callback stays, and one read that did not fill its buffer is enough while the
// fd is watched. The end must not get lost, also if it comes together with the last bytes.
TEST_P(ReactorTest, OneShortReadIsEnoughWhileWatched) {
  size_t skipped = 0;
  for (int round = 0; round < 60; ++round) {
    Pair p;
    uint64_t ticket = 0;
    size_t got = 0;
    bool end = false;
    ASSERT_TRUE(r->wait_event(p.a, EventType::Read, [&](int fd) {
      while (true) {
        const bool watched = r->is_watching(fd, EventType::Read, ticket);
        std::array<char, 64> buf{};
        const ssize_t n = ::recv(fd, buf.data(), buf.size(), MSG_DONTWAIT);
        if (n < 0) return;
        if (n == 0) {
          end = true;
          (void)r->unregister_event(fd, EventType::Read);
          return;
        }
        got += static_cast<size_t>(n);
        if (watched && static_cast<size_t>(n) < buf.size()) {
          ++skipped;
          return;
        }
      }
    }, ticket));
    size_t sent = 0;
    for (int i = 0; i < 5; ++i) {
      put(p.b);
      ++sent;
      if (i % 2 == round % 2) (void)r->poll(0);
      ASSERT_TRUE(pump([&] { return got == sent; })) << "round " << round << ", byte " << i;
    }
    put(p.b, "last");
    if (round % 3 == 0) (void)r->poll(0); // the bytes alone, then the end
    p.close_b();
    ASSERT_TRUE(pump([&] { return end; }, 500)) << "round " << round;
    EXPECT_EQ(got, sent + 4);
  }
  EXPECT_GT(skipped, 60U); // else this tests nothing
}

// And as streams do: one wait after the other, without a read that must fail before each.
TEST_P(ReactorTest, StreamsDoNotMissTheEnd) {
  for (int round = 0; round < 40; ++round) {
    Pair p;
    TcpStream s(std::exchange(p.a, -1));
    size_t got = 0;
    bool end = false;
    auto reader = [](TcpStream &from, size_t &bytes, bool &over) -> Task<void> {
      std::array<std::byte, 64> buf{};
      while (true) {
        const auto n = co_await from.read(buf);
        if (!n || *n == 0) break;
        bytes += *n;
      }
      over = true;
    }(s, got, end);
    (void)reader.resume();
    for (int i = 0; i < 4; ++i) {
      put(p.b, "abc");
      ASSERT_TRUE(pump([&] { return got == 3U * (static_cast<size_t>(i) + 1); })) << "round " << round;
    }
    put(p.b, "last");
    if (round % 2 == 0) (void)r->poll(0);
    p.close_b();
    ASSERT_TRUE(pump([&] { return end; }, 500)) << "round " << round;
    EXPECT_EQ(got, 16U);
  }
}

Task<Result<size_t>> as_task(TcpStream &s, std::span<std::byte> buf) { return s.read(buf); }

TEST_P(ReactorTest, StreamReadConvertsToATask) {
  Pair p;
  put(p.b, "abc");
  TcpStream s(std::exchange(p.a, -1));
  std::array<std::byte, 8> buf{};
  auto t = as_task(s, buf);
  (void)t.resume();
  ASSERT_TRUE(pump([&] { return t.handle.done(); }));
  EXPECT_EQ(t.await_resume().value(), 3U);
}

// A loop may be continued by another thread: a server that listens a second time does that.
TEST_P(ReactorTest, AnotherThreadCanTakeOver) {
  Pair p;
  size_t got = 0;
  int timers = 0;
  ASSERT_TRUE(r->register_event(p.a, EventType::Read, [&](int fd) { got += drain(fd); }));
  for (int i = 0; i < 4; ++i) {
    ASSERT_TRUE(r->register_timer(1, [&](int) { ++timers; }));
    std::thread([&] {
      Reactor::set_current(r.get());
      put(p.b, std::to_string(i));
      EXPECT_TRUE(pump([&] { return got == static_cast<size_t>(i) + 1 && timers == i + 1; }));
      Reactor::set_current(nullptr);
    }).join();
  }
}

TEST_P(ReactorTest, AwaiterReportsABadFd) {
  Pair p;
  const int fd = p.a;
  p.close_a();
  int error = 0;
  auto t = [](int f, int &e) -> Task<void> {
    char c = 0;
    const ssize_t n = co_await AsyncRead{f, &c, 1};
    e = n < 0 ? errno : 0;
  }(fd, error);
  (void)t.resume();
  EXPECT_TRUE(pump([&] { return t.handle.done(); }));
  EXPECT_EQ(error, EBADF);
}

// The three that wait first, and then do it.
TEST_P(ReactorTest, WaitThenDo) {
  const int listener = ::socket(AF_INET, SOCK_STREAM, 0);
  sockaddr_in a{};
  a.sin_family = AF_INET;
  a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  socklen_t n = sizeof(a);
  ASSERT_EQ(::bind(listener, reinterpret_cast<sockaddr *>(&a), n), 0);
  ASSERT_EQ(::listen(listener, 4), 0);
  ::getsockname(listener, reinterpret_cast<sockaddr *>(&a), &n);
  ::fcntl(listener, F_SETFL, O_NONBLOCK);
  std::string got;
  auto t = [](int from, std::string &out) -> Task<void> {
    const int fd = co_await AsyncAccept{from};
    EXPECT_GE(fd, 0);
    EXPECT_EQ((co_await AsyncWrite{fd, "hello", 5}), 5);
    char c = 0;
    while (co_await AsyncRead{fd, &c, 1} == 1) out += c;
    ::close(fd);
  }(listener, got);
  (void)t.resume();
  EXPECT_FALSE(t.handle.done());
  const int client = ::socket(AF_INET, SOCK_STREAM, 0);
  ASSERT_EQ(::connect(client, reinterpret_cast<sockaddr *>(&a), n), 0);
  EXPECT_FALSE(pump([&] { return t.handle.done(); }, 20));
  std::array<char, 5> hello{};
  EXPECT_EQ(::recv(client, hello.data(), 5, MSG_WAITALL), 5);
  EXPECT_EQ(std::string_view(hello.data(), 5), "hello");
  put(client, "bye");
  ::shutdown(client, SHUT_WR);
  EXPECT_TRUE(pump([&] { return t.handle.done(); }));
  EXPECT_EQ(got, "bye");
  ::close(client);
  ::close(listener);
}

TEST_P(ReactorTest, BusyConnectionDoesNotStarveATimer) {
  Pair p;
  bool stop = false;
  long rounds = 0;
  auto t = [](int a, int b, bool &end, long &n) -> Task<void> {
    char c = 'x';
    while (!end) { // never has to wait
      (void)co_await async_send(b, &c, 1);
      (void)co_await async_recv(a, &c, 1);
      ++n;
    }
  }(p.a, p.b, stop, rounds);
  ASSERT_TRUE(r->register_timer(20, [&](int) { stop = true; }));
  r->post([&] { (void)t.resume(); });
  EXPECT_TRUE(pump([&] { return t.handle.done(); }, 5000));
  EXPECT_GT(rounds, 100);
}

// Whoever yields in a loop lets a socket and a timer have their turn every time, not only now and then.
TEST_P(ReactorTest, YieldLetsSocketsAndTimersIn) {
  Pair p;
  bool stop = false;
  long turns = 0;
  long most = 0; // turns between a byte that has been sent and its arrival
  long sent_at = 0;
  auto computes = [](bool &end, long &n) -> Task<void> {
    for (; !end; ++n) co_await yield();
  }(stop, turns);
  int rounds = 0;
  auto talks = [](Pair &s, bool &end, long &n, long &at, long &worst, int &done) -> Task<void> {
    char c = 'x';
    for (; done < 100; ++done) {
      at = n;
      const ssize_t ok = ::send(s.b, &c, 1, 0);
      if (ok != 1 || (co_await async_recv(s.a, &c, 1)).value != 1) break;
      worst = std::max(worst, n - at);
      co_await yield();
    }
    co_await sleep(1ms); // comes, though the other one never rests
    end = true;
  }(p, stop, turns, sent_at, most, rounds);
  r->post([&] {
    (void)computes.resume();
    (void)talks.resume();
  });
  EXPECT_TRUE(pump([&] { return computes.handle.done() && talks.handle.done(); }, 5000));
  EXPECT_EQ(rounds, 100);
  EXPECT_LE(most, 3);
}

TEST_P(ReactorTest, YieldInTurnAndCancelled) {
  std::string order;
  const auto says = [](std::string &out, char c, int times) -> Task<void> {
    for (int i = 0; i < times; ++i) {
      out += c;
      co_await yield();
    }
  };
  std::vector<std::optional<Task<void>>> tasks;
  for (const char c : {'a', 'b', 'c', 'd'}) tasks.emplace_back(says(order, c, 3));
  r->post([&] {
    for (auto &t : tasks) (void)t->resume();
    tasks[0].reset(); // the first, one in the middle and the last of those that wait
    tasks[2].reset();
    tasks[3].reset();
  });
  EXPECT_TRUE(pump([&] { return tasks[1]->handle.done(); }));
  EXPECT_EQ(order, "abcdbb");

  tasks.clear();
  order.clear();
  for (const char c : {'a', 'b', 'c'}) tasks.emplace_back(says(order, c, 2));
  r->post([&] {
    for (auto &t : tasks) (void)t->resume();
  });
  EXPECT_TRUE(pump([&] { return tasks[2]->handle.done(); }));
  EXPECT_EQ(order, "abcabc");

  // Those that still wait when the reactor ends do not touch it.
  tasks.clear();
  tasks.emplace_back(says(order, 'x', 1'000'000));
  r->post([&] { (void)tasks[0]->resume(); });
  EXPECT_TRUE(pump([&] { return order.size() > 10; }));
  tasks.clear();
}

// ─── Everything at once ──────────────────────────────────────────────────────

TEST_P(ReactorTest, RandomOperationsAgainstAModel) {
  allow_many_files();
  const auto seed = std::random_device{}();
  SCOPED_TRACE(testing::Message() << "seed " << seed);
  std::mt19937 g(seed);
  struct Conn {
    std::unique_ptr<Pair> p;
    size_t sent = 0;
    size_t got = 0;
    bool reading = false;
  };
  std::vector<Conn> conns(200);
  const auto listen = [&](Conn &c) {
    c.reading = true;
    ASSERT_TRUE(r->register_event(c.p->a, EventType::Read, [&](int fd) {
      ASSERT_TRUE(c.reading);
      ASSERT_EQ(fd, c.p->a);
      c.got += drain(fd);
      const auto k = g() % 4;
      if (k == 0) { // one-shot, as an awaiter does
        c.reading = false;
        (void)r->unregister_event(fd, EventType::Read);
      }
    }));
  };
  int timers = 0;
  int timers_due = 0;
  for (int step = 0; step < 30'000; ++step) {
    Conn &c = conns[g() % conns.size()];
    switch (g() % 8) {
    case 0: // close and open again
      if (c.p) {
        (void)r->unregister_event(c.p->a, EventType::Read);
        if (g() % 2 != 0) (void)r->poll(0);
      }
      c = Conn{};
      c.p = std::make_unique<Pair>();
      ASSERT_GE(c.p->b, 0);
      break;
    case 1:
    case 2:
      if (c.p && !c.reading) listen(c);
      break;
    case 3:
      if (c.p && c.reading) {
        c.reading = false;
        (void)r->unregister_event(c.p->a, EventType::Read);
      }
      break;
    case 4:
    case 5:
    case 6:
      if (c.p && write(c.p->b, "x", 1) == 1) ++c.sent;
      break;
    default:
      ++timers_due;
      ASSERT_TRUE(r->register_timer(static_cast<int>(g() % 20), [&](int) { ++timers; }));
      ASSERT_TRUE(r->poll(0));
    }
  }
  for (auto &c : conns)
    if (c.p && !c.reading) listen(c);
  const auto all = [&] {
    for (auto &c : conns) {
      if (!c.p) continue;
      if (!c.reading) listen(c);
      if (c.got != c.sent) return false;
    }
    return timers == timers_due;
  };
  EXPECT_TRUE(pump(all, 5000));
  for (auto &c : conns)
    if (c.p) (void)r->unregister_event(c.p->a, EventType::Read);
  (void)r->poll(0);
}

// ─── Dispatcher ──────────────────────────────────────────────────────────────

TEST_P(ReactorTest, DispatcherStoppedBeforeItRunsReturns) {
  Dispatcher d(2, kind());
  d.set_busy_poll(GetParam().busy);
  d.stop();
  d.run(); // must not hang
}

TEST_P(ReactorTest, DispatcherRunsWorkOnAllThreadsAndEndsAtOnce) {
  Dispatcher d(4, kind());
  d.set_busy_poll(GetParam().busy);
  std::jthread t([&] { d.run(); });
  std::atomic<int> ran{0};
  for (int i = 0; i < 40'000; ++i) d.post([&] { ran.fetch_add(1, std::memory_order_relaxed); });
  const auto start = Clock::now();
  while (ran < 40'000 && ms_since(start) < 20'000) std::this_thread::sleep_for(1ms);
  EXPECT_EQ(ran, 40'000);
  d.stop();
  t.join();
}

TEST_P(ReactorTest, IdleDispatcherSleeps) {
  Dispatcher d(4, kind());
  d.set_busy_poll(GetParam().busy);
  std::jthread t([&] { d.run(); });
  std::this_thread::sleep_for(20ms);
  const double cpu = cpu_ms();
  std::this_thread::sleep_for(300ms);
  EXPECT_LT(cpu_ms() - cpu, 60);
  d.stop();
}

} // namespace
