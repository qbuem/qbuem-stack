/**
 * @file msg_link_test.cpp
 * @brief Modules of other processes: over TCP, a Unix socket and shared memory. Versions, too much, lost connections, damaged frames.
 */

#include "msg_link_test.hpp"

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#include <atomic>
#include <chrono>
#include <csignal>
#include <filesystem>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <sys/wait.h>
#include <thread>
#include <vector>

using namespace link_test;

namespace calc {
struct Sum {
  int64_t value = 0;
  std::string text;
};
struct Add {
  using Answer = Sum;
  int64_t a = 0, b = 0;
  std::string text;
};
struct Slow {
  using Answer = int32_t;
  int32_t ms = 0;
};
struct Clear {
  using Answer = void;
};
struct Fail {
  using Answer = int32_t;
};
struct Keep {
  using Answer = int32_t;
};
struct Note {
  int64_t n = 0;
};
struct Bulk {
  using Answer = uint64_t;
  std::vector<uint8_t> bytes;
};
using Api = Protocol<Add, Slow, Clear, Fail, Keep, Note, Bulk>;
} // namespace calc

namespace {

uint64_t sum_of(const std::vector<uint8_t> &v) {
  uint64_t s = v.size();
  for (const uint8_t b : v) s = s * 31 + b;
  return s;
}

struct Calc {
  static Result<calc::Sum> on(calc::Add &m) { return calc::Sum{m.a + m.b, m.text + "!"}; }
  static Task<int32_t> on(calc::Slow &m) {
    co_await sleep(m.ms);
    co_return m.ms;
  }
  Result<void> on(calc::Clear & /*m*/) {
    notes.clear();
    return {};
  }
  static Result<int32_t> on(calc::Fail & /*m*/) { return unexpected(std::make_error_code(std::errc::permission_denied)); }
  void on(calc::Keep & /*m*/, Reply<int32_t> r) {
    kept.push_back(std::move(r));
    ++has_kept;
  }
  void on(calc::Note &m) {
    notes.push_back(m.n);
    ++noted;
  }
  static uint64_t on(calc::Bulk &m) { return sum_of(m.bytes); }

  std::vector<int64_t> notes;
  std::vector<Reply<int32_t>> kept;
  std::atomic<int> noted{0}, has_kept{0};
};

template <typename Api = calc::Api, typename Module = Calc>
using Server = ServerOf<Api, Module>;
template <typename Api = calc::Api>
using Client = ClientOf<Api>;

class MsgLink : public testing::TestWithParam<std::string> {
protected:
  std::string where = place(GetParam(), a_name());
};

} // namespace

INSTANTIATE_TEST_SUITE_P(Kinds, MsgLink, testing::ValuesIn(link_kinds()));

TEST_P(MsgLink, LikeInOneProcess) {
  Server<> s(where);
  Client<> c(s.address);
  ASSERT_TRUE(c.ready());
  c.loop.run([&]() -> Task<void> {
    const auto a = co_await c.to.ask(calc::Add{1, 2, "text"}, 10s);
    EXPECT_TRUE(a && a->value == 3 && a->text == "text!");
    const auto b = co_await c.to.ask(calc::Slow{3}, 10s);
    EXPECT_TRUE(b && *b == 3);
    EXPECT_TRUE(is(co_await c.to.ask(calc::Fail{}, 10s), std::errc::permission_denied));
    EXPECT_TRUE(c.to.tell(calc::Note{1}));
    EXPECT_TRUE(co_await c.to.ask(calc::Clear{}, 10s));
    EXPECT_TRUE(c.to.tell(calc::Note{2}));
    EXPECT_TRUE(is(co_await c.to.ask(calc::Slow{200}, 5ms), std::errc::timed_out));
  });
  const auto a = c.to.ask_blocking(calc::Add{5, 6, {}}, 10s); // any thread
  EXPECT_TRUE(a && a->value == 11);
  s.loop.run([&]() -> Task<void> {
    EXPECT_EQ(s.module.notes, std::vector<int64_t>{2});
    co_return;
  });
}

TEST_P(MsgLink, InOrderAndEachOnce) {
  Server<> s(where);
  Client<> c(s.address);
  ASSERT_TRUE(c.ready());
  constexpr int64_t kAll = 20000; // many more than there is room for
  c.loop.run([&]() -> Task<void> {
    for (int64_t i = 0; i < kAll; ++i) {
      const auto r = co_await c.to.send(calc::Note{i}, 20s);
      if (!r) {
        ADD_FAILURE() << i << ": " << r.error().message();
        co_return;
      }
    }
    EXPECT_TRUE(co_await c.to.ask(calc::Slow{0}, 20s));
  });
  s.end();
  ASSERT_EQ(s.module.notes.size(), static_cast<size_t>(kAll));
  EXPECT_TRUE(std::ranges::is_sorted(s.module.notes));
}

TEST_P(MsgLink, LargeOnesAmongSmallOnes) {
  Server<> s(where);
  Client<> c(s.address);
  ASSERT_TRUE(c.ready());
  const size_t largest = GetParam() == "shm" ? 500'000 : 9'000'000;
  c.loop.run([&]() -> Task<void> {
    TaskGroup all;
    const auto one = [](Address<calc::Api> to, size_t size) -> Task<Result<void>> {
      std::vector<uint8_t> bytes(size);
      for (size_t i = 0; i < size; ++i) bytes[i] = static_cast<uint8_t>(i * 7 + size);
      const uint64_t sum = sum_of(bytes);
      const auto r = co_await to.ask(calc::Bulk{std::move(bytes)}, 30s);
      EXPECT_TRUE(r && *r == sum) << size << " " << (r ? "" : r.error().message());
      co_return Result<void>{};
    };
    for (size_t size = 1; size < largest; size = size * 3 + 1) all.spawn(one(c.to, size));
    (void)co_await all.join();
    EXPECT_TRUE(is(co_await c.to.ask(calc::Bulk{std::vector<uint8_t>(20'000'000)}, 10s), std::errc::message_size));
  });
}

TEST_P(MsgLink, ASlowModuleIsNoticed) {
  Server<> s(where, {.window = 16}, 8);
  Client<> c(s.address);
  ASSERT_TRUE(c.ready());
  c.loop.run([&]() -> Task<void> {
    const auto begin = std::chrono::steady_clock::now();
    auto slow = [](Address<calc::Api> to) -> Task<void> { EXPECT_TRUE(co_await to.ask(calc::Slow{100}, 20s)); };
    c.loop.d.spawn_on(0, slow(c.to));
    co_await sleep(20ms); // the module is at it, and takes nothing
    int sent = 0;
    for (int i = 0; i < 200; ++i) {
      if (c.to.tell(calc::Note{i})) ++sent;
      else EXPECT_TRUE(is(c.to.tell(calc::Note{-1}), std::errc::no_buffer_space));
      if (i % 20 == 0) co_await sleep(1ms);
    }
    const bool was_busy = std::chrono::steady_clock::now() - begin < 100ms; // on a machine with much to do it may be ready before
    EXPECT_GE(sent, 16);
    if (was_busy) EXPECT_LE(sent, 8 + 16);
    EXPECT_TRUE(co_await c.to.send(calc::Note{1000}, 20s));
    EXPECT_TRUE(co_await c.to.ask(calc::Slow{0}, 20s));
    EXPECT_EQ(s.module.noted.load(), sent + 1);
  });
}

TEST_P(MsgLink, MoreThanTheWayHasRoomFor) { // what does not fit into the ring or the socket waits, and stays in its order
  const LinkOptions small{.max_message = 30'000, .ring = 64 * 1024};
  Server<> s(where, small);
  Client<> c(s.address, small);
  ASSERT_TRUE(c.ready());
  hold_up(s.loop, 50ms);
  std::vector<int64_t> all;
  c.loop.run([&]() -> Task<void> {
    TaskGroup group;
    for (int64_t i = 0; i < 40; ++i) {
      all.push_back(i);
      EXPECT_TRUE(c.to.tell(calc::Note{i}));
      group.spawn([](const Address<calc::Api> &to, size_t n) -> Task<Result<void>> {
        const calc::Bulk m{std::vector<uint8_t>(n, static_cast<uint8_t>(n))};
        const auto r = co_await to.ask(m, 20s);
        EXPECT_TRUE(r && *r == sum_of(m.bytes)) << n;
        co_return Result<void>{};
      }(c.to, 20'000 + static_cast<size_t>(i) * 101));
    }
    EXPECT_TRUE(co_await group.join());
  });
  EXPECT_TRUE(eventually([&] { return s.module.noted == 40; }));
  s.loop.run([&]() -> Task<void> {
    EXPECT_EQ(s.module.notes, all);
    co_return;
  });
}

TEST_P(MsgLink, SeveralThreads) {
  Server<> s(where);
  Client<> c(s.address);
  ASSERT_TRUE(c.ready());
  std::vector<std::thread> threads;
  for (int t = 0; t < 4; ++t)
    threads.emplace_back([&, t] {
      for (int i = 0; i < 300; ++i) {
        const auto r = c.to.ask_blocking(calc::Add{t, i, std::to_string(i)}, 20s);
        ASSERT_TRUE(r) << r.error().message();
        ASSERT_TRUE(r->value == t + i && r->text == std::to_string(i) + "!");
      }
    });
  for (auto &t : threads) t.join();
}

TEST_P(MsgLink, TheConnectionIsLostAndComesBack) {
  auto s = std::make_unique<Server<>>(where);
  const std::string address = s->address;
  Client<> c(address);
  ASSERT_TRUE(c.ready());
  std::thread asks([&] {
    const auto t = std::chrono::steady_clock::now();
    const auto r = c.to.ask_blocking(calc::Keep{}, 30s);
    EXPECT_TRUE(is(r, std::errc::connection_reset));
    EXPECT_LT(std::chrono::steady_clock::now() - t, 15s);
  });
  ASSERT_TRUE(eventually([&] { return s->module.has_kept.load() == 1; }));
  s->door->close();
  asks.join();
  ASSERT_TRUE(eventually([&] { return is(c.to.tell(calc::Note{}), std::errc::not_connected); }));
  s.reset();
  Server<> again(address);
  ASSERT_TRUE(c.ready());
  const auto a = c.to.ask_blocking(calc::Add{1, 1, {}}, 20s);
  EXPECT_TRUE(a && a->value == 2);
  EXPECT_GE(c.log.count(LinkChange::Lost), 1);
}

TEST_P(MsgLink, WhatHasBeenAnsweredArrivesBeforeTheEnd) {
  for (int round = 0; round < 20; ++round) {
    const std::string at = place(GetParam(), a_name());
    Server<> s(at);
    Client<> c(s.address);
    ASSERT_TRUE(c.ready());
    c.loop.run([&]() -> Task<void> {
      TaskGroup all;
      std::atomic<int> answered{0};
      const auto one = [](Address<calc::Api> to, std::atomic<int> &n) -> Task<Result<void>> {
        if (co_await to.ask(calc::Add{1, 1, std::string(3000, 'x')}, 20s)) ++n;
        co_return Result<void>{};
      };
      for (int i = 0; i < 50; ++i) all.spawn(one(c.to, answered));
      EXPECT_TRUE(co_await c.to.ask(calc::Slow{0}, 20s)); // so all before it have been answered
      s.door->close();
      (void)co_await all.join();
      EXPECT_EQ(answered.load(), 50);
    });
  }
}

TEST_P(MsgLink, AModuleThatHasEnded) {
  Server<> s(where);
  Client<> c(s.address);
  ASSERT_TRUE(c.ready());
  s.box.close();
  const auto a = c.to.ask_blocking(calc::Add{}, 20s);
  EXPECT_TRUE(is(a, std::errc::not_connected));
  EXPECT_TRUE(eventually([&] { return is(c.to.tell(calc::Note{}), std::errc::not_connected); }));
}

TEST_P(MsgLink, ThroughAnotherProcess) { // a door may open to a module that is itself far away
  Server<> s(where);
  Client<> middle(s.address);
  ASSERT_TRUE(middle.ready());
  std::string at = place(GetParam(), a_name());
  auto door = Door::listen(at);
  ASSERT_TRUE(door);
  at = address_of(*door, at);
  door->open("calc", middle.to);
  middle.loop.d.spawn_on(0, door->serve());
  {
    Client<> c(at);
    ASSERT_TRUE(c.ready());
    const auto a = c.to.ask_blocking(calc::Add{20, 22, {}}, 20s);
    EXPECT_TRUE(a && a->value == 42);
    c.loop.run([&]() -> Task<void> {
      for (int i = 0; i < 2000; ++i) EXPECT_TRUE(co_await c.to.send(calc::Note{i}, 20s));
      EXPECT_TRUE(co_await c.to.ask(calc::Slow{0}, 20s));
    });
    EXPECT_EQ(s.module.noted.load(), 2000);
  }
  door->close();
}

// ─── Another user of this machine ────────────────────────────────────────────

TEST(MsgLinkUsers, NobodyElseCanConnect) {
  if (::geteuid() != 0) SKIP_TEST() << "only root can become somebody else";
  for (const std::string kind : {"unix", "shm"}) {
    const std::string where = place(kind, a_name());
    const std::string path = msg::detail::Where::parse(where)->name;
    Server<> s(where);
    struct stat st{};
    ASSERT_EQ(::stat(path.c_str(), &st), 0);
    EXPECT_EQ(st.st_mode & 0777U, 0600U);
    ASSERT_EQ(::chmod(path.c_str(), 0777), 0); // as if that did not help
    const pid_t child = ::fork();
    if (child == 0) {
      if (::setuid(65534) != 0) ::_exit(2);
      const int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
      sockaddr_un a{};
      a.sun_family = AF_UNIX;
      path.copy(a.sun_path, sizeof(a.sun_path) - 1);
      if (::connect(fd, reinterpret_cast<sockaddr *>(&a), sizeof(a)) != 0) ::_exit(3);
      const auto hello = msg::detail::Hello{.id = 7, .ring = 65536, .max_message = 65536, .max_blobs = 65536}.sealed();
      (void)!::send(fd, &hello, sizeof(hello), MSG_NOSIGNAL);
      char c = 0;
      ::_exit(::recv(fd, &c, 1, 0) > 0 ? 1 : 0); // an answer
    }
    int status = -1;
    ::waitpid(child, &status, 0);
    EXPECT_EQ(status, 0) << where;
    Client<> c(where);
    EXPECT_TRUE(c.ready()) << "we still can";
  }
}

TEST(MsgLinkUsers, NobodyElseCanPretend) {
  if (::geteuid() != 0) SKIP_TEST() << "only root can become somebody else";
  for (const std::string kind : {"unix", "shm"}) {
    const std::string where = place(kind, a_name());
    const std::string path = msg::detail::Where::parse(where)->name;
    ::unlink(path.c_str());
    const pid_t child = ::fork();
    if (child == 0) {
      ::umask(0);
      if (::setuid(65534) != 0) ::_exit(2);
      const int l = ::socket(AF_UNIX, SOCK_STREAM, 0);
      sockaddr_un a{};
      a.sun_family = AF_UNIX;
      path.copy(a.sun_path, sizeof(a.sun_path) - 1);
      if (::bind(l, reinterpret_cast<sockaddr *>(&a), sizeof(a)) != 0 || ::listen(l, 8) != 0) ::_exit(3);
      const int fd = ::accept(l, nullptr, nullptr);
      char c = 0;
      ::_exit(::recv(fd, &c, 1, 0) > 0 ? 1 : 0); // it has begun to talk
    }
    struct stat st{};
    for (int i = 0; i < 2000 && ::stat(path.c_str(), &st) != 0; ++i) std::this_thread::sleep_for(1ms);
    {
      Client<> c(where);
      int status = -1;
      ::waitpid(child, &status, 0);
      EXPECT_EQ(status, 0) << where;
    }
    ::unlink(path.c_str());
  }
}

TEST(MsgLinkUsers, MemoryOfSomebodyElseIsNotOpened) {
  if (::geteuid() != 0) SKIP_TEST() << "only root can become somebody else";
  const std::string name = "theirs" + std::to_string(::getpid());
  const pid_t child = ::fork();
  if (child == 0) {
    ::umask(0);
    if (::setuid(65534) != 0) ::_exit(2);
    const int fd = ::shm_open(("/" + name).c_str(), O_CREAT | O_EXCL | O_RDWR, 0666);
    ::_exit(fd >= 0 && ::ftruncate(fd, 65536) == 0 && ::fchmod(fd, 0666) == 0 ? 0 : 3);
  }
  int status = -1;
  ::waitpid(child, &status, 0);
  ASSERT_EQ(status, 0);
  const auto r = shm::SHMSegment::open(name);
  EXPECT_FALSE(r);
  if (!r) EXPECT_EQ(r.error(), std::errc::permission_denied);
  EXPECT_TRUE(shm::SHMSegment::unlink(name));
}

TEST_P(MsgLink, AProcessThatIsKilled) {
  if (GetParam() == "tcp") where = "tcp:127.0.0.1:" + std::to_string(20000 + ::getpid() % 12000); // no port that systems give to clients
  for (int round = 0; round < 3; ++round) {
    const pid_t child = ::fork();
    if (child == 0) {
      Dispatcher d(1);
      Calc module;
      Inbox<calc::Api> box(64);
      auto door = Door::listen(where);
      if (!door) ::_exit(3);
      door->open("calc", box.address());
      d.spawn_on(0, box.serve(module));
      d.spawn_on(0, door->serve());
      d.run();
      ::_exit(0);
    }
    {
      Client<> c(where);
      const bool ready = c.ready().has_value();
      int ended = 0; // 768: the child could not listen
      if (!ready) (void)::waitpid(child, &ended, WNOHANG);
      ASSERT_TRUE(ready) << "round " << round << ", status of the child " << ended << ", " << where;
      for (int i = 0; i < 50; ++i) EXPECT_TRUE(c.to.ask_blocking(calc::Add{1, 1, {}}, 20s));
      std::thread asks([&] {
        const auto r = c.to.ask_blocking(calc::Keep{}, 30s);
        EXPECT_TRUE(is(r, std::errc::connection_reset) || is(r, std::errc::not_connected)) << "the second if it was killed before this thread began";
      });
      std::this_thread::sleep_for(20ms);
      const auto t = std::chrono::steady_clock::now();
      ::kill(child, SIGKILL);
      asks.join();
      EXPECT_LT(std::chrono::steady_clock::now() - t, 5s);
      int status = 0;
      ::waitpid(child, &status, 0);
    }
  }
}

// ─── Versions ────────────────────────────────────────────────────────────────

namespace calc2 { // the same module, later
struct Sum {
  static constexpr std::string_view kName = "calc::Sum";
  std::string text;
  int64_t value = 0;
  bool is_exact = true;
};
struct Add {
  static constexpr std::string_view kName = "calc::Add";
  using Answer = Sum;
  std::string text;
  int64_t a = 0, b = 0, c = 100;
};
struct Note {
  static constexpr std::string_view kName = "calc::Note";
  int64_t n = 0;
};
struct New {
  using Answer = int32_t;
};
using Api = Protocol<New, Note, Add>;
struct Bad { // int32 where the other side has int64
  static constexpr std::string_view kName = "calc::Note";
  int32_t n = 0;
};
using Wrong = Protocol<Bad>;
struct Event {
  static constexpr std::string_view kName = "calc::Add";
  int64_t a = 0;
};
using NoQuestion = Protocol<Event>;
struct Module {
  static Sum on(Add &m) { return {.text = m.text, .value = m.a + m.b + m.c}; }
  static int32_t on(New & /*m*/) { return 7; }
  static void on(Note & /*m*/) {}
};
struct WrongModule {
  static void on(Bad & /*m*/) {}
};
} // namespace calc2

TEST_P(MsgLink, ALaterServer) {
  Server<calc2::Api, calc2::Module> s(where);
  Client<> c(s.address);
  ASSERT_TRUE(c.ready());
  const auto a = c.to.ask_blocking(calc::Add{1, 2, "t"}, 20s);
  EXPECT_TRUE(a && a->value == 103 && a->text == "t");
  const auto b = c.to.ask_blocking(calc::Slow{1}, 20s);
  EXPECT_TRUE(is(b, std::errc::not_supported));
  EXPECT_TRUE(surely_not_done(b.error()));
  EXPECT_TRUE(c.log.has(LinkChange::Different, "calc::Slow: the module does not know it"));
  EXPECT_TRUE(c.log.has(LinkChange::Different, "is_exact: only the sender has it"));
  EXPECT_TRUE(s.log.has(LinkChange::Different, "calc::Add.c: the sender does not have it"));
}
TEST_P(MsgLink, ALaterClient) {
  Server<> s(where);
  Client<calc2::Api> c(s.address);
  ASSERT_TRUE(c.ready());
  const auto a = c.to.ask_blocking(calc2::Add{"t", 1, 2, 3}, 20s);
  EXPECT_TRUE(a && a->value == 3 && a->text == "t!" && a->is_exact);
  EXPECT_TRUE(is(c.to.ask_blocking(calc2::New{}, 20s), std::errc::not_supported));
}
TEST_P(MsgLink, WhatDoesNotFitIsRefused) {
  Server<calc2::Wrong, calc2::WrongModule> s(where);
  Client<> c(s.address);
  EXPECT_TRUE(is(c.ready(), std::errc::protocol_not_supported));
  EXPECT_TRUE(c.log.has(LinkChange::Refused, "calc::Note.n: int64 does not fit into int32"));
  EXPECT_TRUE(is(c.to.tell(calc::Note{}), std::errc::protocol_not_supported));
  Client<calc2::NoQuestion> q(s.address);
  EXPECT_TRUE(q.ready()); // this module does not know that message at all
  auto other = q.link->address<calc::Api>("nobody");
  EXPECT_TRUE(is(q.ready(), std::errc::protocol_not_supported));
  EXPECT_TRUE(q.log.has(LinkChange::Refused, "nobody: there is no such module"));
}
TEST_P(MsgLink, AQuestionIsNoEvent) {
  Server<> s(where);
  Client<calc2::NoQuestion> c(s.address);
  EXPECT_TRUE(is(c.ready(), std::errc::protocol_not_supported));
  EXPECT_TRUE(c.log.has(LinkChange::Refused, "a question for one side, and an event for the other"));
}
TEST_P(MsgLink, StrictOnEitherSide) {
  Server<calc2::Api, calc2::Module> strict(where, {.strict = true});
  Client<> a(strict.address);
  EXPECT_TRUE(is(a.ready(), std::errc::protocol_not_supported));
  Server<calc2::Api, calc2::Module> s(place(GetParam(), a_name()));
  Client<> b(s.address, {.strict = true});
  EXPECT_TRUE(is(b.ready(), std::errc::protocol_not_supported));
  Client<calc2::Api> same(strict.address, {.strict = true});
  EXPECT_TRUE(same.ready());
}

// ─── Doors ───────────────────────────────────────────────────────────────────

TEST(MsgDoor, OnlyOneAtATime) {
  for (const std::string &kind : link_kinds()) {
    const std::string where = kind == "tcp" ? "tcp:127.0.0.1:" + std::to_string(quiet_port()) : place(kind, a_name());
    auto a = Door::listen(where);
    ASSERT_TRUE(a) << a.error().message();
    EXPECT_TRUE(is(Door::listen(where), std::errc::address_in_use));
    { const Door gone = std::move(*a); }
    EXPECT_TRUE(Door::listen(where));
  }
}
// Days after the start a program that cleans up deletes the file of the lock, which looks old, or all of them.
TEST(MsgDoor, ItsFilesAreDeleted) {
  for (const std::string &kind : link_kinds()) {
    if (kind.starts_with("tcp")) continue;
    const std::string where = place(kind, a_name());
    const std::string path = msg::detail::Where::parse(where)->name;
    Server<> s(where);
    {
      Client<> c(s.address);
      EXPECT_TRUE(c.ready());
      ASSERT_EQ(::unlink((path + ".lock").c_str()), 0) << where << " " << std::strerror(errno);
      EXPECT_TRUE(is(Door::listen(where), std::errc::address_in_use)) << "it would take the place of one that works";
      ::unlink((path + ".lock").c_str());
      ASSERT_EQ(::unlink(path.c_str()), 0);
      EXPECT_TRUE(eventually([&] { return ::access(path.c_str(), F_OK) == 0 && ::access((path + ".lock").c_str(), F_OK) == 0; }));
      EXPECT_TRUE(is(Door::listen(where), std::errc::address_in_use));
      Client<> later(s.address);
      EXPECT_TRUE(later.ready());
    }
    // Somebody else has the place by now: it stays theirs, also when the first one ends.
    ::unlink((path + ".lock").c_str());
    ::unlink(path.c_str());
    auto other = Door::listen(where);
    ASSERT_TRUE(other);
    std::this_thread::sleep_for(2500ms);
    EXPECT_TRUE(is(Door::listen(where), std::errc::address_in_use));
  }
}
TEST(MsgDoor, Addresses) {
  for (const char *bad : {"", "tcp", "tcp:", "tcp:7000", "tcp:h:", "tcp:h:70000", "tcp:h:x", "tcp:1.2.3.4:5x", "shm:", "shm:a/b", "http:x:1", ":1"}) {
    EXPECT_FALSE(Link::to(bad)) << bad;
    EXPECT_FALSE(Door::listen(bad)) << bad;
  }
  EXPECT_FALSE(Door::listen("tcp:no.address:0"));
  EXPECT_FALSE(Door::listen("shm:" + std::string(200, 'x')));
  EXPECT_TRUE(Door::listen("tcp:[::1]:0"));
  EXPECT_FALSE(Door::listen("tcp::0", {.window = 0}));
  EXPECT_FALSE(Link::to("tcp::1", {.max_message = 1}));
  auto d = Door::listen("tcp::0");
  ASSERT_TRUE(d);
  EXPECT_NE(d->port(), 0);
}
TEST(MsgDoor, NobodyIsThere) {
  Client<> c("shm:" + a_name());
  EXPECT_TRUE(is(c.ready(50ms), std::errc::timed_out));
  EXPECT_TRUE(is(c.to.tell(calc::Note{}), std::errc::not_connected));
  EXPECT_TRUE(is(c.to.ask_blocking(calc::Add{}, 20s), std::errc::not_connected));
}
TEST(MsgDoor, SharedMemoryIsRemoved) {
  const std::string name = a_name();
  {
    Server<> s("shm:" + name);
    Client<> c(s.address);
    ASSERT_TRUE(c.ready());
    EXPECT_TRUE(c.to.ask_blocking(calc::Add{}, 20s));
    const std::filesystem::path dir = std::filesystem::path(shm::detail::fifo_path("x", "r")).parent_path();
    for (const auto &f : std::filesystem::directory_iterator(dir)) { // while it is in use: nothing is left if both are killed
      const std::string n = f.path().filename().string();
      const size_t m = n.find(".m");
      if (n.starts_with("qbuem.") && m != std::string::npos && n.size() > m + 18 && n.find_first_not_of("0123456789abcdef", m + 2) == m + 18)
        ADD_FAILURE() << n;
    }
  }
}
TEST(MsgDoor, SilenceIsAnEnd) { // connected, but the other machine is gone
  auto listener = TcpListener::bind(*SocketAddr::from_ipv4("127.0.0.1", 0));
  ASSERT_TRUE(listener);
  Loop other;
  auto silent = [](TcpListener &l) -> Task<void> {
    auto s = co_await l.accept();
    if (!s) co_return;
    (void)co_await msg::detail::exchange(*s, {});
    std::array<std::byte, 256> b{};
    for (;;) {
      const auto n = co_await s->read(b);
      if (!n || *n == 0) co_return;
    }
  };
  other.d.spawn_on(0, silent(*listener));
  Client<> c("tcp::" + std::to_string(listener->local_address()->port()), {.dead_after = 100ms});
  EXPECT_TRUE(eventually([&] { return c.log.count(LinkChange::Lost) == 1; }));
}
TEST(MsgDoor, NoEndAsLongAsBothLive) {
  Server<> s("tcp::0", {.dead_after = 100ms});
  Client<> c(s.address, {.dead_after = 100ms});
  ASSERT_TRUE(c.ready());
  std::this_thread::sleep_for(600ms);
  EXPECT_EQ(c.log.count(LinkChange::Lost), 0);
  EXPECT_EQ(s.log.count(LinkChange::Lost), 0);
}
TEST(MsgDoor, WhateverComes) { // from somebody who is no client of this library
  Server<> s("tcp::0");
  Loop attacker;
  const auto port = s.door->port();
  std::mt19937 random(5);
  attacker.run([&]() -> Task<void> {
    for (int i = 0; i < 300; ++i) {
      auto t = co_await TcpStream::connect(*SocketAddr::from_ipv4("127.0.0.1", port));
      if (!t) {
        ADD_FAILURE() << t.error().message();
        co_return;
      }
      std::vector<std::byte> b;
      const auto add = [&b](const auto &v) {
        const auto p = std::as_bytes(std::span(&v, 1));
        b.insert(b.end(), p.begin(), p.end());
      };
      if (i % 10 != 0) add(msg::detail::Hello{}.sealed());
      if (i % 3 != 0) { // a module that is open, and then nonsense for it
        msg::detail::OpenRequest o{.module = "calc", .messages = {}};
        msg::detail::MessagesOf<calc::Api>::each([&]<size_t I, typename M>() {
          o.messages.push_back({.name = std::string(msg::name_of<M>()), .is_question = Question<M>, .schema = msg::detail::schema_bytes<M>(), .is_known = true});
        });
        const auto body = msg::to_bytes(o);
        add(msg::detail::sealed({.size = static_cast<uint32_t>(body.size()), .type = 0, .kind = msg::detail::FrameKind::Open, .priority = 0, .call = 0, .value = 0}));
        b.insert(b.end(), body.begin(), body.end());
      }
      for (int k = 0; k < 20; ++k) {
        const uint32_t size = random() % 40;
        auto type = static_cast<uint16_t>(random() % 10 == 0 ? random() : random() % 8);
        if (type == 1) type = 2; // calc::Slow with a random time would be right, and keep the module busy for weeks
        add(msg::detail::sealed({.size = random() % 50 == 0 ? static_cast<uint32_t>(random()) : size,
                               .type = type,
                               .kind = static_cast<msg::detail::FrameKind>(random() % 11),
                               .priority = static_cast<uint8_t>(random() % 4 + (random() % 4 == 0 ? msg::detail::kWithBlobs : 0)),
                               .call = static_cast<uint32_t>(random()),
                               .value = static_cast<uint32_t>(random())}));
        for (uint32_t j = 0; j < size; ++j) b.push_back(static_cast<std::byte>(random() % 4 == 0 ? random() : 0));
      }
      (void)co_await t->write_all(b);
      std::array<std::byte, 64> answer{};
      (void)co_await with_timeout(t->read(answer), 2ms);
    }
  });
  Client<> c(s.address);
  ASSERT_TRUE(c.ready());
  const auto a = c.to.ask_blocking(calc::Add{1, 2, {}}, 20s);
  EXPECT_TRUE(a && a->value == 3);
}
