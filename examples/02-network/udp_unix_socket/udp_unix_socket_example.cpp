/**
 * @file udp_unix_socket_example.cpp
 * @brief Datagrams with UdpSocket, streams between processes of one machine with UnixSocket.
 */

#include <qbuem/compat/print.hpp>
#include <qbuem/core/dispatcher.hpp>
#include <qbuem/net/udp_socket.hpp>
#include <qbuem/net/unix_socket.hpp>

#include <array>
#include <string>
#include <string_view>
#include <unistd.h>

using namespace qbuem;
using std::println;

namespace {

std::span<const std::byte> bytes(std::string_view s) { return std::as_bytes(std::span(s)); }
std::string_view text(std::span<const std::byte> b) { return {reinterpret_cast<const char *>(b.data()), b.size()}; }

Task<Result<void>> udp() {
  println("── UDP");
  auto a = UdpSocket::bind(*SocketAddr::from_ipv4("127.0.0.1", 0)); // 0: any free port
  auto b = UdpSocket::bind(*SocketAddr::from_ipv4("127.0.0.1", 0));
  if (!a || !b) co_return std::unexpected(a ? b.error() : a.error());

  if (auto r = co_await a->send_to(bytes("Hello, UDP!"), *b->local_address()); !r) co_return std::unexpected(r.error());
  std::array<std::byte, 1500> buffer{};
  auto r = co_await b->recv_from(buffer);
  if (!r) co_return std::unexpected(r.error());
  println("received \"{}\" from port {}", text(std::span(buffer).first(r->size)), r->from.port());
  if (auto w = co_await b->send_to(bytes("an answer"), r->from); !w) co_return std::unexpected(w.error());
  r = co_await a->recv_from(buffer);
  if (!r) co_return std::unexpected(r.error());
  println("received \"{}\"", text(std::span(buffer).first(r->size)));
  co_return {};
}

Task<Result<void>> unix_domain() {
  println("── Unix domain socket");
  const std::string path = "/tmp/qbuem_example_" + std::to_string(::getpid()) + ".sock";
  auto listener = UnixSocket::bind(path);
  if (!listener) co_return std::unexpected(listener.error());
  auto client = co_await UnixSocket::connect(path);
  auto server = co_await listener->accept();
  ::unlink(path.c_str()); // the connection does not need it any more
  if (!client || !server) co_return std::unexpected(client ? server.error() : client.error());

  if (const auto who = server->peer()) println("process {} of user {} has connected", who->pid, who->uid);

  std::array<std::byte, 256> buffer{};
  if (auto w = co_await client->write(bytes("Hello, Unix!")); !w) co_return std::unexpected(w.error());
  const auto n = co_await server->read(buffer);
  if (!n) co_return std::unexpected(n.error());
  println("received \"{}\"", text(std::span(buffer).first(*n)));

  // Give the other side an open file: here one end of a pipe.
  std::array<int, 2> ends{};
  if (::pipe(ends.data()) != 0) co_return std::unexpected(std::error_code(errno, std::system_category()));
  auto sent = co_await client->send_fds(std::span(ends).subspan(1), bytes("log to this"));
  ::close(ends[1]);
  std::array<int, 1> fd{};
  const auto got = co_await server->recv_fds(fd, buffer);
  if (sent && got && got->fds == 1) {
    (void)!::write(fd[0], "from the other side", 19);
    ::close(fd[0]);
    std::array<char, 64> out{};
    const ssize_t size = ::read(ends[0], out.data(), out.size());
    println("\"{}\": \"{}\"", text(std::span(buffer).first(got->bytes)), std::string_view(out.data(), static_cast<size_t>(std::max<ssize_t>(size, 0))));
  }
  ::close(ends[0]);
  co_return {};
}

Task<void> all(Dispatcher &dispatcher) {
  if (auto r = co_await udp(); !r) println("error: {}", r.error().message());
  if (auto r = co_await unix_domain(); !r) println("error: {}", r.error().message());
  dispatcher.stop();
}

} // namespace

int main() {
  Dispatcher dispatcher(1);
  dispatcher.spawn(all(dispatcher));
  dispatcher.run();
}
