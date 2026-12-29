/**
 * @file msg_blob_test.cpp
 * @brief Large data in messages: in this process, through shared memory and over sockets. What is lent comes back, also from the killed.
 */

#include "msg_link_test.hpp"

#include <qbuem/msg/blob.hpp>
#include <qbuem/pipeline/task_group.hpp>

#include <atomic>
#include <csignal>
#include <filesystem>
#include <fstream>
#include <sys/resource.h>
#include <sys/wait.h>
#ifdef __APPLE__
#include <mach/mach.h>
#include <mach/mach_vm.h>
#endif

using namespace link_test;

namespace view {
struct Shown {
  int64_t id = 0;
  uint64_t sum = 0;
  Blob back;
};
struct Picture {
  using Answer = Shown;
  int64_t id = 0;
  Blob pixels;
  std::vector<Blob> more;
  std::string name;
  bool answer_with_it = false;
};
struct Take {
  int64_t id = 0;
  Blob pixels;
};
struct List { // another version of it
  static constexpr std::string_view kName = "view::Take";
  int64_t id = 0;
  std::vector<uint8_t> pixels;
};
struct Hold {
  using Answer = uint64_t;
  Blob pixels;
};
struct LetGo {
  using Answer = int32_t;
};
struct Small {
  using Answer = int32_t;
  int32_t n = 0;
};
struct Wait {
  using Answer = int32_t;
  int32_t ms = 0;
};
using Api = Protocol<Picture, Take, Hold, LetGo, Small, Wait>;
} // namespace view

namespace {

uint64_t sum_of(std::span<const std::byte> v) {
  uint64_t s = v.size();
  uint64_t w = 0;
  for (; v.size() >= 8; v = v.subspan(8)) {
    std::memcpy(&w, v.data(), 8);
    s = s * 31 + w;
  }
  for (const std::byte b : v) s = s * 31 + std::to_integer<uint64_t>(b);
  return s;
}
void fill(std::span<std::byte> to, uint64_t seed) {
  for (size_t i = 0; i < to.size(); i += 8) {
    const uint64_t w = seed * 0x9E3779B97F4A7C15U + i;
    std::memcpy(to.data() + i, &w, std::min<size_t>(8, to.size() - i));
  }
}
Blob a_blob(size_t size, uint64_t seed) {
  std::vector<std::byte> v(size);
  fill(v, seed);
  return Blob(std::move(v));
}

struct View {
  static Result<view::Shown> on(view::Picture &m) {
    uint64_t sum = sum_of(m.pixels.bytes());
    for (const Blob &b : m.more) sum = sum * 7 + sum_of(b.bytes());
    return view::Shown{.id = m.id, .sum = sum, .back = m.answer_with_it ? m.pixels : Blob()};
  }
  void on(view::Take &m) {
    ids.push_back(m.id);
    ++taken;
  }
  uint64_t on(view::Hold &m) {
    held.push_back(m.pixels);
    return sum_of(m.pixels.bytes());
  }
  int32_t on(view::LetGo & /*m*/) {
    const auto n = static_cast<int32_t>(held.size());
    held.clear();
    return n;
  }
  static int32_t on(view::Small &m) { return m.n; }
  static Task<int32_t> on(view::Wait &m) {
    co_await sleep(m.ms);
    co_return m.ms;
  }
  std::vector<int64_t> ids;
  std::vector<Blob> held;
  std::atomic<int> taken{0};
};
using Server = ServerOf<view::Api, View>;
using Client = ClientOf<view::Api>;

size_t open_files() {
  size_t n = 0;
  for (int fd = 0; fd < 1024; ++fd) n += ::fcntl(fd, F_GETFD) >= 0 ? 1 : 0;
  return n;
}

/// Pieces of shared memory in this process that hold `size` bytes, rounded up to pages.
size_t mappings_of(size_t size) {
  const auto page = static_cast<size_t>(::getpagesize());
  size = (size + msg::detail::SharedBlock::kHead + page - 1) / page * page;
  size_t n = 0;
#ifdef __APPLE__
  mach_vm_address_t at = 0;
  for (mach_vm_size_t have = 0;; at += have) {
    vm_region_basic_info_data_64_t info{};
    mach_msg_type_number_t count = VM_REGION_BASIC_INFO_COUNT_64;
    mach_port_t name = MACH_PORT_NULL;
    if (mach_vm_region(mach_task_self(), &at, &have, VM_REGION_BASIC_INFO_64, reinterpret_cast<vm_region_info_t>(&info), &count, &name) != KERN_SUCCESS) break;
    n += have == size ? 1 : 0;
  }
#else
  std::ifstream maps("/proc/self/maps");
  for (std::string line; std::getline(maps, line);) {
    if (line.find("/qb") == std::string::npos) continue;
    size_t end = 0;
    const size_t begin = std::stoull(line, &end, 16);
    n += std::stoull(line.substr(end + 1), nullptr, 16) - begin == size ? 1 : 0;
  }
#endif
  return n;
}

class MsgBlob : public testing::TestWithParam<std::string> {
protected:
  std::string where = place(GetParam(), a_name());
  bool is_shm = GetParam() == "shm";
};

} // namespace

INSTANTIATE_TEST_SUITE_P(Kinds, MsgBlob, testing::ValuesIn(link_kinds()));

// ─── Without a connection ────────────────────────────────────────────────────

TEST(MsgBlobAlone, InTheBytes) {
  view::Picture p{.id = 3, .pixels = a_blob(100'000, 1), .more = {a_blob(3, 2), {}, a_blob(20'000, 3)}, .name = "n", .answer_with_it = true};
  const auto bytes = msg::to_bytes(p);
  const auto r = msg::Reader<view::Picture>().read(bytes);
  ASSERT_TRUE(r);
  EXPECT_TRUE(std::ranges::equal(r->pixels.bytes(), p.pixels.bytes()));
  ASSERT_EQ(r->more.size(), 3U);
  EXPECT_TRUE(r->more[1].empty());
  EXPECT_TRUE(std::ranges::equal(r->more[2].bytes(), p.more[2].bytes()));
  EXPECT_EQ(reinterpret_cast<uintptr_t>(r->pixels.bytes().data()) % 64, 0U);
}
TEST(MsgBlobAlone, Attached) {
  view::Picture p{.id = 3, .pixels = a_blob(100'000, 1), .more = {a_blob(3, 2), {}, a_blob(20'000, 3)}, .name = "n", .answer_with_it = true};
  const auto large = msg::attachments_of(p);
  ASSERT_EQ(large.size(), 2U);
  std::vector<std::byte> bytes(msg::size_of(p, true));
  EXPECT_LT(bytes.size(), 200U);
  msg::write(p, bytes.data(), true);
  const msg::Reader<view::Picture> reader;
  const auto r = reader.read(bytes, large);
  ASSERT_TRUE(r);
  EXPECT_EQ(r->pixels.bytes().data(), p.pixels.bytes().data());
  EXPECT_EQ(r->more[2].bytes().data(), p.more[2].bytes().data());
  EXPECT_TRUE(is(reader.read(bytes, std::span(large).first(1)), std::errc::bad_message));
  EXPECT_TRUE(is(reader.read(bytes), std::errc::bad_message));
}
TEST(MsgBlobAlone, OtherVersions) {
  EXPECT_FALSE(msg::Reader<view::List>(msg::schema_of<view::Take>()).ok());
  std::vector<std::byte> b;
  msg::schema_of<view::Picture>().write(b);
  std::span<const std::byte> in = b;
  const auto s = msg::Schema::read(in);
  EXPECT_TRUE(s && *s == msg::schema_of<view::Picture>() && in.empty());
}
TEST(MsgBlobAlone, InOneProcessNothingIsCopied) {
  Loop loop;
  Inbox<view::Api> box(16);
  View v;
  loop.d.spawn_on(0, box.serve(v));
  const Blob b = a_blob(1'000'000, 5);
  const auto r = box.address().ask_blocking(view::Picture{.id = 1, .pixels = b, .more = {}, .name = {}, .answer_with_it = true}, 20s);
  EXPECT_TRUE(r && r->back.bytes().data() == b.bytes().data());
  box.close();
}
TEST(MsgBlobAlone, APoolHasALimitAndUsesItsMemoryAgain) {
  BlobPool pool(1 << 20);
  const auto nothing = [](std::span<std::byte> to) { to[0] = std::byte{1}; };
  std::vector<Blob> all;
  while (auto b = pool.make(100'000, nothing)) all.push_back(*b);
  EXPECT_EQ(all.size(), 9U); // of 104 KB
  EXPECT_TRUE(is(pool.make(100'000, nothing), std::errc::no_buffer_space));
  const auto *at = all[3].bytes().data();
  Blob copy = all[3];
  all.erase(all.begin() + 3);
  EXPECT_FALSE(pool.make(100'000, nothing)); // the copy has it
  all.clear();
  copy = Blob();
  std::vector<const std::byte *> again;
  for (int i = 0; i < 100; ++i) again.push_back(pool.make(100'000, nothing)->bytes().data());
  EXPECT_EQ(std::ranges::count(again, again[0]), 100);
  EXPECT_NE(at, nullptr);
  EXPECT_TRUE(pool.make(800'000, nothing)); // the small ones go for it
  EXPECT_LE(pool.reserved(), size_t{1} << 20U);
  EXPECT_TRUE(is(pool.make(2'000'000, nothing), std::errc::no_buffer_space));
  EXPECT_TRUE(pool.make(0, nothing)->empty());
}
// By somebody who is no BlobSender. None of the files may stay open.
TEST(MsgBlobAlone, TwoFilesAtOnceAreRefused) {
  std::array<int, 2> sockets{};
  std::array<int, 2> pipe{};
  ASSERT_EQ(::socketpair(AF_UNIX, SOCK_STREAM, 0, sockets.data()), 0);
  ASSERT_EQ(::pipe(pipe.data()), 0);
  uint64_t id = 0;
  iovec data{.iov_base = &id, .iov_len = sizeof(id)};
  alignas(cmsghdr) std::array<char, CMSG_SPACE(2 * sizeof(int))> control{};
  msghdr m{};
  m.msg_iov = &data;
  m.msg_iovlen = 1;
  m.msg_control = control.data();
  m.msg_controllen = control.size();
  cmsghdr *c = CMSG_FIRSTHDR(&m);
  c->cmsg_level = SOL_SOCKET;
  c->cmsg_type = SCM_RIGHTS;
  c->cmsg_len = CMSG_LEN(2 * sizeof(int));
  const std::array<int, 2> twice{pipe[1], pipe[1]};
  std::memcpy(CMSG_DATA(c), twice.data(), sizeof(twice));
  ASSERT_EQ(::sendmsg(sockets[0], &m, 0), static_cast<ssize_t>(sizeof(id)));
  ::close(pipe[1]);
  {
    msg::detail::BlobReceiver r;
    (void)r.receive_fd(sockets[1]);
  }
  pollfd p{.fd = pipe[0], .events = POLLIN, .revents = 0};
  EXPECT_EQ(::poll(&p, 1, 1000), 1); // the end of the pipe: nobody has the other side any more
  for (const int fd : {sockets[0], sockets[1], pipe[0]}) ::close(fd);
}
// Those that a killed process had are found again also if there is a free one that is much too large.
TEST(MsgBlobAlone, SmallOnesOfTheKilledAreUsedAgain) {
  msg::detail::Blocks pool(size_t{64} << 20U, 1000);
  const auto large = pool.take(300'000);
  ASSERT_TRUE(large);
  pool.give_back(*large);
  size_t used = 0;
  for (int life = 0; life < 20; ++life) {
    std::array<int, 2> ends{};
    ASSERT_EQ(::pipe(ends.data()), 0);
    const auto lease = std::make_shared<const msg::detail::Lease>(msg::detail::Fd(ends[0]));
    for (int i = 0; i < 3; ++i) {
      const auto small = pool.take(1000);
      ASSERT_TRUE(small);
      EXPECT_GE(pool.lend(*small, lease), 0);
      pool.give_back(*small);
    }
    ::close(ends[1]); // it is killed, and has given nothing back
    if (life == 0) used = pool.used();
    EXPECT_EQ(pool.used(), used) << "after " << life + 1;
  }
}
// Two ends of a connection, without the rest of it.
struct Ends {
  Ends() {
    EXPECT_EQ(::socketpair(AF_UNIX, SOCK_STREAM, 0, fd.data()), 0);
    for (const int f : fd) (void)::fcntl(f, F_SETFL, O_NONBLOCK);
  }
  Ends(const Ends &) = delete;
  Ends &operator=(const Ends &) = delete;
  ~Ends() {
    for (const int f : fd) ::close(f);
  }
  Blob pass(const Blob &b) {
    const auto passes = out.lend(fd[0], {b});
    Blob to;
    EXPECT_TRUE(passes && in.take(fd[1], passes->front(), to)) << (passes ? "" : passes.error().message());
    return to;
  }
  std::array<int, 2> fd{};
  msg::detail::BlobSender out;
  msg::detail::BlobReceiver in;
};
constexpr auto kNothing = [](std::span<std::byte> to) { to[0] = std::byte{1}; };

// Each hears something once, and then nothing more. Together they had eight times as much as the pool may.
TEST(MsgBlobAlone, QuietOnesLetGoOfWhatThePoolHasGivenBack) {
  constexpr size_t kLimit = size_t{8} << 20U;
  BlobPool pool(kLimit);
  std::array<Ends, 8> all;
  Blob kept;
  for (size_t k = 0; k < all.size(); ++k) {
    const size_t size = k % 2 == 0 ? 1'900'000 : 200'000; // so that those of the last round are of no use
    std::vector<Blob> now;
    while (auto b = pool.make(size, kNothing)) {
      const Blob there = all[k].pass(*b);
      EXPECT_EQ(there.bytes()[0], std::byte{1});
      if (k == 0) kept = there;
      now.push_back(std::move(*b));
    }
    EXPECT_GT(now.size(), 2U);
  }
  size_t held = 0;
  for (Ends &e : all) {
    e.in.let_go();
    held += e.in.held();
  }
  EXPECT_LE(held, 2 * kLimit); // what is still in the pool may be with two of them
  EXPECT_EQ(kept.bytes()[0], std::byte{1});
  kept = Blob();
  pool.trim();
  EXPECT_EQ(pool.reserved(), 0U);
  EXPECT_EQ(pool.pieces(), 0U);
  for (Ends &e : all) {
    e.in.let_go();
    EXPECT_EQ(e.in.held(), 0U);
  }
  EXPECT_EQ(all[3].pass(*pool.make(100'000, kNothing)).size(), 100'000U); // and it goes on
}
TEST(MsgBlobAlone, LimitsCanBeChanged) {
  BlobPool pool(size_t{8} << 20U, 10);
  std::vector<Blob> all;
  while (auto b = pool.make(100, kNothing)) all.push_back(std::move(*b));
  EXPECT_EQ(all.size(), 10U);
  EXPECT_EQ(pool.pieces(), 10U);
  all.resize(4);
  pool.set_limits(size_t{8} << 20U, 2);
  EXPECT_EQ(pool.pieces(), 4U); // in use
  EXPECT_TRUE(is(pool.make(100, kNothing), std::errc::no_buffer_space));
  all.clear();
  EXPECT_TRUE(pool.make(100, kNothing));
  EXPECT_LE(pool.pieces(), 2U);
  pool.set_limits(10'000);
  EXPECT_LE(pool.reserved(), 10'000U);
  EXPECT_TRUE(is(pool.make(20'000, kNothing), std::errc::no_buffer_space));
  EXPECT_TRUE(pool.make(100, kNothing));
}
// A pool must not take the files that others need, and who has none left still gets what is sent.
TEST(MsgBlobAlone, FilesRunOut) {
  Ends ends;
  BlobPool there(size_t{8} << 20U, 1000);
  EXPECT_EQ(ends.pass(*there.make(100, kNothing)).size(), 100U);
  std::vector<Blob> arrived;
  {
    std::vector<Blob> ready;
    for (int i = 0; i < 40; ++i) ready.push_back(*there.make(100, kNothing));
    rlimit before{};
    ASSERT_EQ(::getrlimit(RLIMIT_NOFILE, &before), 0);
    const int next = ::dup(ends.fd[0]);
    ::close(next);
    rlimit few = before;
    few.rlim_cur = static_cast<rlim_t>(next);
    ASSERT_EQ(::setrlimit(RLIMIT_NOFILE, &few), 0);
    EXPECT_EQ(::dup(ends.fd[0]), -1);
    for (const Blob &b : ready) arrived.push_back(ends.pass(b));
    EXPECT_FALSE(ends.in.is_over());
    BlobPool none;
    EXPECT_TRUE(is(none.make(100, kNothing), std::errc::no_buffer_space));
    ASSERT_EQ(::setrlimit(RLIMIT_NOFILE, &before), 0);
  }
  EXPECT_EQ(std::ranges::count_if(arrived, [](const Blob &b) { return b.size() == 100 && b.bytes()[0] == std::byte{1}; }), 40);
  rlimit r{};
  ASSERT_EQ(::getrlimit(RLIMIT_NOFILE, &r), 0);
  EXPECT_LE(BlobPool::usual_pieces(), std::max<rlim_t>(r.rlim_cur / 2, 16));
}
TEST(MsgBlobAlone, OutlivesItsPool) {
  Blob b;
  {
    BlobPool pool;
    b = *pool.make(50'000, [](std::span<std::byte> to) { fill(to, 9); });
  }
  EXPECT_EQ(sum_of(b.bytes()), sum_of(a_blob(50'000, 9).bytes()));
}

// ─── With one ────────────────────────────────────────────────────────────────

TEST_P(MsgBlob, AllSizesThereAndBack) {
  Server s(where);
  Client c(s.address);
  ASSERT_TRUE(c.ready());
  c.loop.run([&]() -> Task<void> {
    uint64_t seed = 0;
    for (const size_t size : {0, 1, 16383, 16384, 16385, 100'000, 131'072, 3'000'001, 20'000'000}) {
      const Blob b = a_blob(size, ++seed);
      const Blob other = a_blob(20'000, ++seed);
      view::Picture p{.id = 1, .pixels = b, .more = {}, .name = "x", .answer_with_it = true};
      p.more = {other, {}, b}; // not in the next line: there GCC 13 fails with an error of its own
      const auto r = co_await c.to.ask(std::move(p), 30s);
      const uint64_t sum = ((sum_of(b.bytes()) * 7 + sum_of(other.bytes())) * 7 + sum_of({})) * 7 + sum_of(b.bytes());
      EXPECT_TRUE(r && r->sum == sum && std::ranges::equal(r->back.bytes(), b.bytes())) << size << " " << (r ? "" : r.error().message());
    }
  });
}
TEST_P(MsgBlob, ManyAtOnce) {
  Server s(where);
  Client c(s.address);
  ASSERT_TRUE(c.ready());
  std::vector<std::thread> threads;
  for (uint64_t t = 0; t < 4; ++t)
    threads.emplace_back([&, t] {
      BlobPool pool(8 << 20);
      for (uint64_t i = 0; i < 100; ++i) {
        const size_t size = 1000 + (i * 7919 + t * 31) % 300'000;
        const auto make = [&](std::span<std::byte> to) { fill(to, t * 1000 + i); };
        Blob b = t % 2 == 0 ? *pool.make(size, make) : a_blob(size, t * 1000 + i);
        const uint64_t sum = sum_of(b.bytes());
        const auto r = c.to.ask_blocking(view::Picture{.id = 1, .pixels = std::move(b), .more = {}, .name = {}, .answer_with_it = i % 3 == 0}, 30s);
        ASSERT_TRUE(r) << r.error().message();
        ASSERT_EQ(r->sum, sum);
        if (i % 3 == 0) {
          ASSERT_EQ(sum_of(r->back.bytes()), sum);
        }
      }
      EXPECT_LE(pool.reserved(), size_t{8} << 20U);
    });
  for (auto &t : threads) t.join();
}
TEST_P(MsgBlob, APoolIsEnoughForAStream) { // what has been shown comes back
  Server s(where);
  Client c(s.address);
  ASSERT_TRUE(c.ready());
  BlobPool pool(4 << 20);
  int64_t sent = 0;
  c.loop.run([&]() -> Task<void> {
    for (int i = 0; i < 1000; ++i) {
      auto b = pool.make(400'000, [i](std::span<std::byte> to) { to[0] = static_cast<std::byte>(i); });
      while (!b) {
        EXPECT_TRUE(is(b, std::errc::no_buffer_space));
        co_await sleep(100us);
        b = pool.make(400'000, [i](std::span<std::byte> to) { to[0] = static_cast<std::byte>(i); });
      }
      if (co_await c.to.send(view::Take{sent, std::move(*b)}, 20s)) ++sent;
    }
  });
  EXPECT_EQ(sent, 1000);
  EXPECT_TRUE(eventually([&] { return s.module.taken.load() == 1000; }));
  s.loop.run([&]() -> Task<void> {
    EXPECT_TRUE(std::ranges::is_sorted(s.module.ids));
    co_return;
  });
}
TEST_P(MsgBlob, WhoHoldsThemSlowsTheSenderDown) {
  constexpr size_t kSize = 1'000'000;
  Server s(where, {.max_blobs = 4 * kSize});
  Client c(s.address);
  ASSERT_TRUE(c.ready());
  BlobPool pool(4 << 20);
  c.loop.run([&]() -> Task<void> {
    const auto one = [&](uint64_t seed) { return is_shm ? pool.make(kSize, [seed](std::span<std::byte> to) { fill(to, seed); }) : Result<Blob>(a_blob(kSize, seed)); };
    for (uint64_t i = 0; i < 4; ++i) EXPECT_TRUE(co_await c.to.ask(view::Hold{*one(i)}, 20s));
    if (is_shm) {
      EXPECT_TRUE(is(one(5), std::errc::no_buffer_space));
    } else {
      EXPECT_TRUE(is(co_await c.to.ask(view::Hold{*one(5)}, 50ms), std::errc::timed_out));
      for (int i = 0; i < 4; ++i) (void)c.to.tell(view::Take{i, *one(6)});
      EXPECT_TRUE(is(c.to.tell(view::Take{9, *one(7)}), std::errc::no_buffer_space));
    }
    EXPECT_TRUE(co_await c.to.ask(view::Small{1}, 20s)); // the others go on
    const auto n = co_await c.to.ask(view::LetGo{}, 20s);
    EXPECT_TRUE(n && *n == 4);
    const auto b = one(8);
    EXPECT_TRUE(b);
    if (!b) co_return;
    auto again = co_await c.to.ask(view::Hold{*b}, 20s);
    for (int i = 0; i < 10'000 && is(again, std::errc::no_buffer_space); ++i) { // those before it are still on their way
      co_await sleep(1ms);
      again = co_await c.to.ask(view::Hold{*b}, 20s);
    }
    EXPECT_TRUE(again) << again.error().message();
  });
}
TEST_P(MsgBlob, WhatCouldNotBeSentIsNotLent) {
  const LinkOptions small{.max_message = 30'000, .ring = 64 * 1024};
  Server s(where, small, 256);
  Client c(s.address, small);
  ASSERT_TRUE(c.ready());
  BlobPool pool(size_t{150} * 32 * 1024, 150); // exactly enough for a round
  std::vector<Blob> all;
  const auto all_are_back = [&] {
    while (all.size() < 150) {
      auto b = pool.make(20'000, [&](std::span<std::byte> to) { fill(to, all.size()); });
      if (!b) return false;
      all.push_back(std::move(*b));
    }
    return true;
  };
  int sent = 0;
  int refused = 0;
  for (int round = 0; round < 3; ++round) {
    ASSERT_TRUE(eventually(all_are_back));
    hold_up(s.loop, 100ms);
    c.loop.run([&]() -> Task<void> {
      TaskGroup group;
      for (Blob &blob : std::exchange(all, {})) {
        group.spawn([](const Address<view::Api> &to, Blob b, int &yes, int &no) -> Task<Result<void>> {
          const uint64_t sum = sum_of(b.bytes());
          const auto r = co_await to.ask(view::Picture{.pixels = std::move(b), .name = std::string(20'000, 'x')}, 20s);
          EXPECT_TRUE(r ? r->sum == sum : is(r, std::errc::no_buffer_space));
          ++(r ? yes : no);
          co_return Result<void>{};
        }(c.to, std::move(blob), sent, refused));
      }
      EXPECT_TRUE(co_await group.join());
    });
  }
  EXPECT_GT(sent, 0);
  if (is_shm) EXPECT_GT(refused, 0); // the buffers of a socket may be large enough for all of them
  EXPECT_TRUE(eventually(all_are_back));
}

TEST_P(MsgBlob, TooLarge) {
  if (is_shm) return; // then the pool says so
  Server s(where, {.max_blobs = 1'000'000});
  Client c(s.address); // it learns the limit of the other side
  ASSERT_TRUE(c.ready());
  EXPECT_TRUE(is(c.to.tell(view::Take{1, a_blob(1'000'001, 1)}), std::errc::message_size));
  EXPECT_TRUE(c.to.ask_blocking(view::Hold{a_blob(1'000'000, 1)}, 20s));
}
// The other side says nothing more, and has the memory all the same if it does not look.
TEST_P(MsgBlob, WhatThePoolGivesBackIsGoneOnBothSides) {
  if (!is_shm) return;
  Server s(where);
  Client c(s.address);
  ASSERT_TRUE(c.ready());
  BlobPool pool;
  Blob b = *pool.make(5'000'000, kNothing);
  const size_t size = pool.reserved();
  EXPECT_EQ(mappings_of(size), 1U);
  ASSERT_TRUE(c.to.ask_blocking(view::Hold{b}, 20s));
  EXPECT_EQ(mappings_of(size), 2U);
  pool.trim();
  EXPECT_EQ(mappings_of(size), 2U); // both have it
  ASSERT_TRUE(c.to.ask_blocking(view::LetGo{}, 20s));
  b = Blob();
  pool.trim();
  EXPECT_EQ(pool.reserved(), 0U);
  EXPECT_TRUE(eventually([&] { return mappings_of(size) == 0; }));
}
TEST_P(MsgBlob, KeptLongerThanTheConnection) {
  Blob kept;
  const Blob b = a_blob(300'000, 4);
  {
    Server s(where);
    Client c(s.address);
    ASSERT_TRUE(c.ready());
    const auto r = c.to.ask_blocking(view::Picture{.id = 1, .pixels = b, .more = {}, .name = {}, .answer_with_it = true}, 20s);
    ASSERT_TRUE(r);
    kept = r->back;
  }
  EXPECT_TRUE(std::ranges::equal(kept.bytes(), b.bytes()));
}
TEST_P(MsgBlob, AnswersArriveBeforeTheEnd) {
  for (int round = 0; round < 10; ++round) {
    Server s(place(GetParam(), a_name()));
    Client c(s.address);
    ASSERT_TRUE(c.ready());
    c.loop.run([&]() -> Task<void> {
      TaskGroup all;
      int answered = 0;
      const auto one = [](Address<view::Api> to, int &n) -> Task<Result<void>> {
        const Blob b = a_blob(700'000, 3);
        const auto r = co_await to.ask(view::Picture{.id = 1, .pixels = b, .more = {}, .name = {}, .answer_with_it = true}, 20s);
        if (r && std::ranges::equal(r->back.bytes(), b.bytes())) ++n;
        co_return Result<void>{};
      };
      for (int i = 0; i < 10; ++i) all.spawn(one(c.to, answered));
      EXPECT_TRUE(co_await c.to.ask(view::Picture{.id = 2, .pixels = a_blob(20'000, 1), .more = {}, .name = {}}, 20s)); // so all before it have been answered
      s.door->close();
      (void)co_await all.join();
      EXPECT_EQ(answered, 10);
    });
  }
}
TEST_P(MsgBlob, AModuleThatIsAskedForLater) { // the connection had no need for a lane before
  Server s(where);
  Loop loop;
  auto link = Link::to(s.address);
  ASSERT_TRUE(link);
  loop.d.spawn_on(0, link->run());
  std::this_thread::sleep_for(20ms);
  const auto to = link->address<view::Api>("calc");
  loop.run([&]() -> Task<void> {
    EXPECT_TRUE(co_await link->ready(20s));
    const auto r = co_await to.ask(view::Hold{a_blob(500'000, 2)}, 20s);
    EXPECT_TRUE(r && *r == sum_of(a_blob(500'000, 2).bytes()));
  });
  link->close();
}
TEST_P(MsgBlob, NoFileStaysOpen) {
  {
    Server s(place(GetParam(), a_name())); // whatever is made only once
    Client c(s.address);
    ASSERT_TRUE(c.ready());
    EXPECT_TRUE(c.to.ask_blocking(view::Hold{a_blob(500'000, 2)}, 20s));
  }
  const size_t before = open_files();
  for (int i = 0; i < 10; ++i) {
    Server s(place(GetParam(), a_name()));
    Client c(s.address);
    ASSERT_TRUE(c.ready());
    EXPECT_TRUE(c.to.ask_blocking(view::Hold{a_blob(500'000, 2)}, 20s));
  }
  EXPECT_LE(open_files(), before + 2);
}
TEST_P(MsgBlob, FromTheKilledAllComesBack) {
  if (!is_shm) return;
  BlobPool pool(4 << 20);
  for (int round = 0; round < 3; ++round) {
    const pid_t child = ::fork();
    if (child == 0) {
      Dispatcher d(1);
      View v;
      Inbox<view::Api> box(64);
      auto door = Door::listen(where);
      if (!door) ::_exit(3);
      door->open("calc", box.address());
      d.spawn_on(0, box.serve(v));
      d.spawn_on(0, door->serve());
      d.run();
      ::_exit(0);
    }
    Client c(where);
    ASSERT_TRUE(c.ready());
    const auto make = [&] { return pool.make(1'000'000, [](std::span<std::byte> to) { fill(to, 1); }); };
    for (int i = 0; i < 4; ++i) {
      auto b = make();
      ASSERT_TRUE(b) << round << " " << i;
      EXPECT_TRUE(c.to.ask_blocking(view::Hold{std::move(*b)}, 20s));
    }
    EXPECT_FALSE(make());
    ::kill(child, SIGKILL);
    int status = 0;
    ::waitpid(child, &status, 0);
    EXPECT_TRUE(eventually([&] { return make().has_value(); }));
  }
}
TEST_P(MsgBlob, SmallOnesNeedNotWait) {
  Server s(where, {.dead_after = 60s}); // it adds up all the bytes in its loop
  Client c(s.address, {.dead_after = 60s});
  ASSERT_TRUE(c.ready());
  const Blob b = a_blob(200'000'000, 1); // not in the loop: it may take so long that the server gives the client up
  c.loop.run([&]() -> Task<void> {
    int last = 0;
    auto large = [](Address<view::Api> to, Blob x, int &at, int &n) -> Task<Result<void>> {
      const auto r = co_await to.ask(view::Hold{std::move(x)}, 30s);
      EXPECT_TRUE(r) << (r ? "" : r.error().message()) << " after " << n;
      at = n;
      co_return Result<void>{};
    };
    int n = 0;
    TaskGroup all;
    if (!is_shm) all.spawn(large(c.to, b, last, n));
    for (; n < 200; ++n) {
      const auto r = co_await c.to.ask(view::Small{n}, 20s);
      if (r) continue;
      ADD_FAILURE() << n << ": " << r.error().message();
      break;
    }
    (void)co_await all.join();
    if (!is_shm) EXPECT_GT(last, 20); // many small ones have come and gone before it
  });
}
