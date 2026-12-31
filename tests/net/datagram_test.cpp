// UDP, multicast and Unix domain sockets, with each reactor.

#include "test.hpp"
#include "quiet_port.hpp"

#include "reactor_kinds.hpp"

#include <qbuem/core/cancel.hpp>
#include <qbuem/net/fd_passing.hpp>
#include <qbuem/net/tcp_listener.hpp>
#include <qbuem/net/tcp_stream.hpp>
#include <qbuem/net/udp_socket.hpp>
#include <qbuem/net/unix_socket.hpp>
#include <qbuem/transport/plain_transport.hpp>

#include <fstream>
#include <ifaddrs.h>
#include <iostream>
#include <memory>
#include <net/if.h>
#include <string>
#include <sys/socket.h>

using namespace qbuem;
using namespace std::chrono_literals;

#define CO_ASSERT(x)       \
  if (!(x)) {              \
    ADD_FAILURE() << #x;   \
    co_return;             \
  }

struct qbuem::TcpStreamTest {
  static Result<TcpStream> unless_to_itself(TcpStream s) { return TcpStream::unless_to_itself(std::move(s)); }
};

namespace {

std::span<const std::byte> bytes(std::string_view s) { return std::as_bytes(std::span(s)); }
std::string text(std::span<const std::byte> b) { return {reinterpret_cast<const char *>(b.data()), b.size()}; }

class Net : public testing::TestWithParam<NamedReactor> {
protected:
  std::unique_ptr<Reactor> reactor = make_reactor(GetParam().second);
  std::string path = "/tmp/qbuem_unix_" + std::to_string(::getpid()) + ".sock";
  void SetUp() override { Reactor::set_current(reactor.get()); }
  void TearDown() override {
    ::unlink(path.c_str());
    reactor.reset();
    Reactor::set_current(nullptr);
  }
  template <typename T>
  T run(Task<T> t) {
    t.resume();
    const auto end = std::chrono::steady_clock::now() + 10s;
    while (!t.await_ready() && std::chrono::steady_clock::now() < end) (void)reactor->poll(10);
    EXPECT_TRUE(t.await_ready());
    return t.await_resume();
  }
  static UdpSocket local() { return std::move(*UdpSocket::bind(*SocketAddr::from_ipv4("127.0.0.1", 0))); }
};

// ── UDP ──────────────────────────────────────────────────────────────────────

TEST_P(Net, UdpOneAtATime) {
  run([]() -> Task<void> {
    auto a = local();
    auto b = local();
    const auto to = *b.local_address();
    std::array<std::byte, 16> buffer{};
    for (const std::string_view s : {"hello", "", "0123456789abcdef", "0123456789abcdefg"}) {
      auto n = co_await a.send_to(bytes(s), to);
      CO_ASSERT(n);
      EXPECT_EQ(*n, s.size());
      auto r = co_await b.recv_from(buffer);
      CO_ASSERT(r);
      EXPECT_EQ(text(std::span(buffer).first(r->size)), s.substr(0, 16));
      EXPECT_EQ(r->truncated, s.size() > 16);
      EXPECT_EQ(r->from.port(), a.local_address()->port());
    }
    // It waits for one that comes later.
    Task<Result<UdpReceived>> later = b.recv_from(buffer);
    later.resume();
    co_await sleep(5);
    EXPECT_FALSE(later.await_ready());
    (void)co_await a.send_to(bytes("late"), to);
    auto r = co_await later;
    CO_ASSERT(r);
    EXPECT_EQ(r->size, 4U);
    EXPECT_EQ((co_await with_timeout(b.recv_from(buffer), 5ms)).error(), std::errc::timed_out);
    EXPECT_EQ((co_await a.send_to(bytes("x"), *SocketAddr::from_unix("/tmp/x"))).error(), std::errc::address_family_not_supported);
    const std::string big(70'000, 'x');
    EXPECT_EQ((co_await a.send_to(bytes(big), to)).error(), std::errc::message_size);
  }());
}

TEST_P(Net, UdpBatches) {
  run([]() -> Task<void> {
    auto a = local();
    auto b = local();
    const auto to = *b.local_address();
    std::vector<std::string> texts;
    for (int i = 0; i < 40; ++i) texts.push_back(std::string(static_cast<size_t>(i) * 3, static_cast<char>('A' + i)));
    UdpSendBatch<40> out;
    for (const auto &t : texts) EXPECT_TRUE(out.add(bytes(t), to));
    EXPECT_FALSE(out.add(bytes("full"), to));
    auto n = co_await a.send_batch(out);
    CO_ASSERT(n);
    EXPECT_EQ(*n, 40U);

    auto in = std::make_unique<UdpRecvBatch<16, 100>>();
    size_t got = 0;
    while (got < 40) {
      auto r = co_await with_timeout(b.recv_batch(*in), 2s);
      CO_ASSERT(r);
      EXPECT_EQ(*r, in->size());
      EXPECT_FALSE(in->empty());
      for (size_t i = 0; i < in->size(); ++i, ++got) {
        EXPECT_EQ(text((*in)[i]), texts[got].substr(0, 100));
        EXPECT_EQ(in->truncated(i), texts[got].size() > 100);
        EXPECT_EQ(in->from(i).port(), a.local_address()->port());
      }
    }
    out.clear();
    EXPECT_TRUE(out.empty());
    n = co_await a.send_batch(out);
    CO_ASSERT(n);
    EXPECT_EQ(*n, 0U);
    EXPECT_FALSE(out.add(bytes("x"), *SocketAddr::from_unix("/tmp/x")));
  }());
}

TEST(UdpSocket, APortBelongsToOneUnlessShared) {
  auto a = UdpSocket::bind(*SocketAddr::from_ipv4("127.0.0.1", 0));
  ASSERT_TRUE(a);
  EXPECT_EQ(UdpSocket::bind(*a->local_address()).error(), std::errc::address_in_use);
  auto b = UdpSocket::bind(*SocketAddr::from_ipv4("127.0.0.1", 0), {.reuse_port = true, .receive_buffer = 1 << 18});
  ASSERT_TRUE(b);
  EXPECT_TRUE(UdpSocket::bind(*b->local_address(), {.reuse_port = true}));
  const int fd = a->fd();
  UdpSocket moved = std::move(*a);
  EXPECT_EQ(moved.fd(), fd);
  moved = UdpSocket{};
  EXPECT_EQ(::fcntl(fd, F_GETFD), -1);
}

/// macOS does not give back what is sent to a group over lo0, so there it takes a real interface.
/// Nothing leaves the machine: the hop limit is 0.
std::string interface_for_multicast() {
#ifdef __APPLE__
  std::string name;
  ifaddrs *all = nullptr;
  if (::getifaddrs(&all) != 0) return name;
  constexpr unsigned kNeeded = IFF_UP | IFF_RUNNING | IFF_MULTICAST;
  for (const ifaddrs *i = all; i != nullptr && name.empty(); i = i->ifa_next)
    if (i->ifa_addr != nullptr && i->ifa_addr->sa_family == AF_INET && (i->ifa_flags & kNeeded) == kNeeded &&
        (i->ifa_flags & (IFF_LOOPBACK | IFF_POINTOPOINT)) == 0)
      name = i->ifa_name;
  ::freeifaddrs(all);
  return name;
#else
  return "lo";
#endif
}

TEST_P(Net, Multicast) {
  const std::string interface = interface_for_multicast();
  if (interface.empty()) SKIP_TEST() << "no interface that can do it";
  run([](std::string lo) -> Task<void> {
    auto first = UdpSocket::multicast_receiver(*SocketAddr::from_ipv4("239.255.7.1", 0), lo);
    CO_ASSERT(first);
    const uint16_t port = first->local_address()->port();
    const auto group = *SocketAddr::from_ipv4("239.255.7.1", port);
    const auto other_group = *SocketAddr::from_ipv4("239.255.7.2", port);
    auto second = UdpSocket::multicast_receiver(group, lo);
    CO_ASSERT(second);
    auto elsewhere = UdpSocket::multicast_receiver(other_group, lo);
    CO_ASSERT(elsewhere);
    auto sender = std::move(*UdpSocket::bind(*SocketAddr::from_ipv4("0.0.0.0", 0)));
    EXPECT_TRUE(sender.set_multicast_interface(lo));
    EXPECT_TRUE(sender.set_multicast_hops(0));
    const auto sent = co_await sender.send_to(bytes("tick"), group);
#ifdef __APPLE__ // which lets a program use the local network only if the user agrees
    if (!sent && sent.error() == std::errc::host_unreachable) {
      std::cout << "[          ] macOS does not let this program send to a group\n";
      co_return;
    }
#endif
    if (!sent) ADD_FAILURE() << sent.error().message();
    CO_ASSERT(sent);
    std::array<std::byte, 32> buffer{};
    for (UdpSocket *s : {&*first, &*second}) {
      auto r = co_await with_timeout(s->recv_from(buffer), 2s);
      CO_ASSERT(r);
      EXPECT_EQ(text(std::span(buffer).first(r->size)), "tick");
    }
    EXPECT_FALSE(co_await with_timeout(elsewhere->recv_from(buffer), 20ms)) << "it is in another group";
    EXPECT_TRUE(second->leave(group, lo));
    EXPECT_FALSE(second->leave(group, lo));
    CO_ASSERT(co_await sender.send_to(bytes("tock"), group));
    EXPECT_TRUE(co_await with_timeout(first->recv_from(buffer), 2s));
    EXPECT_FALSE(co_await with_timeout(second->recv_from(buffer), 20ms));
    EXPECT_TRUE(sender.set_multicast_loopback(false));
    int on = -1;
    socklen_t size = sizeof(on);
    EXPECT_EQ(::getsockopt(sender.fd(), IPPROTO_IP, IP_MULTICAST_LOOP, &on, &size), 0);
    EXPECT_EQ(on, 0);

    EXPECT_EQ(first->join(other_group, "nosuchif0").error(), std::errc::no_such_device);
    EXPECT_EQ(sender.set_multicast_interface("a-name-that-is-much-too-long").error(), std::errc::no_such_device);
    EXPECT_FALSE(sender.set_multicast_hops(256));
    EXPECT_FALSE(sender.set_multicast_hops(-1));
    EXPECT_FALSE(first->join(*SocketAddr::from_ipv4("127.0.0.1", 0), lo)) << "no group";
  }(interface));
}

TEST(UdpSocket, MulticastOptionsOfIpv6) {
  auto s = UdpSocket::bind(*SocketAddr::from_ipv6("::", 0));
  if (!s) SKIP_TEST() << "no IPv6 here";
  EXPECT_TRUE(s->set_multicast_hops(3));
  EXPECT_TRUE(s->set_multicast_loopback(false));
  int hops = 0;
  socklen_t n = sizeof(hops);
  ASSERT_EQ(::getsockopt(s->fd(), IPPROTO_IPV6, IPV6_MULTICAST_HOPS, &hops, &n), 0);
  EXPECT_EQ(hops, 3);
}

// Such an address means nothing without its interface: an answer would not find the way.
TEST_P(Net, LinkLocalPeersGetAnswers) {
#ifndef __APPLE__
  SKIP_TEST() << "only macOS has such an address on the loopback interface";
#endif
  run([]() -> Task<void> {
    auto a = UdpSocket::bind(*SocketAddr::from_ipv6("fe80::1%lo0", 0));
    auto b = UdpSocket::bind(*SocketAddr::from_ipv6("fe80::1%lo0", 0));
    CO_ASSERT(a && b);
    std::array<std::byte, 16> buffer{};
    CO_ASSERT(co_await a->send_to(bytes("ping"), *b->local_address()));
    const auto ping = co_await b->recv_from(buffer);
    CO_ASSERT(ping);
    CO_ASSERT(co_await b->send_to(bytes("pong!"), ping->from));
    const auto pong = co_await a->recv_from(buffer);
    CO_ASSERT(pong);
    EXPECT_EQ(pong->size, 5U);
  }());
}

TEST(UdpSocket, GroupsOfIpv6) {
  auto s = UdpSocket::bind(*SocketAddr::from_ipv6("::", 0));
  if (!s) SKIP_TEST() << "no IPv6 here";
  const unsigned lo = ::if_nametoindex(
#ifdef __APPLE__
      "lo0"
#else
      "lo"
#endif
  );
  const auto group = *SocketAddr::from_ipv6(("ff02::7171%" + std::to_string(lo)).c_str(), 0);
  if (auto r = s->join(group); !r) SKIP_TEST() << "not on this interface: " << r.error().message();
  EXPECT_EQ(s->join(group).error(), std::errc::address_in_use) << "already in it";
  EXPECT_TRUE(s->leave(group));
  EXPECT_FALSE(s->leave(group));
}

// ── TCP ──────────────────────────────────────────────────────────────────────

TEST_P(Net, TcpListenersAndStreamsMove) {
  run([]() -> Task<void> {
    TcpListener listener;
    EXPECT_EQ(listener.fd(), -1);
    EXPECT_FALSE(listener.local_address());
    listener = std::move(*TcpListener::bind(*SocketAddr::from_ipv4("127.0.0.1", quiet_port())));
    const auto old = *listener.local_address();
    listener = std::move(*TcpListener::bind(*SocketAddr::from_ipv4("127.0.0.1", 0)));
    EXPECT_NE(listener.local_address()->port(), old.port());
    EXPECT_EQ((co_await TcpStream::connect(old)).error(), std::errc::connection_refused) << "closed by the assignment";
    EXPECT_FALSE(TcpListener::bind(*SocketAddr::from_ipv4("192.0.2.1", 0))) << "not an address of this machine";

    auto a = co_await TcpStream::connect(*listener.local_address());
    auto b = co_await listener.accept();
    CO_ASSERT(a && b);
    a->set_keepalive(true);
    int on = 0;
    socklen_t n = sizeof(on);
    EXPECT_EQ(::getsockopt(a->fd(), SOL_SOCKET, SO_KEEPALIVE, &on, &n), 0);
    EXPECT_NE(on, 0);
    const std::string x = "one ";
    const std::string y = "two";
    const std::array<iovec, 2> out{{{const_cast<char *>(x.data()), x.size()}, {const_cast<char *>(y.data()), y.size()}}};
    const auto sent = co_await a->writev(out);
    CO_ASSERT(sent);
    EXPECT_EQ(*sent, 7U);
    std::array<char, 3> first{};
    std::array<char, 10> second{};
    std::array<iovec, 2> in{{{first.data(), first.size()}, {second.data(), second.size()}}};
    const auto got = co_await b->readv(in);
    CO_ASSERT(got);
    EXPECT_EQ(*got, 7U);
    EXPECT_EQ(std::string(first.data(), 3) + std::string(second.data(), 4), "one two");
    EXPECT_EQ(*co_await a->writev({}), 0U);
  }());
}

// Refused at any moment, also while connect() is still at it.
TEST_P(Net, RefusedIsNeverTakenForConnected) {
  run([]() -> Task<void> {
    // Not one that is bound and does not listen: macOS does not refuse then, it does not answer.
    const auto nobody = *SocketAddr::from_ipv4("127.0.0.1", quiet_port());
    int connected = 0;
    for (int i = 0; i < 3000; ++i) {
      const auto s = co_await TcpStream::connect(nobody);
      if (s) ++connected;
      else EXPECT_EQ(s.error(), std::errc::connection_refused);
    }
    EXPECT_EQ(connected, 0);
  }());
}

TEST_P(Net, PlainTransportEndsTheConnection) {
  run([]() -> Task<void> {
    std::array<int, 2> ends{};
    CO_ASSERT(::socketpair(AF_UNIX, SOCK_STREAM, 0, ends.data()) == 0);
    for (const int fd : ends) ::fcntl(fd, F_SETFL, O_NONBLOCK);
    PlainTransport a(ends[0]);
    PlainTransport b(ends[1]);
    std::array<std::byte, 8> buffer{};
    EXPECT_TRUE(co_await a.handshake());
    EXPECT_EQ(*co_await a.write({}), 0U);
    EXPECT_EQ(*co_await b.read({}), 0U);
    EXPECT_EQ(*co_await a.write(bytes("bye")), 3U);
    EXPECT_TRUE(co_await a.close());
    EXPECT_TRUE(co_await a.close()) << "again";
    EXPECT_EQ(*co_await b.read(buffer), 3U);
    EXPECT_EQ(*co_await b.read(buffer), 0U);
    EXPECT_TRUE(co_await b.close());
  }());
}

// ── Unix domain sockets ──────────────────────────────────────────────────────

// macOS takes one more than fit into the message, opens it, and says only that something was lost.
TEST_P(Net, FilesThatDoNotFitAreNotLeftOpen) {
  run([]() -> Task<void> {
    const auto open_files = [] {
      int n = 0;
      for (int fd = 0; fd < 2048; ++fd) n += ::fcntl(fd, F_GETFD) != -1 ? 1 : 0;
      return n;
    };
    std::array<int, 2> ends{};
    CO_ASSERT(::socketpair(AF_UNIX, SOCK_STREAM, 0, ends.data()) == 0);
    for (const int fd : ends) ::fcntl(fd, F_SETFL, O_NONBLOCK);
    const UnixSocket from(ends[0]);
    UnixSocket to(ends[1]);
    const int one = ::open("/dev/null", O_RDONLY);
    for (const size_t count : {size_t{1}, size_t{5}, UnixSocket::kMaxFds, UnixSocket::kMaxFds + 1, UnixSocket::kMaxFds + 40}) {
      const std::vector<int> all(count, one);
      std::vector<char> control(CMSG_SPACE(count * sizeof(int)));
      char byte = 'x';
      iovec v{&byte, 1};
      msghdr m{};
      m.msg_iov = &v;
      m.msg_iovlen = 1;
      m.msg_control = control.data();
      m.msg_controllen = static_cast<decltype(m.msg_controllen)>(control.size());
      cmsghdr *c = CMSG_FIRSTHDR(&m);
      c->cmsg_level = SOL_SOCKET;
      c->cmsg_type = SCM_RIGHTS;
      c->cmsg_len = static_cast<decltype(c->cmsg_len)>(CMSG_LEN(count * sizeof(int)));
      std::memcpy(CMSG_DATA(c), all.data(), count * sizeof(int));
      const int before = open_files();
      if (::sendmsg(from.fd(), &m, 0) != 1) continue; // more than this system sends at once
      std::array<int, 4> fds{};
      std::array<std::byte, 8> bytes{};
      const auto r = co_await to.recv_fds(fds, bytes);
      if (r)
        for (size_t i = 0; i < r->fds; ++i) ::close(fds[i]);
      EXPECT_EQ(open_files(), before) << count << " sent";
    }
    ::close(one);
  }());
}

TEST_P(Net, UnixStream) {
  run([](std::string p) -> Task<void> {
    auto listener = UnixSocket::bind(p);
    CO_ASSERT(listener);
    auto client = co_await UnixSocket::connect(p);
    CO_ASSERT(client);
    auto server = co_await listener->accept();
    CO_ASSERT(server);
    std::array<std::byte, 64> buffer{};
    Task<Result<size_t>> read = server->read(buffer);
    read.resume();
    EXPECT_FALSE(read.await_ready());
    CO_ASSERT(co_await client->write(bytes("over there")));
    auto n = co_await read;
    CO_ASSERT(n);
    EXPECT_EQ(text(std::span(buffer).first(*n)), "over there");
    auto who = server->peer();
    CO_ASSERT(who);
    EXPECT_EQ(who->uid, ::getuid());
    EXPECT_EQ(who->gid, ::getgid());
    EXPECT_EQ(who->pid, ::getpid());
    *client = UnixSocket{};
    n = co_await server->read(buffer);
    CO_ASSERT(n);
    EXPECT_EQ(*n, 0U);
  }(path));
}

// The system may give a socket that connects to a port of this machine just that port.
TEST_P(Net, ASocketThatIsConnectedToItself) {
  const auto to_itself = [](uint16_t &port) {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t n = sizeof(a);
    EXPECT_EQ(::bind(fd, reinterpret_cast<const sockaddr *>(&a), n), 0);
    EXPECT_EQ(::getsockname(fd, reinterpret_cast<sockaddr *>(&a), &n), 0);
    port = ::connect(fd, reinterpret_cast<const sockaddr *>(&a), n) == 0 ? ntohs(a.sin_port) : 0;
    return fd;
  };
  uint16_t port = 0;
  TcpStream s(to_itself(port));
  if (port == 0) return; // macOS does not do that
  EXPECT_EQ(TcpStreamTest::unless_to_itself(std::move(s)).error(), std::errc::connection_refused);
  EXPECT_TRUE(TcpListener::bind(*SocketAddr::from_ipv4("127.0.0.1", port))) << "a server can have it at once";
}

TEST_P(Net, UnixPaths) {
  run([](std::string p) -> Task<void> {
    EXPECT_EQ((co_await UnixSocket::connect(p)).error(), std::errc::no_such_file_or_directory);
    {
      auto one = UnixSocket::bind(p);
      CO_ASSERT(one);
      EXPECT_EQ(UnixSocket::bind(p).error(), std::errc::address_in_use) << "somebody listens there";
      EXPECT_TRUE(co_await UnixSocket::connect(p)) << "and still does";
    }
    EXPECT_EQ((co_await UnixSocket::connect(p)).error(), std::errc::connection_refused);
    EXPECT_TRUE(UnixSocket::bind(p)) << "it was abandoned";
    ::unlink(p.c_str());
    std::ofstream(p) << "a file of somebody";
    EXPECT_EQ(UnixSocket::bind(p).error(), std::errc::address_in_use);
    EXPECT_TRUE(std::ifstream(p).good()) << "it must not be deleted";
    EXPECT_EQ(UnixSocket::bind(std::string(200, 'x')).error(), std::errc::filename_too_long);
    EXPECT_EQ((co_await UnixSocket::connect(std::string(200, 'x'))).error(), std::errc::filename_too_long);
    EXPECT_EQ(UnixSocket::bind("").error(), std::errc::invalid_argument);
    const std::string name = "@qbuem.test." + std::to_string(::getpid());
#ifdef __linux__
    auto l = UnixSocket::bind(name);
    CO_ASSERT(l);
    EXPECT_EQ(UnixSocket::bind(name).error(), std::errc::address_in_use);
    EXPECT_TRUE(co_await UnixSocket::connect(name));
#else
    EXPECT_EQ(UnixSocket::bind(name).error(), std::errc::not_supported);
#endif
  }(path));
}

// Too many who are not accepted yet: on Linux the others wait as well, elsewhere they are refused.
TEST_P(Net, UnixQueueIsFull) {
  run([](std::string p) -> Task<void> {
    auto listener = UnixSocket::bind(p);
    CO_ASSERT(listener);
    CO_ASSERT(::listen(listener->fd(), 1) == 0);
    std::vector<Task<Result<UnixSocket>>> clients;
    for (int i = 0; i < 8; ++i) {
      clients.push_back(UnixSocket::connect(p));
      clients.back().resume();
    }
    co_await sleep(20);
    std::vector<UnixSocket> accepted;
#ifdef __linux__
    EXPECT_FALSE(clients.back().await_ready());
    while (accepted.size() < 8) {
      auto s = co_await listener->accept();
      CO_ASSERT(s);
      accepted.push_back(std::move(*s));
    }
#endif
    for (auto &c : clients) {
      const auto r = co_await c;
#ifdef __linux__
      EXPECT_TRUE(r);
#else
      EXPECT_TRUE(r || r.error() == std::errc::connection_refused);
#endif
    }
  }(path));
}

/// The system ends a read where files come with the next bytes or came with these: that does not mean that there is nothing more.
TEST_P(Net, ReadsThatEndAtFilesAreNotTheLast) {
  const auto with_and_without = [](int to) { // all of it is there before the reader is woken
    const std::array<int, 1> files{0};
    EXPECT_EQ(::send(to, "ab", 2, 0), 2);
    EXPECT_EQ(qbuem::detail::send_files(to, files, bytes("cde")), 3);
    EXPECT_EQ(::send(to, "fghi", 4, 0), 4);
  };
  const auto all = [this, &with_and_without](auto &reader, int to) {
    for (int i = 0; i < 3; ++i) {
      std::string got;
      auto t = [](auto &from, std::string &text_of) -> Task<bool> {
        std::array<std::byte, 64> buffer{};
        while (text_of.size() < 9) {
          const Result<size_t> n = co_await from.read(buffer);
          if (!n || *n == 0) co_return false;
          text_of += text(std::span(buffer).first(*n));
        }
        co_return true;
      }(reader, got);
      t.resume();
      EXPECT_FALSE(t.await_ready());
      with_and_without(to);
      const auto end = std::chrono::steady_clock::now() + 2s;
      while (!t.await_ready() && std::chrono::steady_clock::now() < end) (void)reactor->poll(10);
      EXPECT_TRUE(t.await_ready()) << "it waits for what is there, after " << got;
      EXPECT_EQ(got, "abcdefghi");
      if (!t.await_ready()) return;
    }
  };
  std::array<int, 2> fds{};
  const auto pair = [&fds] {
    ASSERT_EQ(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds.data()), 0);
    ::fcntl(fds[0], F_SETFL, O_NONBLOCK);
  };
  pair();
  {
    TcpStream reader(fds[0]);
    const qbuem::detail::Fd writer(fds[1]);
    all(reader, writer.get());
  }
  pair();
  {
    UnixSocket reader(fds[0]);
    const qbuem::detail::Fd writer(fds[1]);
    all(reader, writer.get());
  }
}

TEST_P(Net, UnixPassesFds) {
  run([](std::string p) -> Task<void> {
    auto listener = UnixSocket::bind(p);
    CO_ASSERT(listener);
    auto a = co_await UnixSocket::connect(p);
    auto b = co_await listener->accept();
    CO_ASSERT(a && b);
    int pipes[3][2];
    std::array<int, 3> ends{};
    for (int i = 0; i < 3; ++i) {
      EXPECT_EQ(::pipe(pipes[i]), 0);
      ends[static_cast<size_t>(i)] = pipes[i][1];
    }
    std::array<int, 4> fds{-1, -1, -1, -1};
    std::array<std::byte, 64> buffer{};
    auto waiting = b->recv_fds(fds, buffer);
    waiting.resume();
    auto n = co_await a->send_fds(ends, bytes("three"));
    CO_ASSERT(n);
    EXPECT_EQ(*n, 5U);
    auto r = co_await waiting;
    CO_ASSERT(r);
    EXPECT_EQ(r->bytes, 5U);
    EXPECT_EQ(r->fds, 3U);
    for (size_t i = 0; i < 3; ++i) {
      EXPECT_NE(::fcntl(fds[i], F_GETFD) & FD_CLOEXEC, 0);
      EXPECT_EQ(::write(fds[i], "k", 1), 1);
      char c = 0;
      EXPECT_EQ(::read(pipes[i][0], &c, 1), 1);
      EXPECT_EQ(c, 'k');
      ::close(fds[i]);
    }

    EXPECT_EQ((co_await b->recv_fds(fds, {})).error(), std::errc::invalid_argument) << "fds come with bytes only";

    // No room for two of them: they are closed, not leaked.
    CO_ASSERT(co_await a->send_fds(ends, bytes("again")));
    r = co_await b->recv_fds(std::span(fds).first(1), buffer);
    CO_ASSERT(r);
    EXPECT_EQ(r->fds, 1U);
    ::close(fds[0]);
    for (int i = 0; i < 3; ++i) { // when the last writer is gone a pipe is at its end
      ::close(pipes[i][1]);
      char c = 0;
      EXPECT_EQ(::read(pipes[i][0], &c, 1), 0) << i;
      ::close(pipes[i][0]);
    }

    CO_ASSERT(co_await a->write(bytes("plain")));
    r = co_await b->recv_fds(fds, buffer);
    CO_ASSERT(r);
    EXPECT_EQ(r->bytes, 5U);
    EXPECT_EQ(r->fds, 0U);
    EXPECT_EQ((co_await a->send_fds({}, bytes("x"))).error(), std::errc::invalid_argument);
    EXPECT_EQ((co_await a->send_fds(ends, {})).error(), std::errc::invalid_argument);
    *a = UnixSocket{};
    r = co_await b->recv_fds(fds, buffer);
    CO_ASSERT(r);
    EXPECT_EQ(r->bytes, 0U);
  }(path));
}

INSTANTIATE_TEST_SUITE_P(, Net, testing::ValuesIn(kinds()), [](const auto &i) { return i.param.first; });

} // namespace
