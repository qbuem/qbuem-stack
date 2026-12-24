/**
 * @file udp_advanced_example.cpp
 * @brief Many datagrams with one call, multicast, and messages that arrive for sure.
 *
 * Everything stays on this machine.
 */

#include <qbuem/compat/print.hpp>
#include <qbuem/core/cancel.hpp>
#include <qbuem/core/dispatcher.hpp>
#include <qbuem/net/rudp_socket.hpp>
#include <qbuem/net/udp_socket.hpp>

#include <chrono>
#include <memory>
#include <string>
#include <string_view>

using namespace qbuem;
using namespace std::chrono_literals;
using std::println;

namespace {

std::span<const std::byte> bytes(std::string_view s) { return std::as_bytes(std::span(s)); }
std::string_view text(std::span<const std::byte> b) { return {reinterpret_cast<const char *>(b.data()), b.size()}; }
SocketAddr local(uint16_t port = 0) { return *SocketAddr::from_ipv4("127.0.0.1", port); }

Task<Result<void>> batches() {
  println("── batches: on Linux one system call for all (sendmmsg, recvmmsg)");
  auto a = UdpSocket::bind(local());
  auto b = UdpSocket::bind(local());
  if (!a || !b) co_return std::unexpected(a ? b.error() : a.error());

  const std::string_view ticks[] = {"SAMSUNG 72000", "KAKAO 53100", "NAVER 190000", "LG 110000"};
  UdpSendBatch<64> out;
  for (const auto t : ticks) out.add(bytes(t), *b->local_address()); // refers to the bytes, copies nothing
  const auto sent = co_await a->send_batch(out);
  if (!sent) co_return std::unexpected(sent.error());
  println("sent {}", *sent);

  auto in = std::make_unique<UdpRecvBatch<64, 1500>>(); // 96 KB: not on the stack, and used again and again
  const auto n = co_await with_timeout(b->recv_batch(*in), 1s);
  if (!n) co_return std::unexpected(n.error());
  for (size_t i = 0; i < in->size(); ++i) println("  {} from port {}", text((*in)[i]), in->from(i).port());
  co_return {};
}

Task<Result<void>> multicast() {
  println("── multicast: sent once, received by all who joined");
  const auto group = *SocketAddr::from_ipv4("239.255.0.1", 7799);
  auto one = UdpSocket::multicast_receiver(group);
  auto two = UdpSocket::multicast_receiver(group);
  if (!one || !two) co_return std::unexpected(one ? two.error() : one.error());
  auto sender = UdpSocket::bind(*SocketAddr::from_ipv4("0.0.0.0", 0));
  if (!sender) co_return std::unexpected(sender.error());
  (void)sender->set_multicast_hops(0); // not beyond this machine
  if (auto r = co_await sender->send_to(bytes("tick"), group); !r) co_return std::unexpected(r.error());
  std::array<std::byte, 1500> buffer{};
  for (UdpSocket *s : {&*one, &*two}) {
    const auto r = co_await with_timeout(s->recv_from(buffer), 1s);
    if (!r) co_return std::unexpected(r.error());
    println("received: {}", text(std::span(buffer).first(r->size)));
  }
  co_return {};
}

Task<Result<void>> reliable() {
  println("── RudpSocket: messages in order, none lost, as long as somebody is there");
  auto listener = RudpListener::bind(local());
  if (!listener) co_return std::unexpected(listener.error());
  Task<Result<RudpSocket>> accepted = listener->accept();
  accepted.resume(); // begin; the result is taken below
  auto client = co_await RudpSocket::connect(*listener->local_address());
  if (!client) co_return std::unexpected(client.error());
  auto server = co_await accepted;
  if (!server) co_return std::unexpected(server.error());

  // At the same time as the receiver below: send() waits while too much is on its way.
  Task<Result<void>> sending = [](RudpSocket &to) -> Task<Result<void>> {
    for (int i = 0; i < 1000; ++i)
      if (auto r = co_await to.send(bytes("message " + std::to_string(i))); !r) co_return std::unexpected(r.error());
    co_return {};
  }(*client);
  sending.resume();
  std::string last;
  for (int i = 0; i < 1000; ++i) {
    auto m = co_await server->recv();
    if (!m || !*m) co_return std::unexpected(m ? std::make_error_code(std::errc::connection_reset) : m.error());
    last = text(**m);
  }
  println("1000 messages, the last is \"{}\"", last);
  if (auto r = co_await sending; !r) co_return r;
  co_return co_await client->close();
}

Task<void> all(Dispatcher &dispatcher) {
  if (auto r = co_await batches(); !r) println("error: {}", r.error().message());
  if (auto r = co_await multicast(); !r) println("error: {} (is there a network that can do multicast?)", r.error().message());
  if (auto r = co_await reliable(); !r) println("error: {}", r.error().message());
  dispatcher.stop();
}

} // namespace

int main() {
  Dispatcher dispatcher(1);
  dispatcher.spawn(all(dispatcher));
  dispatcher.run();
}
