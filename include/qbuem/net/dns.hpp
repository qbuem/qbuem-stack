#pragma once

/**
 * @file qbuem/net/dns.hpp
 * @brief Find the addresses of a host without blocking the reactor.
 * @defgroup qbuem_dns DNS
 * @ingroup qbuem_net
 *
 * @code
 * auto address = co_await DnsResolver::resolve("example.com", 80);
 * if (!address) std::println("{}", address.error().message());
 * auto stream = co_await connect_tcp("example.com", 80);        // tries all addresses
 * @endcode
 *
 * It asks the system (`getaddrinfo()`), so /etc/hosts and the like are respected. That call
 * blocks: it runs in threads for that purpose, up to 16 and created when needed, and more lookups
 * wait for a free one. Nothing is cached here; whether the system does it depends on the system.
 * Going to a thread and back costs some 5 to 20 µs, an address in place of a name costs nothing.
 * @{
 */

#include <qbuem/common.hpp>
#include <qbuem/core/cancel.hpp>
#include <qbuem/core/offload_pool.hpp>
#include <qbuem/core/task.hpp>
#include <qbuem/net/socket_addr.hpp>
#include <qbuem/net/tcp_stream.hpp>

#include <cerrno>
#include <chrono>
#include <netdb.h>
#include <optional>
#include <string>
#include <sys/socket.h>
#include <system_error>
#include <vector>

namespace qbuem {

/** @brief The errors of `getaddrinfo()`: EAI_NONAME, EAI_AGAIN, ... */
inline const std::error_category &dns_category() noexcept {
  static const struct : std::error_category {
    [[nodiscard]] const char *name() const noexcept override { return "dns"; }
    [[nodiscard]] std::string message(int e) const override { return ::gai_strerror(e); }
  } category;
  return category;
}

class DnsResolver {
public:
  /** @brief Lookups that can run at the same time in this process. */
  static constexpr size_t kMaxThreads = 16;

  /**
   * @brief All addresses of a host, never none, best first in the opinion of the system.
   * @param host A name, or an IPv4 or IPv6 address (without brackets).
   */
  [[nodiscard]] static Step<Result<std::vector<SocketAddr>>> resolve_all(std::string host, uint16_t port) {
    if (host.empty() || host.find('\0') != std::string::npos)
      return std::unexpected(std::make_error_code(std::errc::invalid_argument));
    if (const auto a = literal(host, port)) return Result<std::vector<SocketAddr>>(std::in_place, 1, *a);
    return ask(std::move(host), port);
  }

  /** @brief One address of a host: the first for IPv4, or if there is none, for IPv6. */
  [[nodiscard]] static Step<Result<SocketAddr>> resolve(std::string host, uint16_t port) {
    if (host.find('\0') == std::string::npos)
      if (const auto a = literal(host, port)) return Result<SocketAddr>(*a);
    return [](Step<Result<std::vector<SocketAddr>>> addresses) -> Task<Result<SocketAddr>> {
      const auto all = co_await addresses;
      if (!all) co_return std::unexpected(all.error());
      for (const SocketAddr &a : *all)
        if (a.family() == SocketAddr::Family::IPv4) co_return a;
      co_return all->front();
    }(resolve_all(std::move(host), port));
  }

private:
  static std::optional<SocketAddr> literal(const std::string &host, uint16_t port) {
    if (const auto a = SocketAddr::from_ipv4(host.c_str(), port)) return *a;
    if (const auto a = SocketAddr::from_ipv6(host.c_str(), port)) return *a;
    return std::nullopt;
  }
  static Task<Result<std::vector<SocketAddr>>> ask(std::string host, uint16_t port) {
    co_return co_await threads().run([host = std::move(host), port] { return lookup(host, port); });
  }

  static OffloadPool &threads() {
    // Never destroyed: the end of the program must not wait for a name server.
    static OffloadPool &pool = *new OffloadPool(kMaxThreads); // NOLINT(cppcoreguidelines-owning-memory)
    return pool;
  }

  static Result<std::vector<SocketAddr>> lookup(const std::string &host, uint16_t port) {
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo *list = nullptr;
    if (const int e = ::getaddrinfo(host.c_str(), nullptr, &hints, &list); e != 0) {
      if (e == EAI_SYSTEM) return std::unexpected(std::error_code(errno, std::system_category()));
      return std::unexpected(std::error_code(e, dns_category()));
    }
    std::vector<SocketAddr> all;
    for (const addrinfo *i = list; i != nullptr; i = i->ai_next) {
      if (i->ai_family == AF_INET)
        all.push_back(SocketAddr::from_sockaddr_in(*reinterpret_cast<const sockaddr_in *>(i->ai_addr), port));
      else if (i->ai_family == AF_INET6)
        all.push_back(SocketAddr::from_sockaddr_in6(*reinterpret_cast<const sockaddr_in6 *>(i->ai_addr), port));
    }
    ::freeaddrinfo(list);
    if (all.empty()) return std::unexpected(std::error_code(EAI_NONAME, dns_category()));
    return all;
  }
};

/**
 * @brief Connect to a host by its name.
 *
 * Tries its addresses one after the other. One that does not answer gets `patience`, only the last
 * as long as the system waits; put `with_timeout()` around it to limit the whole.
 *
 * @returns The connection, or the error of the last address.
 */
[[nodiscard]] inline Task<Result<TcpStream>> connect_tcp(std::string host, uint16_t port,
                                                         std::chrono::milliseconds patience = std::chrono::seconds(2)) {
  const auto addresses = co_await DnsResolver::resolve_all(std::move(host), port);
  if (!addresses) co_return std::unexpected(addresses.error());
  for (size_t i = 0; i + 1 < addresses->size(); ++i)
    if (auto s = co_await with_timeout(TcpStream::connect((*addresses)[i]), patience)) co_return std::move(*s);
  co_return co_await TcpStream::connect(addresses->back());
}

} // namespace qbuem

/** @} */
