#pragma once

/**
 * @file qbuem/net/udp_socket.hpp
 * @brief Asynchronous UDP socket type.
 * @ingroup qbuem_net
 *
 * `UdpSocket` manages a non-blocking UDP socket via RAII and provides
 * a coroutine-based asynchronous send/receive interface.
 *
 * ### Design Principles
 * - Move-only: non-copyable, fd is automatically closed in the destructor
 * - `send_to`: send to a specified destination address
 * - `recv_from`: receive data and return the sender's address
 * @{
 */

#include <qbuem/common.hpp>
#include <qbuem/core/awaiters.hpp>
#include <qbuem/core/reactor.hpp>
#include <qbuem/core/task.hpp>
#include <qbuem/net/socket_addr.hpp>
#include <qbuem/net/socket_compat.hpp>

#include <cerrno>
#include <coroutine>
#include <netinet/in.h>
#include <span>
#include <sys/socket.h>
#include <unistd.h>
#include <utility>

namespace qbuem {

/**
 * @brief Asynchronous UDP socket.
 *
 * Wraps a non-blocking UDP socket to provide a coroutine-based send/receive
 * interface. Move-only type; the socket is closed automatically on destruction.
 *
 * ### Usage Example
 * @code
 * auto addr = SocketAddr::from_ipv4("0.0.0.0", 9000);
 * auto sock = UdpSocket::bind(*addr);
 * if (!sock) { // error handling }
 *
 * std::array<std::byte, 1500> buf{};
 * auto [n, from] = co_await sock->recv_from(buf);
 * @endcode
 */
class UdpSocket {
public:
  /** @brief Initialize with an invalid fd. */
  UdpSocket() noexcept : fd_(-1) {}

  /**
   * @brief Construct a UdpSocket from an already-bound fd.
   * @param fd Non-blocking UDP socket file descriptor.
   */
  explicit UdpSocket(int fd) noexcept : fd_(fd) {}

  /** @brief Destructor: automatically closes the open socket. */
  ~UdpSocket() {
    if (fd_ >= 0) {
      ::close(fd_);
    }
  }

  /** @brief Copy constructor deleted (Move-only). */
  UdpSocket(const UdpSocket &) = delete;

  /** @brief Copy assignment deleted (Move-only). */
  UdpSocket &operator=(const UdpSocket &) = delete;

  /** @brief Move constructor. */
  UdpSocket(UdpSocket &&other) noexcept : fd_(other.fd_) {
    other.fd_ = -1;
  }

  /** @brief Move assignment operator. */
  UdpSocket &operator=(UdpSocket &&other) noexcept {
    if (this != &other) {
      if (fd_ >= 0) ::close(fd_);
      fd_ = other.fd_;
      other.fd_ = -1;
    }
    return *this;
  }

  // ─── Factory Methods ─────────────────────────────────────────────────────

  /**
   * @brief Create a UDP socket bound to the specified address.
   *
   * @param addr Local address to bind to. Both IPv4 and IPv6 are supported.
   * @returns UdpSocket on success, or an error code on failure.
   */
  [[nodiscard]] static Result<UdpSocket> bind(SocketAddr addr) noexcept {
    int domain = (addr.family() == SocketAddr::Family::IPv6) ? AF_INET6 : AF_INET;
    int fd = net::make_socket(domain, SOCK_DGRAM, 0);
    if (fd < 0)
      return std::unexpected(std::error_code(errno, std::system_category()));

    // SO_REUSEPORT: allow multiple workers to share the same port
    {
      int opt = 1;
      ::setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &opt, sizeof(opt));
    }

    sockaddr_storage ss{};
    socklen_t len{};
    auto r = addr.to_sockaddr(ss, len);
    if (!r) {
      ::close(fd);
      return std::unexpected(r.error());
    }

    if (::bind(fd, reinterpret_cast<const sockaddr *>(&ss), len) != 0) {
      auto ec = std::error_code(errno, std::system_category());
      ::close(fd);
      return std::unexpected(ec);
    }

    return UdpSocket(fd);
  }

  // ─── Asynchronous I/O ────────────────────────────────────────────────────

  /**
   * @brief Asynchronously send a datagram to the specified destination address.
   *
   * Waits for a Reactor event until the socket becomes writable.
   *
   * @param buf  Buffer containing data to send.
   * @param dest Destination socket address.
   * @returns Number of bytes sent. error_code on failure.
   */
  Task<Result<size_t>> send_to(std::span<const std::byte> buf,
                               SocketAddr dest) {
    sockaddr_storage ss{};
    socklen_t len{};
    const auto encoded = dest.to_sockaddr(ss, len);
    if (!encoded) {
      co_return std::unexpected(encoded.error());
    }

    const IoResult r = co_await async_try<EventType::Write>(fd_, [&](int fd) {
      return ::sendto(fd, buf.data(), buf.size(), MSG_DONTWAIT | detail::kNoSignal,
                      reinterpret_cast<const sockaddr *>(&ss), len);
    });
    if (r.error != 0) co_return std::unexpected(std::error_code(r.error, std::system_category()));
    co_return static_cast<size_t>(r.value);
  }

  /**
   * @brief Asynchronously receive a datagram and return the sender's address.
   *
   * Waits for a Reactor event until the socket becomes readable.
   *
   * @param buf Buffer to store received data.
   * @returns Pair of (bytes received, sender SocketAddr). error_code on failure.
   */
  Task<Result<std::pair<size_t, SocketAddr>>> recv_from(
      std::span<std::byte> buf) {
    sockaddr_storage from{};
    const IoResult r = co_await async_try<EventType::Read>(fd_, [&](int fd) {
      socklen_t from_len = sizeof(from);
      return ::recvfrom(fd, buf.data(), buf.size(), MSG_DONTWAIT, reinterpret_cast<sockaddr *>(&from),
                        &from_len);
    });
    if (r.error != 0) co_return std::unexpected(std::error_code(r.error, std::system_category()));
    co_return std::make_pair(static_cast<size_t>(r.value), SocketAddr::from_sockaddr(from));
  }

  // ─── Accessors ───────────────────────────────────────────────────────────

  /**
   * @brief Returns the underlying file descriptor.
   * @returns Socket fd. -1 if invalid.
   */
  [[nodiscard]] int fd() const noexcept { return fd_; }

private:
  /** @brief The managed UDP socket file descriptor. */
  int fd_;
};

} // namespace qbuem

/** @} */ // end of qbuem_net
