/**
 * @file msg_strain_test.cpp
 * @brief Queues that are never empty, limits without an end, owners and logs that misbehave, others that stand still.
 */

#include "msg_link_test.hpp"

#include <qbuem/msg/blob.hpp>
#include <qbuem/msg/jobs.hpp>
#include <qbuem/pipeline/dynamic_pipeline.hpp>
#include <qbuem/channel/spsc_channel.hpp>
#include <qbuem/pipeline/static_pipeline.hpp>

#include <array>
#include <atomic>
#include <fcntl.h>
#include <span>
#include <stdexcept>
#include <sys/socket.h>
#include <sys/statvfs.h>

using namespace link_test;

namespace strain {

struct Got {
  int64_t n;
};
struct Event {
  int64_t n;
  std::string text;
};
struct Look {
  using Answer = Got;
  int64_t n;
};
struct Picture {
  int64_t n;
  Blob pixels;
};
using Api = Protocol<Event, Look, Picture>;

void compute(std::chrono::microseconds time) {
  for (const auto end = std::chrono::steady_clock::now() + time; std::chrono::steady_clock::now() < end;) {}
}
struct Module {
  void on(Event & /*e*/) const { compute(work); }
  static Got on(Look &q) { return {q.n}; }
  static void on(Picture & /*p*/) {}
  std::chrono::microseconds work{0};
};

/// Whether a timer on the thread of `loop` has its turn while `flood` goes on there.
void others_have_their_turn(Loop &loop) {
  const auto turns = std::make_shared<std::atomic<int>>(0);
  loop.d.spawn_on(0, [](std::shared_ptr<std::atomic<int>> n) -> Task<void> {
    for (; *n < 50; ++*n) co_await sleep(1);
  }(turns));
  EXPECT_TRUE(eventually([&] { return *turns == 50; }));
}
/// Calls `f` again and again on a thread of its own.
template <typename F>
struct Again {
  explicit Again(F f) : t([this, f] {
    while (!stop) f();
  }) {}
  ~Again() {
    stop = true;
    t.join();
  }
  std::atomic<bool> stop{false};
  std::thread t;
};

template <typename Channel>
Task<void> take_all(Channel &c) {
  while (co_await c.recv()) compute(20us);
}

} // namespace strain
using namespace strain;

TEST(Turns, AChannelThatIsNeverEmpty) {
  AsyncChannel<int> c(1024);
  Loop loop;
  loop.d.spawn_on(0, take_all(c));
  {
    const Again flood([&] { (void)c.try_send(1); });
    others_have_their_turn(loop);
  }
  c.close();
  loop.end();
}
TEST(Turns, ASpscChannelThatIsNeverEmpty) {
  SpscChannel<int> c(1024);
  Loop loop;
  loop.d.spawn_on(0, take_all(c));
  {
    const Again flood([&] { (void)c.try_send(1); });
    others_have_their_turn(loop);
  }
  c.close();
  loop.end();
}
TEST(Turns, APriorityChannelThatIsNeverEmpty) {
  for (const auto p : {Priority::High, Priority::Normal, Priority::Low}) {
    PriorityChannel<int> c(1024);
    Loop loop;
    loop.d.spawn_on(0, take_all(c));
    {
      const Again flood([&] { (void)c.try_send(1, p); });
      others_have_their_turn(loop);
    }
    c.close();
    loop.end();
  }
}
TEST(Turns, AChannelThatIsNeverFull) {
  AsyncChannel<int> c(1024);
  Loop loop;
  loop.d.spawn_on(0, [](AsyncChannel<int> &to) -> Task<void> {
    while (co_await to.send(1)) compute(20us);
  }(c));
  {
    const Again take([&] { (void)c.try_recv(); });
    others_have_their_turn(loop);
  }
  c.close();
  loop.end();
}
TEST(Turns, AnInboxThatIsNeverEmpty) {
  Inbox<Api> box(1024);
  Module m{20us};
  Loop loop;
  loop.d.spawn_on(0, box.serve(m));
  {
    const Again flood([&] { (void)box.address().tell(Event{1, {}}); });
    others_have_their_turn(loop);
  }
  box.close();
  loop.end();
}
TEST(Turns, APipelineThatIsNeverEmpty) {
  Loop loop;
  auto p = PipelineBuilder<int, int>{}.add<int>([](int v) -> Task<Result<int>> {
    compute(20us);
    co_return v;
  }).build();
  p.start(loop.d);
  const auto out = p.output();
  {
    const Again take([&] { (void)out->try_recv(); });
    const Again flood([&] { (void)p.try_push(1); });
    others_have_their_turn(loop);
  }
  p.stop();
  loop.end();
}
TEST(Turns, NothingIsLostOrOutOfOrder) { // each turn ends somewhere between two items
  AsyncChannel<int> c(64);
  Loop loop;
  std::atomic<int> next{0};
  std::atomic<bool> right{true};
  loop.d.spawn_on(0, [](auto &from, auto &n, auto &ok) -> Task<void> {
    while (auto v = co_await from.recv()) {
      if (*v != n) ok = false;
      ++n;
    }
  }(c, next, right));
  loop.d.spawn_on(0, [](auto &to) -> Task<void> {
    for (int i = 0; i < 300'000; ++i) EXPECT_TRUE(co_await to.send(i));
    to.close();
  }(c));
  EXPECT_TRUE(eventually([&] { return next == 300'000; }));
  EXPECT_TRUE(right);
  loop.end();
}
TEST(Turns, GivenUpBetweenTwoTurns) { // what is there stays there if the one whose turn it was has gone
  AsyncChannel<int> c(1024);
  Loop loop;
  loop.run([&]() -> Task<void> {
    for (int i = 0; i < 200; ++i) EXPECT_TRUE(c.try_send(i));
    int got = 0;
    for (int round = 0; got < 200 && round < 10'000; ++round) {
      auto one = with_timeout(c.recv(), 1ns);
      if (const auto r = co_await std::move(one); r && *r) EXPECT_EQ(**r, got++);
      compute(30us);
    }
    EXPECT_EQ(got, 200);
    for (int i = 0; i < 100; ++i) EXPECT_TRUE(c.try_send(i));
    for (int i = 0; i < 100; ++i) { // the time is over already, but the item is there
      const auto v = co_await c.recv_until(std::chrono::steady_clock::now());
      EXPECT_TRUE(v && *v == i);
      compute(30us);
    }
  });
}

TEST(MsgStrain, ForEver) {
  constexpr auto kEver = std::chrono::nanoseconds::max();
  Module m;
  Inbox<Api> box(4);
  Loop loop;
  loop.d.spawn_on(0, box.serve(m));
  loop.run([&]() -> Task<void> {
    EXPECT_TRUE(co_await box.address().ask(Look{1}, kEver));
    EXPECT_TRUE(co_await box.address().send(Event{1, {}}, kEver));
    const Group<Api> g({box.address()});
    const auto all = co_await g.ask(Look{2}, kEver);
    EXPECT_TRUE(all.size() == 1 && all[0]);
  });
  EXPECT_TRUE(box.address().ask_blocking(Look{1}, kEver));
  box.close();
}

class MsgStrainOver : public testing::TestWithParam<std::string> {};
INSTANTIATE_TEST_SUITE_P(All, MsgStrainOver, testing::Values("tcp", "unix", "shm"), [](const auto &i) { return i.param; });

TEST_P(MsgStrainOver, ALogThatThrows) {
  for (const bool at_the_door : {false, true}) {
    LinkOptions bad, good;
    bad.on_change = [](LinkChange, std::string_view) { throw std::runtime_error("the disk is full"); };
    good.on_change = [](LinkChange, std::string_view) {};
    ServerOf<Api, Module> s(place(GetParam(), a_name()), at_the_door ? bad : good);
    ClientOf<Api> c(s.address, at_the_door ? good : bad);
    ASSERT_TRUE(c.ready());
    EXPECT_TRUE(c.to.ask_blocking(Look{3}, 20s));
  }
}
TEST_P(MsgStrainOver, TheEndWhileTheOtherSideStandsStill) {
  const LinkOptions o{.window = 100'000, .ring = 8192, .dead_after = 300ms};
  ServerOf<Api, Module> s(place(GetParam(), a_name()), o, 100'000);
  auto c = std::make_unique<ClientOf<Api>>(s.address, o);
  ASSERT_TRUE(c->ready());
  hold_up(s.loop, 3s);
  for (int i = 0; i < 3'000 && c->to.tell(Event{i, std::string(200, 'x')}); ++i) {}
  const auto began = std::chrono::steady_clock::now();
  c.reset();
  EXPECT_LT(std::chrono::steady_clock::now() - began, 2500ms);
}
TEST_P(MsgStrainOver, OwnersThatSendWhenTheyGetTheirMemoryBack) {
  const LinkOptions o{.dead_after = 300ms};
  ServerOf<Api, Module> s(place(GetParam(), a_name()), o);
  ClientOf<Api> c(s.address, o);
  ASSERT_TRUE(c.ready());
  const std::vector<std::byte> bytes(8'000'000);
  std::atomic<int> given{0}, back{0};
  hold_up(s.loop, 1s); // so the connection ends with some of them still waiting
  for (int i = 0; i < 6; ++i) {
    ++given;
    const std::shared_ptr<const void> owner(bytes.data(), [to = c.to, &back](const void *) {
      (void)to.tell(Event{1, {}});
      ++back;
    });
    (void)c.to.tell(Picture{i, Blob::part_of(owner, bytes)});
  }
  EXPECT_TRUE(eventually([&] { return back == given; }));
}
TEST(MsgStrain, ARingThatNobodyHasTaken) { // the client was killed just after it had been answered
  ServerOf<Api, Module> s("shm:" + a_name());
  const auto where = msg::detail::Where::parse(s.address);
  ASSERT_TRUE(where);
  msg::detail::Hello h{.kind = msg::detail::Hello::Shm, .id = 0xABC0000000ULL + static_cast<uint64_t>(::getpid()), .ring = 65536, .max_message = 1000};
  h = h.sealed();
  const auto out = shm::SHMSender::create(msg::detail::ring_name(h.id, 'a'), h.ring);
  ASSERT_TRUE(out);
  sockaddr_storage to{};
  socklen_t n = 0;
  ASSERT_TRUE(SocketAddr::from_unix(where->name.c_str())->to_sockaddr(to, n));
  const int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
  ASSERT_EQ(::connect(fd, reinterpret_cast<const sockaddr *>(&to), n), 0);
  EXPECT_EQ(::write(fd, &h, sizeof(h)), static_cast<ssize_t>(sizeof(h)));
  EXPECT_EQ(::read(fd, &h, sizeof(h)), static_cast<ssize_t>(sizeof(h)));
  ::close(fd);
  EXPECT_TRUE(eventually([&] { return !shm::SHMReceiver::open(msg::detail::ring_name(h.id, 'b')); }));
}
/// What a door answers to a client that sends these files with its first words.
uint32_t answer_to(const std::string &address, uint64_t id, std::span<const int> files) {
  const auto where = msg::detail::Where::parse(address);
  const auto h = msg::detail::Hello{.kind = msg::detail::Hello::Shm, .id = id, .ring = 65536, .max_message = 1000}.sealed();
  const auto out = shm::SHMSender::create(msg::detail::ring_name(h.id, 'a'), h.ring);
  sockaddr_storage to{};
  socklen_t n = 0;
  if (!where || !out || !SocketAddr::from_unix(where->name.c_str())->to_sockaddr(to, n)) return ~0U;
  const qbuem::detail::Fd fd(::socket(AF_UNIX, SOCK_STREAM, 0));
  if (::connect(fd.get(), reinterpret_cast<const sockaddr *>(&to), n) != 0) return ~0U;
  const auto bytes = std::as_bytes(std::span(&h, 1));
  if (files.empty()) EXPECT_EQ(::write(fd.get(), &h, sizeof(h)), static_cast<ssize_t>(sizeof(h)));
  else { // in two parts: they come with the first
    EXPECT_EQ(qbuem::detail::send_files(fd.get(), files, bytes.first(10)), 10);
    EXPECT_EQ(::write(fd.get(), bytes.data() + 10, bytes.size() - 10), static_cast<ssize_t>(bytes.size() - 10));
  }
  msg::detail::Hello answer;
  EXPECT_EQ(::recv(fd.get(), &answer, sizeof(answer), MSG_WAITALL), static_cast<ssize_t>(sizeof(answer)));
  EXPECT_TRUE(answer.is_right());
  return answer.kind;
}
TEST(MsgStrain, WhatWakesARing) { // version 4.2.0 has no pipes, and what comes instead of them may be anything
  using msg::detail::Hello;
  ServerOf<Api, Module> s("shm:" + a_name());
  uint64_t id = 0xABD0000000ULL + (static_cast<uint64_t>(::getpid()) << 8U);
  EXPECT_EQ(answer_to(s.address, ++id, {}), Hello::Shm);
  shm::detail::WakePipes p;
  ASSERT_TRUE(p.make());
  const auto fd = [&](size_t i) { return p.ends[i].get(); };
  EXPECT_EQ(answer_to(s.address, ++id, std::array{fd(0), fd(1), fd(2), fd(3)}), shm::detail::kPipesWakeFaster ? Hello::ShmPipes : Hello::Shm);
  const qbuem::detail::Fd file(::open("/dev/null", O_RDWR | O_CLOEXEC));
  EXPECT_EQ(answer_to(s.address, ++id, std::array{fd(0), fd(1), fd(2), file.get()}), Hello::Shm) << "no pipe";
  EXPECT_EQ(answer_to(s.address, ++id, std::array{fd(1), fd(0), fd(2), fd(3)}), Hello::Shm) << "the wrong ends";
  EXPECT_EQ(answer_to(s.address, ++id, std::array{fd(0), fd(1)}), Hello::Shm) << "too few";
  EXPECT_EQ(answer_to(s.address, ++id, std::array{fd(0), fd(1), fd(2), fd(3), fd(0)}), Hello::Shm) << "too many";
  ASSERT_EQ(::fcntl(fd(2), F_SETFL, 0), 0);
  EXPECT_EQ(answer_to(s.address, ++id, std::array{fd(0), fd(1), fd(2), fd(3)}), Hello::Shm) << "one could stop the whole thread";
  // Nobody keeps any of them: the reader sees the end as soon as the last writer is gone.
  p.ends[1] = {};
  char c = 0;
  EXPECT_TRUE(eventually([&] { return ::read(fd(0), &c, 1) == 0; }));
  ClientOf<Api> client(s.address);
  EXPECT_TRUE(client.ready());
}
TEST(MsgStrain, SizesThatThereAreNot) {
  BlobPool pool(1 << 20);
  for (const size_t n : {size_t{2} << 20U, size_t{1} << 63U, ~size_t{0}, ~size_t{0} - 200})
    EXPECT_TRUE(is(pool.make(n, [](std::span<std::byte>) {}), std::errc::no_buffer_space));
  EXPECT_TRUE(pool.make(1000, [](std::span<std::byte>) {}));
}
TEST(MsgStrain, NoMoreMemoryToShare) { // an error, and not a signal at the first write
  struct statvfs s{};
  if (::statvfs("/dev/shm", &s) != 0 || uint64_t{s.f_bavail} * s.f_frsize > (uint64_t{1} << 30U)) return; // too much to fill
  BlobPool pool(size_t{4} << 30U);
  std::vector<Blob> all;
  const auto make = [&] { return pool.make(8'000'000, [](std::span<std::byte> to) { std::ranges::fill(to, std::byte{1}); }); };
  auto b = make();
  for (; b; b = make()) all.push_back(std::move(*b));
  EXPECT_TRUE(is(b, std::errc::no_buffer_space)) << b.error().message();
  ASSERT_FALSE(all.empty());
  all.pop_back();
  EXPECT_TRUE(make());
}
