/**
 * @file shm_byte_channel_test.cpp
 * @brief SHMSender and SHMReceiver: every length, every place in the ring, processes that are killed.
 */

#include "test.hpp"

#include "reactor_kinds.hpp"

#include <qbuem/core/awaiters.hpp>
#include <qbuem/core/dispatcher.hpp>
#include <qbuem/pipeline/static_pipeline.hpp>
#include <qbuem/shm/shm_bus.hpp>
#include <qbuem/shm/shm_byte_channel.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstring>
#include <deque>
#include <optional>
#include <random>
#include <string>
#include <sys/wait.h>
#include <thread>
#include <vector>

using namespace qbuem;
using namespace qbuem::shm;
using namespace std::chrono_literals;

namespace {

struct Name {
  std::string s = "qy" + std::to_string(::getpid()) + "." + std::to_string(++count);
  ~Name() { (void)SHMSender::unlink(s); }
  operator std::string_view() const { return s; } // NOLINT
  static inline int count = 0;
};
SHMSender::Ptr sender(const Name &n, size_t capacity) {
  auto r = SHMSender::create(n, capacity);
  EXPECT_TRUE(r) << r.error().message();
  return r ? std::move(*r) : nullptr;
}
SHMReceiver::Ptr receiver(const Name &n) {
  auto r = SHMReceiver::open(n);
  EXPECT_TRUE(r) << r.error().message();
  return r ? std::move(*r) : nullptr;
}
template <typename Pred>
bool eventually(Pred p) {
  for (const auto end = std::chrono::steady_clock::now() + 20s; std::chrono::steady_clock::now() < end;) {
    if (p()) return true;
    std::this_thread::sleep_for(200us);
  }
  return p();
}
/// A message that tells whether it is whole: its number, and then bytes that follow from it.
std::string text(uint32_t n, size_t size) {
  std::string s(std::max<size_t>(size, 4), '\0');
  std::memcpy(s.data(), &n, 4);
  for (size_t i = 4; i < s.size(); ++i) s[i] = static_cast<char>(n * 31 + i * 7);
  return s;
}
uint32_t number(std::string_view s) {
  uint32_t n = 0;
  if (s.size() >= 4) std::memcpy(&n, s.data(), 4);
  return n;
}
bool good(std::string_view s) { return s.size() >= 4 && s == text(number(s), s.size()); }
size_t some_size(uint32_t n, size_t most) { return 4 + n * 2654435761U % (most - 3); }

struct Loop {
  Dispatcher d;
  std::jthread t;
  explicit Loop(ReactorKind kind = ReactorKind::Default) : d(2, kind), t([this] { d.run(); }) {}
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

} // namespace

TEST(SHMBytes, AgainstAQueue) {
  for (const size_t capacity : {64, 128, 1024, 5000}) {
    const Name name;
    auto out = sender(name, capacity);
    auto in = receiver(name);
    std::deque<std::string> model;
    std::mt19937 random(static_cast<uint32_t>(capacity));
    size_t refused = 0;
    for (int i = 0; i < 20000; ++i) {
      if (random() % 2 == 0) {
        std::string s(random() % (out->max_size() + 1), '\0');
        for (char &c : s) c = static_cast<char>(random());
        if (out->try_send(s)) model.push_back(s);
        else ++refused;
      } else {
        const auto m = in->try_recv();
        ASSERT_EQ(m.has_value(), !model.empty());
        if (!m) continue;
        ASSERT_EQ(m->text(), model.front());
        ASSERT_EQ(reinterpret_cast<uintptr_t>(m->bytes().data()) % 8, 0U);
        model.pop_front();
      }
    }
    EXPECT_GT(refused, 100U);
  }
}

TEST(SHMBytes, EveryLengthFitsIfItIsEmpty) {
  const Name name;
  auto out = sender(name, 256);
  auto in = receiver(name);
  EXPECT_EQ(out->max_size(), 112U);
  for (size_t before = 0; before < 40; ++before)
    for (size_t n = 0; n <= out->max_size(); ++n) {
      ASSERT_TRUE(out->try_send(std::string(before, 'x')));
      EXPECT_EQ(in->try_recv()->size(), before);
      ASSERT_TRUE(out->try_send(std::string(n, 'y'))) << before << ' ' << n;
      EXPECT_EQ(in->try_recv()->text(), std::string(n, 'y'));
      EXPECT_FALSE(in->try_recv());
    }
  EXPECT_FALSE(out->try_send(std::string(out->max_size() + 1, 'z')));
}

TEST(SHMBytes, PreparedAndNotSent) {
  const Name name;
  auto out = sender(name, 256);
  auto in = receiver(name);
  auto room = out->prepare(100);
  ASSERT_TRUE(room);
  std::ranges::fill(*room, std::byte{1});
  EXPECT_FALSE(in->try_recv());
  room = out->prepare(50);
  ASSERT_TRUE(room);
  std::ranges::fill(*room, std::byte{2});
  out->commit(3); // less than there was room for
  const auto m = in->try_recv();
  ASSERT_TRUE(m);
  EXPECT_EQ(m->text(), "\2\2\2");
}

TEST(SHMBytes, OneOfEach) {
  const Name name;
  EXPECT_EQ(SHMReceiver::open(name).error(), std::errc::no_such_file_or_directory);
  auto out = sender(name, 1024);
  auto in = receiver(name);
  EXPECT_EQ(SHMSender::create(name, 1024).error(), std::errc::address_in_use);
  EXPECT_EQ(SHMReceiver::open(name).error(), std::errc::address_in_use);
  ASSERT_TRUE(out->try_send("one"));
  ASSERT_TRUE(out->try_send("two"));
  out->close();
  EXPECT_FALSE(out->try_send("no"));
  { EXPECT_EQ(in->try_recv()->text(), "one"); }
  out.reset();
  in.reset();
  out = sender(name, 64); // goes on
  in = receiver(name);
  ASSERT_TRUE(out->try_send("three"));
  { EXPECT_EQ(in->try_recv()->text(), "two"); }
  { EXPECT_EQ(in->try_recv()->text(), "three"); }
  EXPECT_FALSE(SHMSender::create(name, 0));
}

class SHMBytesWaiting : public ::testing::TestWithParam<NamedReactor> {};
INSTANTIATE_TEST_SUITE_P(Reactors, SHMBytesWaiting, ::testing::ValuesIn(kinds()), [](const auto &i) { return i.param.first; });

TEST_P(SHMBytesWaiting, BothSidesWait) {
  const Name name;
  auto out = sender(name, 512);
  auto in = receiver(name);
  std::atomic<uint32_t> last{0};
  std::atomic<int> bad{0};
  std::atomic<int> done{0};
  constexpr uint32_t kN = 20000;
  Loop loop(GetParam().second);
  loop.d.spawn_on(0, [](SHMSender &s, std::atomic<int> &b, std::atomic<int> &d) -> Task<void> {
    for (uint32_t n = 1; n <= kN; ++n) {
      const std::string t = text(n, some_size(n, s.max_size()));
      if (!co_await s.send(t)) ++b;
      if (n % 1000 == 0) co_await AsyncSleep(2); // so that the other one sleeps
    }
    const std::string longer(s.max_size() + 1, 'x');
    const auto r = co_await s.send(longer);
    if (r || r.error() != std::errc::message_size) ++b;
    s.close();
    if (co_await s.send("closed")) ++b;
    ++d;
  }(*out, bad, done));
  loop.d.spawn_on(1, [](SHMReceiver &r, std::atomic<uint32_t> &l, std::atomic<int> &b, std::atomic<int> &d) -> Task<void> {
    while (auto m = co_await r.recv()) {
      if (!good(m->text()) || number(m->text()) != l + 1) ++b;
      if (++l % 1500 == 0) co_await AsyncSleep(2); // so that the sender sleeps
    }
    ++d;
  }(*in, last, bad, done));
  EXPECT_TRUE(eventually([&] { return done == 2; }));
  EXPECT_EQ(last, kN);
  EXPECT_EQ(bad, 0);
}

TEST_P(SHMBytesWaiting, Stop) {
  const Name name;
  auto out = sender(name, 64);
  auto in = receiver(name);
  std::atomic<int> done{0};
  Loop loop(GetParam().second);
  loop.d.spawn_on(0, [](SHMReceiver &r, std::atomic<int> &d) -> Task<void> {
    if (!co_await r.recv()) ++d;
  }(*in, done));
  std::this_thread::sleep_for(5ms);
  in->stop();
  EXPECT_TRUE(eventually([&] { return done == 1; }));
  while (out->try_send("full")) {}
  loop.d.spawn_on(0, [](SHMSender &s, std::atomic<int> &d) -> Task<void> {
    if (!co_await s.send("more")) ++d;
  }(*out, done));
  std::this_thread::sleep_for(5ms);
  out->stop();
  EXPECT_TRUE(eventually([&] { return done == 2; }));
}

TEST_P(SHMBytesWaiting, Pipelines) {
  const Name name;
  const Name result;
  auto out = sender(name, 1024);
  (void)sender(result, 256);
  auto in = receiver(result);
  std::atomic<bool> done{false};
  Loop loop(GetParam().second);
  auto pipeline = PipelineBuilder<std::string, std::string>{}
                      .with_source(SHMBytesSource(name))
                      .add([](std::string s) { return s + "!"; })
                      .with_sink(SHMBytesSink(result, 256))
                      .build();
  ASSERT_TRUE(pipeline.start(loop.d));
  std::jthread put([&] {
    for (int i = 0; i < 2000; ++i)
      while (!out->try_send(std::string(static_cast<size_t>(i % 90), 'a'))) std::this_thread::yield();
    out->close();
  });
  for (int i = 0; i < 2000; ++i) {
    std::optional<SHMReceiver::Message> m;
    ASSERT_TRUE(eventually([&] { return (m = in->try_recv()).has_value(); }));
    ASSERT_EQ(m->text(), std::string(static_cast<size_t>(i % 90), 'a') + "!");
    if (i % 500 == 0) std::this_thread::sleep_for(3ms); // the sink has to wait
  }
  loop.d.spawn([](auto &p, std::atomic<bool> &d) -> Task<void> {
    co_await p.drain();
    d = true;
  }(pipeline, done));
  EXPECT_TRUE(eventually([&] { return done.load(); }));
}

TEST(SHMBytesProcesses, SendersThatAreKilled) {
  const Name name;
  (void)sender(name, 4096);
  auto in = receiver(name);
  uint32_t last = 0;
  for (int round = 0; round < 40; ++round) {
    const pid_t p = in_child([&] {
      auto out = SHMSender::create(name, 4096);
      if (!out) ::_exit(3);
      for (uint32_t n = 1;; ++n) (void)(*out)->try_send(text(n, some_size(n, (*out)->max_size())));
    });
    const auto until = std::chrono::steady_clock::now() + std::chrono::microseconds(2000 + round * 137);
    last = 0;
    const auto take_all = [&] {
      for (;;) {
        const auto m = in->try_recv();
        if (!m) break;
        ASSERT_TRUE(good(m->text()));
        ASSERT_GT(number(m->text()), last);
        last = number(m->text());
      }
    };
    while (std::chrono::steady_clock::now() < until) take_all();
    ::kill(p, SIGKILL);
    EXPECT_EQ(exit_code(p), 1000 + SIGKILL);
    take_all();
    auto out = sender(name, 4096);
    ASSERT_TRUE(out);
    ASSERT_TRUE(out->try_send(text(~0U, 100)));
    take_all();
    EXPECT_EQ(last, ~0U);
  }
}

// Between the two words that say who it is. The name could never be used again otherwise.
TEST(SHMBytesProcesses, KilledWhileItComesOrGoes) {
  for (const bool here : {true, false}) { // the same namespace, or another
    const Name name;
    (void)sender(name, 256);
    const pid_t p = in_child([&] {
      auto seg = std::move(*SHMSegment::open(name));
      auto &u = static_cast<SHMBytesHeader *>(seg.base())->sender;
      auto me = shm::detail::this_process();
      if (!here) me.who ^= uint64_t{1} << shm::detail::kPidBits;
      u.who = me.who;
      ::raise(SIGKILL);
    });
    EXPECT_EQ(exit_code(p), 1000 + SIGKILL);
    EXPECT_EQ(SHMSender::create(name, 256).has_value(), here);
  }
  const Name name;
  auto out = sender(name, 256);
  auto seg = std::move(*SHMSegment::open(name));
  static_cast<SHMBytesHeader *>(seg.base())->sender.where = 0; // as it is for a moment, though we run
  EXPECT_EQ(SHMSender::create(name, 256).error(), std::errc::address_in_use);
}

TEST(SHMBytesProcesses, ReceiversThatAreKilled) {
  const Name name;
  auto out = sender(name, 4096);
  uint32_t n = 0;
  uint32_t last = 0;
  for (int round = 0; round < 40; ++round) {
    const pid_t p = in_child([&] {
      auto in = SHMReceiver::open(name);
      if (!in) ::_exit(3);
      for (;;)
        if (const auto m = (*in)->try_recv(); m && !good(m->text())) ::_exit(4);
    });
    const auto until = std::chrono::steady_clock::now() + std::chrono::microseconds(2000 + round * 137);
    while (std::chrono::steady_clock::now() < until)
      if (out->try_send(text(n + 1, some_size(n + 1, out->max_size())))) ++n;
    ::kill(p, SIGKILL);
    EXPECT_EQ(exit_code(p), 1000 + SIGKILL);
    auto in = receiver(name);
    ASSERT_TRUE(in);
    // What it had not finished is still there, whole and in order.
    std::optional<uint32_t> before;
    for (;;) {
      const auto m = in->try_recv();
      if (!m) break;
      ASSERT_TRUE(good(m->text()));
      const uint32_t now = number(m->text());
      ASSERT_TRUE(before ? now == *before + 1 : now > last);
      before = now;
    }
    EXPECT_EQ(before.value_or(n), n);
    last = n;
  }
}

TEST(SHMBytes, ForgedMemory) {
  const Name name;
  auto out = sender(name, 256);
  auto seg = std::move(*SHMSegment::open(name));
  auto &h = *static_cast<SHMBytesHeader *>(seg.base());
  for (const uint64_t capacity : {0ULL, 32ULL, 100ULL, 1ULL << 30U, 1ULL << 63U, ~0ULL}) {
    h.capacity = capacity;
    EXPECT_FALSE(SHMReceiver::open(name)) << capacity;
  }
  h.capacity = 256;
  std::mt19937_64 random(1);
  for (int i = 0; i < 2000; ++i) {
    // Anything in the words and positions: whatever is received must lie in the memory.
    h.head = random() >> random() % 64;
    h.tail = random() >> random() % 64;
    auto *first = reinterpret_cast<uint64_t *>(static_cast<std::byte *>(seg.base()) + shm::detail::ByteRing::kRing);
    for (int k = 0; k < 32; ++k) first[k] = random() % 4 == 0 ? ~0ULL : random() >> random() % 64;
    auto in = receiver(name);
    size_t sum = 0;
    for (int k = 0; k < 20; ++k)
      if (const auto m = in->try_recv())
        for (const std::byte b : m->bytes()) sum += static_cast<size_t>(b); // ASan would tell
    EXPECT_LT(sum, size_t{1} << 20U);
  }
}
