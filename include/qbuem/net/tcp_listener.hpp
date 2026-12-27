#pragma once

/**
 * @file qbuem/net/tcp_listener.hpp
 * @brief Asynchronous TCP listening socket type.
 * @ingroup qbuem_net
 *
 * Move-only; the destructor closes the socket. Several listeners can have the same port, one for each
 * thread: Linux then spreads the connections (SO_REUSEPORT).
 * @{
 */

#include <qbuem/common.hpp>
#include <qbuem/core/awaiters.hpp>
#include <qbuem/core/reactor.hpp>
#include <qbuem/core/task.hpp>
#include <qbuem/net/socket_addr.hpp>
#include <qbuem/net/socket_compat.hpp>
#include <qbuem/net/tcp_stream.hpp>

#include <cerrno>
#include <coroutine>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>

namespace qbuem {

/**
 * @brief Asynchronous TCP listening socket.
 *
 * After binding to a port with `bind()`, repeatedly call `accept()` to
 * accept client connections. Each accepted connection is returned as a TcpStream.
 *
 * ### Usage Example
 * @code
 * auto addr = SocketAddr::from_ipv4("0.0.0.0", 8080);
 * auto listener = TcpListener::bind(*addr);
 * if (!listener) { // error handling }
 *
 * while (true) {
 *     auto stream = co_await listener->accept();
 *     if (!stream) break;
 *     // handle stream
 * }
 * @endcode
 */
class TcpListener {
public:
  /** @brief Initialize with an invalid fd. */
  TcpListener() noexcept : fd_(-1) {}

  /**
   * @brief Construct a TcpListener from an already-listening fd.
   * @param fd Non-blocking listen socket file descriptor.
   */
  explicit TcpListener(int fd) noexcept : fd_(fd) {}

  /** @brief Destructor: automatically closes the listen socket. */
  ~TcpListener() {
    if (fd_ >= 0) net::close_listener(fd_);
  }

  /** @brief Copy constructor deleted (Move-only). */
  TcpListener(const TcpListener &) = delete;

  /** @brief Copy assignment deleted (Move-only). */
  TcpListener &operator=(const TcpListener &) = delete;

  /** @brief Move constructor. */
  TcpListener(TcpListener &&other) noexcept : fd_(other.fd_) {
    other.fd_ = -1;
  }

  /** @brief Move assignment operator. */
  TcpListener &operator=(TcpListener &&other) noexcept {
    if (this != &other) {
      if (fd_ >= 0) net::close_listener(fd_);
      fd_ = other.fd_;
      other.fd_ = -1;
    }
    return *this;
  }

  // ─── Factory Methods ────────────────────────────────────────────────────────

  /**
   * @brief Bind to the specified address and create a listening socket.
   *
   * With SO_REUSEADDR. As many connections as the system allows wait to be accepted.
   *
   * @param addr Local address to bind to.
   * @param share_port With SO_REUSEPORT: others can listen there as well, also in another process, and each gets some
   *                   of the connections. If false, the second one gets `address_in_use`.
   * @returns TcpListener on success, or an error code on failure.
   */
  [[nodiscard]] static Result<TcpListener> bind(SocketAddr addr, bool share_port = true) noexcept {
    const int domain = addr.family() == SocketAddr::Family::IPv6   ? AF_INET6
                       : addr.family() == SocketAddr::Family::Unix ? AF_UNIX
                                                                   : AF_INET;
    sockaddr_storage ss{};
    socklen_t len{};
    if (const auto r = addr.to_sockaddr(ss, len); !r) return unexpected(r.error());
    const int fd = net::make_socket(domain, SOCK_STREAM, 0);
    if (fd < 0)
      return unexpected(std::error_code(errno, std::system_category()));

    if (share_port) { // several threads, a listener for each
      int opt = 1;
      ::setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &opt, sizeof(opt));
    }

    // SO_REUSEADDR: allow reuse of addresses in TIME_WAIT state
    {
      int opt = 1;
      ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
    }

    if (::bind(fd, reinterpret_cast<const sockaddr *>(&ss), len) != 0) {
      auto ec = std::error_code(errno, std::system_category());
      ::close(fd);
      return unexpected(ec);
    }

    if (::listen(fd, SOMAXCONN) != 0) {
      auto ec = std::error_code(errno, std::system_category());
      ::close(fd);
      return unexpected(ec);
    }

    return TcpListener(fd);
  }

  // ─── Asynchronous accept ────────────────────────────────────────────────────

  /**
   * @brief Asynchronously accept a client connection.
   *
   * The new socket is non-blocking and is not inherited by other programs.
   *
   * @returns To be awaited: `Result<TcpStream>`. Turns into a `Task` where one is needed.
   */
  auto accept() noexcept {
    return detail::MappedIo(async_accept(fd_), [](const auto &io) -> Result<TcpStream> {
      const IoResult r = io.await_resume();
      if (r.error != 0) return std::unexpected(detail::error_of_io(r.error));
      return TcpStream(static_cast<int>(r.value));
    });
  }

  // ─── Accessors ──────────────────────────────────────────────────────────────

  /** @brief Where it listens. After `bind()` to port 0 this tells which one the system has chosen. */
  [[nodiscard]] Result<SocketAddr> local_address() const noexcept {
    sockaddr_storage a{};
    socklen_t size = sizeof(a);
    if (::getsockname(fd_, reinterpret_cast<sockaddr *>(&a), &size) != 0)
      return std::unexpected(std::error_code(errno, std::system_category()));
    return SocketAddr::from_sockaddr(a);
  }

  /**
   * @brief Returns the underlying file descriptor.
   * @returns The listen socket fd. -1 if invalid.
   */
  [[nodiscard]] int fd() const noexcept { return fd_; }

private:
  /** @brief The managed listen socket file descriptor. */
  int fd_;
};

} // namespace qbuem

/** @} */ // end of qbuem_net
