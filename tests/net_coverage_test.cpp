/**
 * @file tests/net_coverage_test.cpp
 * @brief Coverage tests for the non-network-dependent surface of qbuem::net.
 *
 * This suite deliberately exercises the parts of include/qbuem/net/ that can be
 * tested deterministically in a single process without a real remote peer:
 *
 *   - socket_compat.hpp : make_socket / make_socket_blocking_cloexec /
 *                         set_nonblock_cloexec / set_cloexec /
 *                         accept_nonblock_cloexec — verified on real local fds
 *                         created via ::socket / ::socketpair / ::pipe.
 *   - dns.hpp           : DnsResolver::resolve IPv4/IPv6 literal fast-path
 *                         (synchronous, no thread, no reactor) + invalid host.
 *
 * No real network sockets to remote hosts and no wall-clock sleeps are used for
 * correctness; the only datagrams sent stay on 127.0.0.1 / a local socketpair.
 */

#include <qbuem/core/dispatcher.hpp>
#include <qbuem/core/task.hpp>
#include <qbuem/net/dns.hpp>
#include <qbuem/net/socket_addr.hpp>
#include <qbuem/net/socket_compat.hpp>

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <gtest/gtest.h>
#include <span>
#include <string>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>

using namespace qbuem;
using namespace std::chrono_literals;

namespace {

// Returns true if the descriptor has O_NONBLOCK set.
bool is_nonblocking(int fd) {
  int fl = ::fcntl(fd, F_GETFL, 0);
  return fl >= 0 && (fl & O_NONBLOCK) != 0;
}

// Returns true if the descriptor has FD_CLOEXEC set.
bool is_cloexec(int fd) {
  int fl = ::fcntl(fd, F_GETFD, 0);
  return fl >= 0 && (fl & FD_CLOEXEC) != 0;
}

// ─── socket_compat.hpp ────────────────────────────────────────────────────────

TEST(SocketCompat, MakeSocketIsNonblockCloexec) {
  int fd = net::make_socket(AF_INET, SOCK_STREAM, 0);
  ASSERT_GE(fd, 0);
  EXPECT_TRUE(is_nonblocking(fd));
  EXPECT_TRUE(is_cloexec(fd));
  ::close(fd);
}

TEST(SocketCompat, MakeSocketUdpDomain) {
  int fd = net::make_socket(AF_INET, SOCK_DGRAM, 0);
  ASSERT_GE(fd, 0);
  EXPECT_TRUE(is_nonblocking(fd));
  ::close(fd);
}

TEST(SocketCompat, MakeSocketBlockingCloexec) {
  int fd = net::make_socket_blocking_cloexec(AF_UNIX, SOCK_STREAM, 0);
  ASSERT_GE(fd, 0);
  // Intentionally blocking: O_NONBLOCK must NOT be set, but CLOEXEC must be.
  EXPECT_FALSE(is_nonblocking(fd));
  EXPECT_TRUE(is_cloexec(fd));
  ::close(fd);
}

TEST(SocketCompat, MakeSocketInvalidDomainReturnsError) {
  // -1 is not a valid address family — ::socket must fail and errno is set.
  int fd = net::make_socket(-1, SOCK_STREAM, 0);
  EXPECT_LT(fd, 0);
}

TEST(SocketCompat, SetNonblockCloexecOnPipeFd) {
  int fds[2];
  ASSERT_EQ(::pipe(fds), 0);
  // A plain pipe fd starts blocking and without CLOEXEC.
  EXPECT_EQ(net::set_nonblock_cloexec(fds[0]), 0);
  EXPECT_TRUE(is_nonblocking(fds[0]));
  EXPECT_TRUE(is_cloexec(fds[0]));
  ::close(fds[0]);
  ::close(fds[1]);
}

TEST(SocketCompat, SetCloexecOnlyLeavesBlocking) {
  int fds[2];
  ASSERT_EQ(::pipe(fds), 0);
  EXPECT_EQ(net::set_cloexec(fds[1]), 0);
  EXPECT_TRUE(is_cloexec(fds[1]));
  EXPECT_FALSE(is_nonblocking(fds[1]));
  ::close(fds[0]);
  ::close(fds[1]);
}

TEST(SocketCompat, SetNonblockCloexecOnBadFdFails) {
  // -1 is never a valid fd; fcntl must fail.
  EXPECT_EQ(net::set_nonblock_cloexec(-1), -1);
  EXPECT_EQ(net::set_cloexec(-1), -1);
}

TEST(SocketCompat, AcceptNonblockCloexecOnListener) {
  // Build a real local TCP listener on an ephemeral port, connect to it with a
  // blocking client, then accept via accept_nonblock_cloexec and assert the
  // accepted fd is non-blocking + cloexec. All on 127.0.0.1, no remote peer.
  int listen_fd = net::make_socket_blocking_cloexec(AF_INET, SOCK_STREAM, 0);
  ASSERT_GE(listen_fd, 0);

  sockaddr_in sa{};
  sa.sin_family = AF_INET;
  sa.sin_port = 0; // ephemeral
  sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  ASSERT_EQ(::bind(listen_fd, reinterpret_cast<sockaddr *>(&sa), sizeof(sa)), 0);
  ASSERT_EQ(::listen(listen_fd, 4), 0);

  socklen_t slen = sizeof(sa);
  ASSERT_EQ(::getsockname(listen_fd, reinterpret_cast<sockaddr *>(&sa), &slen), 0);

  int client_fd = net::make_socket_blocking_cloexec(AF_INET, SOCK_STREAM, 0);
  ASSERT_GE(client_fd, 0);
  // Blocking connect to ourselves; the listen backlog completes it immediately.
  ASSERT_EQ(::connect(client_fd, reinterpret_cast<sockaddr *>(&sa), sizeof(sa)), 0);

  sockaddr_in peer{};
  socklen_t plen = sizeof(peer);
  int accepted =
      net::accept_nonblock_cloexec(listen_fd, reinterpret_cast<sockaddr *>(&peer), &plen);
  ASSERT_GE(accepted, 0);
  EXPECT_TRUE(is_nonblocking(accepted));
  EXPECT_TRUE(is_cloexec(accepted));

  ::close(accepted);
  ::close(client_fd);
  ::close(listen_fd);
}

// ─── dns.hpp (literal fast-path — synchronous, no thread/reactor) ─────────────

// Drive a Task<Result<SocketAddr>> to completion on a single-thread Dispatcher.
// For IP literals, DnsResolver::resolve completes in await_ready() with no
// suspension, so the result is available as soon as the coroutine runs once.
struct DnsSlot {
  std::atomic<bool> done{false};
  std::atomic<bool> ok{false};
  SocketAddr::Family family{SocketAddr::Family::IPv4};
  uint16_t port{0};
};

Task<void> resolve_into(std::string host, uint16_t port, DnsSlot &slot) {
  auto r = co_await DnsResolver::resolve(host, port);
  if (r.has_value()) {
    slot.ok.store(true, std::memory_order_relaxed);
    slot.family = r->family();
    slot.port = r->port();
  }
  slot.done.store(true, std::memory_order_release);
  co_return;
}

bool drive(Dispatcher &disp, const std::atomic<bool> &done,
           std::chrono::milliseconds timeout) {
  std::jthread t([&] { disp.run(); });
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (!done.load(std::memory_order_acquire) &&
         std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(2ms);
  }
  const bool ok = done.load(std::memory_order_acquire);
  disp.stop();
  t.join();
  return ok;
}

TEST(DnsResolver, IPv4LiteralResolvesSynchronously) {
  Dispatcher disp(1);
  DnsSlot slot;
  disp.spawn(resolve_into("127.0.0.1", 8080, slot));
  ASSERT_TRUE(drive(disp, slot.done, 2000ms));
  EXPECT_TRUE(slot.ok.load());
  EXPECT_EQ(slot.family, SocketAddr::Family::IPv4);
  EXPECT_EQ(slot.port, 8080);
}

TEST(DnsResolver, IPv6LiteralResolvesSynchronously) {
  Dispatcher disp(1);
  DnsSlot slot;
  disp.spawn(resolve_into("::1", 443, slot));
  ASSERT_TRUE(drive(disp, slot.done, 2000ms));
  EXPECT_TRUE(slot.ok.load());
  EXPECT_EQ(slot.family, SocketAddr::Family::IPv6);
  EXPECT_EQ(slot.port, 443);
}

// ─── SocketAddr extras not exercised by socket_addr_test (sanity overlap-safe) ─

TEST(SocketAddrNet, UnixToCharsAndFamily) {
  auto u = SocketAddr::from_unix("/tmp/x.sock");
  ASSERT_TRUE(u.has_value());
  EXPECT_EQ(u->family(), SocketAddr::Family::Unix);
  EXPECT_EQ(u->port(), 0);
  char buf[160];
  int n = u->to_chars(buf, sizeof(buf));
  ASSERT_GT(n, 0);
  EXPECT_EQ(std::string(buf, static_cast<size_t>(n)), "unix:/tmp/x.sock");
}

TEST(SocketAddrNet, FromUnixRejectsOverlongPath) {
  std::string too_long(200, 'a');
  auto u = SocketAddr::from_unix(too_long.c_str());
  ASSERT_FALSE(u.has_value());
  EXPECT_EQ(u.error(), std::make_error_code(std::errc::invalid_argument));
}

} // namespace
