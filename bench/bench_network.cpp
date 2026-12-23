/**
 * @file bench/bench_network.cpp
 * @brief `bench_network [uring]`: UDP, RUDP and WebSocket over the loopback device, there and back.
 */
#include "bench_loop.hpp"

#include <qbuem/net/rudp_socket.hpp>
#include <qbuem/net/udp_socket.hpp>
#include <qbuem/server/ws_server.hpp>

#include <sys/socket.h>

using namespace qbuem;
using namespace std::chrono_literals;

namespace {

constexpr size_t kRounds = 20'000;
constexpr size_t kSize = 64;

SocketAddr localhost(uint16_t port = 0) { return *SocketAddr::from_ipv4("127.0.0.1", port); }

void udp(const char *name, std::chrono::nanoseconds busy) {
  Loop server(1, busy);
  Loop client(1, busy);
  auto there = UdpSocket::bind(localhost());
  auto here = UdpSocket::bind(localhost());
  if (!there || !here) return std::println("  {}: no socket", name);
  const SocketAddr to = *there->local_address();
  std::latch ended(1);
  server.dispatcher.spawn([](UdpSocket &s, std::latch &l) -> Task<void> {
    std::array<std::byte, 1500> buffer;
    for (;;) {
      const auto r = co_await s.recv_from(buffer);
      if (!r || r->size == 1) break;
      (void)co_await s.send_to(std::span(buffer).first(r->size), r->from);
    }
    l.count_down();
  }(*there, ended));
  run_on(client.dispatcher, [](const char *n, UdpSocket &s, SocketAddr peer) -> Task<void> {
    std::array<std::byte, kSize> message{};
    std::array<std::byte, 1500> buffer;
    std::vector<uint64_t> ns;
    ns.reserve(kRounds);
    const uint64_t before = g_allocations;
    for (size_t i = 0; i < kRounds; ++i) {
      const uint64_t t = bench::now_ns();
      (void)co_await s.send_to(message, peer);
      (void)co_await s.recv_from(buffer);
      ns.push_back(bench::now_ns() - t);
    }
    report(n, ns, g_allocations - before);
    (void)co_await s.send_to(std::span(message).first(1), peer);
  }(name, *here, to));
  ended.wait();
}

void rudp_echo(const char *name, std::chrono::nanoseconds busy) {
  Loop server(1, busy);
  Loop client(1, busy);
  std::optional<Result<RudpListener>> bound;
  run_on(server.dispatcher, [](std::optional<Result<RudpListener>> &b) -> Task<void> { // it belongs to its reactor
    b.emplace(RudpListener::bind(localhost()));
    co_return;
  }(bound));
  auto &listener = *bound;
  if (!listener) return std::println("  {}: {}", name, listener.error().message());
  const SocketAddr to = *listener->local_address();
  std::latch ended(1);
  server.dispatcher.spawn([](RudpListener &l, std::latch &done) -> Task<void> {
    if (auto s = co_await l.accept()) {
      RudpSocket::Message m;
      for (;;) {
        const auto got = co_await s->recv(m);
        if (!got || !*got) break;
        (void)co_await s->send(m);
      }
      (void)co_await s->close();
    }
    l.close();
    done.count_down();
  }(*listener, ended));
  run_on(client.dispatcher, [](const char *n, SocketAddr peer) -> Task<void> {
    auto s = co_await RudpSocket::connect(peer);
    if (!s) co_return;
    const std::array<std::byte, kSize> message{};
    RudpSocket::Message answer;
    std::vector<uint64_t> ns;
    ns.reserve(kRounds);
    const uint64_t before = g_allocations;
    for (size_t i = 0; i < kRounds; ++i) {
      const uint64_t t = bench::now_ns();
      (void)co_await s->send(message);
      (void)co_await s->recv(answer);
      ns.push_back(bench::now_ns() - t);
    }
    report(n, ns, g_allocations - before);
    (void)co_await s->close();
  }(name, to));
  ended.wait();
}

/// The client is a thread with a blocking socket.
void websocket(const char *name, std::chrono::nanoseconds busy) {
  Loop loop(1, busy);
  WsServer<> server({.on_message = [](auto conn, WsMessage m) { (void)conn->send_binary(m.bytes()); }});
  std::latch bound(1);
  uint16_t port = 0;
  {
    const int probe = socket(AF_INET, SOCK_STREAM, 0); // a port that is free
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t size = sizeof a;
    if (bind(probe, reinterpret_cast<const sockaddr *>(&a), sizeof a) == 0 &&
        getsockname(probe, reinterpret_cast<sockaddr *>(&a), &size) == 0)
      port = ntohs(a.sin_port);
    close(probe);
  }
  loop.dispatcher.spawn([](WsServer<> &s, uint16_t p, std::latch &l) -> Task<void> {
    l.count_down();
    (void)co_await s.listen(p);
  }(server, port, bound));
  bound.wait();
  std::this_thread::sleep_for(50ms);

  const int fd = socket(AF_INET, SOCK_STREAM, 0);
  sockaddr_in a{};
  a.sin_family = AF_INET;
  a.sin_port = htons(port);
  a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  const int on = 1;
  setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &on, sizeof on);
  const std::string hello = "GET / HTTP/1.1\r\nHost: x\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                            "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n\r\n";
  std::array<char, 4096> buffer;
  if (connect(fd, reinterpret_cast<const sockaddr *>(&a), sizeof a) != 0 ||
      write(fd, hello.data(), hello.size()) < 0 || read(fd, buffer.data(), buffer.size()) < 12)
    return std::println("  {}: no connection", name);
  const auto frame = WebSocketHandler::encode_frame(
      {.opcode = WsFrame::Opcode::Binary, .fin = true, .payload = std::vector<uint8_t>(kSize)}, true);
  std::vector<uint64_t> ns;
  ns.reserve(kRounds);
  const uint64_t before = g_allocations;
  for (size_t i = 0; i < kRounds; ++i) {
    const uint64_t t = bench::now_ns();
    if (write(fd, frame.data(), frame.size()) < 0) break;
    for (size_t got = 0; got < kSize + 2;) {
      const ssize_t r = read(fd, buffer.data(), buffer.size());
      if (r <= 0) return std::println("  {}: closed", name);
      got += static_cast<size_t>(r);
    }
    ns.push_back(bench::now_ns() - t);
  }
  report(name, ns, g_allocations - before);
  close(fd);
  std::latch stopped(1);
  loop.dispatcher.post([&] {
    server.stop();
    stopped.count_down();
  });
  stopped.wait();
  std::this_thread::sleep_for(20ms);
}

} // namespace

int main(int argc, char **argv) {
  if (argc > 1 && std::string_view(argv[1]) == "uring") g_kind = ReactorKind::IoUring;
  bench::section("64 bytes there and back, loopback");
  udp("UDP", 0ns);
  udp("UDP, set_busy_poll(1 ms)", 1ms);
  rudp_echo("RUDP", 0ns);
  rudp_echo("RUDP, set_busy_poll(1 ms)", 1ms);
  take_next_cpu(); // this thread is the client from here on
  websocket("WebSocket", 0ns);
  (void)next_cpu(); // that of this thread
  websocket("WebSocket, set_busy_poll(1 ms) in the server", 1ms);
}
