// What only the reactor with io_uring has: transfers with registered buffers, and with groups of them.

#include <gtest/gtest.h>
#include <qbuem/core/platform_reactor.hpp>

#ifdef QBUEM_HAS_IOURING

#include <qbuem/core/io_uring_reactor.hpp>

#include <array>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <memory>
#include <random>
#include <stdexcept>
#include <string>
#include <sys/socket.h>
#include <system_error>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

using namespace qbuem;

namespace {

class Uring : public testing::Test {
protected:
  void SetUp() override {
    try {
      r = std::make_unique<IOUringReactor>();
    } catch (const std::system_error &e) {
      GTEST_SKIP() << "io_uring is not available here: " << e.what();
    }
    ASSERT_EQ(::socketpair(AF_UNIX, SOCK_STREAM, 0, s.data()), 0);
  }
  void TearDown() override {
    r.reset();
    for (const int fd : s)
      if (fd >= 0) ::close(fd);
  }
  template <typename F>
  bool pump(F done) const {
    for (const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(5); !done();) {
      if (std::chrono::steady_clock::now() > end) return false;
      EXPECT_TRUE(r->poll(5));
    }
    return true;
  }
  void put(std::string_view text) const { EXPECT_EQ(::send(s[1], text.data(), text.size(), 0), static_cast<ssize_t>(text.size())); }

  /// Receive one, and say what came.
  struct Got {
    int result = 1 << 30;
    uint16_t id = 0;
    void *at = nullptr;
    [[nodiscard]] std::string text() const { return result > 0 ? std::string(static_cast<char *>(at), static_cast<size_t>(result)) : ""; }
  };
  Got receive(uint16_t group) {
    Got g;
    EXPECT_TRUE(r->recv_buffered(s[0], group, [&g](int n, uint16_t id, void *at) { g = {n, id, at}; }));
    EXPECT_TRUE(pump([&] { return g.result != 1 << 30; }));
    return g;
  }

  std::unique_ptr<IOUringReactor> r;
  std::array<int, 2> s{-1, -1};
};

TEST_F(Uring, FixedBuffersAndFiles) {
  std::array<char, 24> path{"/tmp/qbuem_uring_XXXXXX"};
  const int file = ::mkstemp(path.data());
  ASSERT_GE(file, 0);
  ::unlink(path.data());
  std::vector<std::byte> a(8192);
  std::vector<std::byte> b(4096);
  const std::array<iovec, 2> buffers{{{a.data(), a.size()}, {b.data(), b.size()}}};
  ASSERT_TRUE(r->register_fixed_buffers(buffers));
  EXPECT_EQ(r->fixed_buffer_count(), 2U);
  EXPECT_FALSE(r->register_fixed_buffers(buffers)) << "there are some";
  EXPECT_EQ(r->fixed_buffer_count(), 2U);

  std::mt19937 rng(1); // NOLINT(cert-msc51-cpp)
  for (auto &x : a) x = static_cast<std::byte>(rng());
  int written = 0;
  int read = 0;
  ASSERT_TRUE(r->write_fixed(file, 0, a, 100, [&](int n) { written = n; }));
  ASSERT_TRUE(pump([&] { return written != 0; }));
  ASSERT_EQ(written, 8192);
  ASSERT_TRUE(r->read_fixed(file, 1, std::span(b).subspan(96), 100 + 1000, [&](int n) { read = n; }));
  ASSERT_TRUE(pump([&] { return read != 0; }));
  ASSERT_EQ(read, 4000);
  EXPECT_EQ(std::memcmp(b.data() + 96, a.data() + 1000, 4000), 0);

  // Errors come with the callback.
  std::array<int, 3> bad{};
  ASSERT_TRUE(r->read_fixed(file, 1, a, 0, [&](int n) { bad[0] = n; }));      // of another buffer
  ASSERT_TRUE(r->read_fixed(file, 7, b, 0, [&](int n) { bad[1] = n; }));      // no such
  ASSERT_TRUE(r->write_fixed(-1, 0, a, 0, [&](int n) { bad[2] = n; }));
  ASSERT_TRUE(pump([&] { return bad[0] != 0 && bad[1] != 0 && bad[2] != 0; }));
  EXPECT_EQ(bad, (std::array<int, 3>{-EFAULT, -EFAULT, -EBADF}));

  // Sockets, and at the end.
  put("hello");
  read = 0;
  ASSERT_TRUE(r->read_fixed(s[0], 1, b, -1, [&](int n) { read = n; }));
  ASSERT_TRUE(pump([&] { return read != 0; }));
  EXPECT_EQ(std::string_view(reinterpret_cast<char *>(b.data()), 5), "hello");
  ::close(std::exchange(s[1], -1));
  read = 1;
  ASSERT_TRUE(r->read_fixed(s[0], 1, b, -1, [&](int n) { read = n; }));
  ASSERT_TRUE(pump([&] { return read != 1; }));
  EXPECT_EQ(read, 0);

  r->unregister_fixed_buffers();
  EXPECT_EQ(r->fixed_buffer_count(), 0U);
  r->unregister_fixed_buffers();
  EXPECT_TRUE(r->register_fixed_buffers(std::span(buffers).first(1)));
  ::close(file);
}

// More than the queue has room for, begun by callbacks as well.
TEST_F(Uring, ManyAtOnce) {
  std::array<char, 24> path{"/tmp/qbuem_uring_XXXXXX"};
  const int file = ::mkstemp(path.data());
  ::unlink(path.data());
  constexpr size_t kMany = 1000;
  std::vector<uint64_t> out(kMany);
  std::vector<uint64_t> in(kMany);
  for (size_t i = 0; i < kMany; ++i) out[i] = i * i;
  const std::array<iovec, 2> buffers{{{out.data(), kMany * 8}, {in.data(), kMany * 8}}};
  ASSERT_TRUE(r->register_fixed_buffers(buffers));
  size_t done = 0;
  for (size_t i = 0; i < kMany; ++i)
    ASSERT_TRUE(r->write_fixed(file, 0, std::as_bytes(std::span(out).subspan(i, 1)), static_cast<int64_t>(i * 8), [&, i](int n) {
      EXPECT_EQ(n, 8);
      EXPECT_TRUE(r->read_fixed(file, 1, std::as_writable_bytes(std::span(in).subspan(i, 1)), static_cast<int64_t>(i * 8), [&](int m) {
        EXPECT_EQ(m, 8);
        ++done;
      }));
    }));
  EXPECT_TRUE(pump([&] { return done == kMany; }));
  EXPECT_EQ(in, out);
  ::close(file);
}

TEST_F(Uring, GroupsOfBuffers) {
  EXPECT_EQ(r->register_buf_ring(3, 64, 3).error(), std::errc::invalid_argument) << "no power of two";
  EXPECT_EQ(r->register_buf_ring(3, 0, 4).error(), std::errc::invalid_argument);
  EXPECT_EQ(r->register_buf_ring(3, 64, 65536).error(), std::errc::invalid_argument);
  EXPECT_FALSE(r->recv_buffered(s[0], 3, [](int, uint16_t, void *) {})) << "no such group";
  ASSERT_TRUE(r->register_buf_ring(3, 64, 4));
  EXPECT_EQ(r->register_buf_ring(3, 64, 4).error(), std::errc::file_exists);

  // Longer than one: the rest comes with the next.
  const std::string text = std::string(64, 'a') + "bcd";
  put(text);
  const Got one = receive(3);
  const Got two = receive(3);
  EXPECT_EQ(one.text() + two.text(), text);
  EXPECT_NE(one.id, two.id);
  r->return_buf_to_ring(3, one.id);
  r->return_buf_to_ring(3, two.id);

  // All are lent: what has arrived waits.
  std::vector<Got> lent;
  for (int i = 0; i < 4; ++i) {
    put(std::to_string(i));
    lent.push_back(receive(3));
    EXPECT_EQ(lent.back().text(), std::to_string(i));
  }
  put("4");
  EXPECT_EQ(receive(3).result, -ENOBUFS);
  for (int i = 0; i < 4; ++i) EXPECT_EQ(lent[static_cast<size_t>(i)].text(), std::to_string(i)) << "nobody wrote over it";
  r->return_buf_to_ring(3, lent[2].id);
  r->return_buf_to_ring(3, lent[2].id); // twice, and nonsense
  r->return_buf_to_ring(3, 999);
  r->return_buf_to_ring(9, 0);
  EXPECT_EQ(receive(3).text(), "4");
  put("5");
  EXPECT_EQ(receive(3).result, -ENOBUFS) << "there was only one";
  r->return_buf_to_ring(3, lent[0].id);
  EXPECT_EQ(receive(3).text(), "5");

  r->return_buf_to_ring(3, lent[1].id);
  ::shutdown(s[1], SHUT_WR);
  for (int i = 0; i < 10; ++i) { // the end takes no buffer away
    const Got g = receive(3);
    EXPECT_EQ(g.result, 0);
    EXPECT_EQ(g.at, nullptr);
  }
}

// Two connections, thousands of messages, few buffers.
TEST_F(Uring, BuffersGoRound) {
  ASSERT_TRUE(r->register_buf_ring(1, 100, 8));
  constexpr size_t kBytes = 1 << 20;
  std::string sent(kBytes, '\0');
  std::mt19937 rng(2); // NOLINT(cert-msc51-cpp)
  for (char &c : sent) c = static_cast<char>(rng());
  std::thread writer([&] {
    for (size_t at = 0; at < kBytes;) at += static_cast<size_t>(std::max<ssize_t>(0, ::send(s[1], sent.data() + at, std::min<size_t>(kBytes - at, 1 + at % 5000), 0)));
    ::shutdown(s[1], SHUT_WR);
  });
  std::string got;
  bool end = false;
  struct Reader {
    IOUringReactor &r;
    int fd;
    std::string &got;
    bool &end;
    void next() {
      EXPECT_TRUE(r.recv_buffered(fd, 1, [this](int n, uint16_t id, void *at) {
        EXPECT_GE(n, 0);
        if (n <= 0) return void(end = true);
        got.append(static_cast<char *>(at), static_cast<size_t>(n));
        r.return_buf_to_ring(1, id);
        next();
      }));
    }
  } reader{*r, s[0], got, end};
  reader.next();
  EXPECT_TRUE(pump([&] { return end; }));
  writer.join();
  EXPECT_TRUE(got == sent);
}

TEST_F(Uring, UnregisteredWhileSomethingWaits) {
  ASSERT_TRUE(r->register_buf_ring(1, 64, 2));
  Got g;
  ASSERT_TRUE(r->recv_buffered(s[0], 1, [&](int n, uint16_t id, void *at) { g = {n, id, at}; }));
  ASSERT_TRUE(r->poll(0)); // it is under way
  r->unregister_buf_ring(1);
  r->unregister_buf_ring(1);
  ASSERT_TRUE(r->register_buf_ring(1, 16, 2)); // another one with that number
  put("x");
  EXPECT_TRUE(pump([&] { return g.result != 1 << 30; }));
  if (g.at == nullptr) EXPECT_LT(g.result, 0); // never bytes without a place where they are
  else EXPECT_EQ(g.text(), "x");
}

TEST_F(Uring, DestroyedWhileSomethingWaits) {
  ASSERT_TRUE(r->register_buf_ring(1, 64, 2));
  const auto kept = std::make_shared<int>(1);
  ASSERT_TRUE(r->recv_buffered(s[0], 1, [kept](int, uint16_t, void *) { ADD_FAILURE(); }));
  ASSERT_TRUE(r->poll(0));
  r.reset();
  EXPECT_EQ(kept.use_count(), 1) << "the callback is gone, too";
}

// They count like events: poll() returns after them, however long it may wait.
TEST_F(Uring, PollReturnsAfterACallback) {
  ASSERT_TRUE(r->register_buf_ring(1, 64, 2));
  for (const auto busy : {std::chrono::nanoseconds(0), std::chrono::nanoseconds(1'000'000)}) {
    r->set_busy_poll(busy);
    for (int i = 0; i < 100; ++i) {
      Got g;
      if (i % 2 == 0) put("x");
      ASSERT_TRUE(r->recv_buffered(s[0], 1, [&](int n, uint16_t id, void *at) {
        g = {n, id, at};
        r->return_buf_to_ring(1, id);
      }));
      if (i % 2 != 0) {
        ASSERT_TRUE(r->poll(0));
        put("x");
      }
      while (g.result == 1 << 30) EXPECT_GE(r->poll(-1).value_or(-1), 0);
      EXPECT_EQ(g.result, 1);
    }
  }
}

// One that throws does not take the others with it, and posting from a callback wakes nobody up.
TEST_F(Uring, CallbacksThatThrow) {
  std::vector<std::byte> a(8);
  const std::array<iovec, 1> buffers{{{a.data(), a.size()}}};
  ASSERT_TRUE(r->register_fixed_buffers(buffers));
  int called = 0;
  bool posted = false;
  for (int i = 0; i < 5; ++i)
    ASSERT_TRUE(r->write_fixed(s[1], 0, a, -1, [&, i](int n) {
      EXPECT_EQ(n, 8);
      ++called;
      r->post([&] { posted = true; });
      if (i % 2 == 0) throw std::runtime_error("no");
    }));
  int thrown = 0;
  for (int i = 0; i < 100 && (called < 5 || !posted); ++i) {
    try {
      EXPECT_TRUE(r->poll(5));
    } catch (const std::runtime_error &) {
      ++thrown;
    }
  }
  EXPECT_EQ(called, 5);
  EXPECT_EQ(thrown, 3);
  EXPECT_TRUE(posted);
}

// Another thread goes on with the loop, with a ring of its own.
TEST_F(Uring, MovesToAnotherThread) {
  std::vector<std::byte> a(64);
  const std::array<iovec, 1> buffers{{{a.data(), a.size()}}};
  ASSERT_TRUE(r->register_fixed_buffers(buffers));
  ASSERT_TRUE(r->register_buf_ring(1, 64, 2));
  put("here");
  const Got mine = receive(1);
  EXPECT_EQ(mine.text(), "here");
  Got waiting;
  int events = 0;
  ASSERT_TRUE(r->recv_buffered(s[1], 1, [&](int n, uint16_t id, void *at) { waiting = {n, id, at}; }));
  ASSERT_TRUE(r->register_event(s[0], EventType::Read, [&](int) { ++events; }));
  ASSERT_TRUE(r->poll(0));
  std::thread([&] {
    ASSERT_TRUE(pump([&] { return waiting.result != 1 << 30; }));
    EXPECT_EQ(waiting.result, -ECANCELED);
    put("there");
    EXPECT_TRUE(pump([&] { return events > 0; }));
    EXPECT_TRUE(r->unregister_event(s[0], EventType::Read));
    const Got next = receive(1);
    EXPECT_EQ(next.text(), "there");
    EXPECT_NE(next.id, mine.id) << "that one is still lent";
    EXPECT_EQ(mine.text(), "here");
    put("more");
    EXPECT_EQ(receive(1).result, -ENOBUFS);
    r->return_buf_to_ring(1, mine.id);
    EXPECT_EQ(receive(1).text(), "more");
    int written = 0;
    std::memcpy(a.data(), "fixed", 5);
    EXPECT_TRUE(r->write_fixed(s[0], 0, std::span(a).first(5), -1, [&](int n) { written = n; }));
    EXPECT_TRUE(pump([&] { return written != 0; }));
    EXPECT_EQ(written, 5);
  }).join();
}

} // namespace

#else
TEST(Uring, IsNotPartOfThisBuild) { GTEST_SKIP(); }
#endif
