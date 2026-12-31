#pragma once

/**
 * @file qbuem/net/tcp_stream.hpp
 * @brief Asynchronous TCP stream connection type.
 * @ingroup qbuem_net
 *
 * `TcpStream` manages a non-blocking TCP socket file descriptor via RAII and
 * provides a coroutine-based asynchronous read/write interface.
 *
 * ### Design Principles
 * - Move-only: non-copyable, fd is automatically closed in the destructor
 * - All I/O is performed asynchronously via `Reactor::current()`
 * - scatter-gather I/O (`readv`/`writev`) supported
 * @{
 */

#include <qbuem/common.hpp>
#include <qbuem/core/error.hpp>
#include <qbuem/core/awaiters.hpp>
#include <qbuem/core/reactor.hpp>
#include <qbuem/core/task.hpp>
#include <qbuem/net/socket_addr.hpp>
#include <qbuem/net/socket_compat.hpp>

#include <cerrno>
#include <coroutine>
#include <cstring>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <span>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>
#include <fcntl.h>

namespace qbuem {

struct TcpStreamTest; // tests/net/datagram_test.cpp

/**
 * @brief Asynchronous TCP connection stream.
 *
 * Wraps a non-blocking TCP socket to provide a coroutine-based read/write
 * interface. Move-only type; the socket is closed automatically on destruction.
 *
 * ### Usage Example
 * @code
 * auto addr = SocketAddr::from_ipv4("127.0.0.1", 8080);
 * auto stream = co_await TcpStream::connect(*addr);
 * if (!stream) { // error handling }
 *
 * std::array<std::byte, 1024> buf{};
 * auto n = co_await stream->read(buf);
 * @endcode
 */
class TcpStream {
public:
  /** @brief Initialize with an invalid fd. */
  TcpStream() noexcept : fd_(-1) {}

  /**
   * @brief Construct a TcpStream from an already-connected fd.
   * @param fd Non-blocking TCP socket file descriptor.
   */
  explicit TcpStream(int fd) noexcept : fd_(fd) {}

  /** @brief Destructor: automatically closes the open socket. */
  ~TcpStream() {
    if (fd_ >= 0) {
      ::close(fd_);
    }
  }

  /** @brief Copy constructor deleted (Move-only). */
  TcpStream(const TcpStream &) = delete;

  /** @brief Copy assignment deleted (Move-only). */
  TcpStream &operator=(const TcpStream &) = delete;

  /** @brief Move constructor. */
  TcpStream(TcpStream &&other) noexcept : fd_(other.fd_), state_(other.state_) {
    other.fd_ = -1;
  }

  /** @brief Move assignment operator. */
  TcpStream &operator=(TcpStream &&other) noexcept {
    if (this != &other) {
      if (fd_ >= 0) ::close(fd_);
      fd_ = other.fd_;
      state_ = other.state_;
      other.fd_ = -1;
    }
    return *this;
  }

  // ─── Asynchronous Connect ────────────────────────────────────────────────

  /**
   * @brief Perform an asynchronous TCP connection to the specified address.
   *
   * Calls non-blocking `connect(2)` and, on EINPROGRESS, registers a write
   * event with the Reactor and waits for connection completion.
   *
   * @param addr Remote socket address to connect to.
   * @returns TcpStream on success, or an error code on failure.
   */
  static Step<Result<TcpStream>> connect(const SocketAddr &addr) {
    sockaddr_storage to{};
    socklen_t size{};
    if (const auto r = addr.to_sockaddr(to, size); !r) return std::unexpected(r.error());
    TcpStream stream(net::make_socket(to.ss_family, SOCK_STREAM, 0));
    const int fd = stream.fd();
    if (fd < 0) return qbuem::detail::system_failure();
    const auto *peer = reinterpret_cast<const sockaddr *>(&to);
    const int error = ::connect(fd, peer, size) == 0 ? 0 : errno;
    if (error == EINPROGRESS || error == EINTR) {
      // On this machine it is done by now, and asking takes less than waiting for the reactor.
      // Not with connect(): macOS then says EISCONN of a connection that was refused, too.
      sockaddr_storage other; // NOLINT(cppcoreguidelines-pro-type-member-init)
      socklen_t n = sizeof(other);
      if (::getpeername(fd, reinterpret_cast<sockaddr *>(&other), &n) != 0) return wait_for(std::move(stream));
      return unless_to_itself(std::move(stream));
    }
    if (error != 0) return std::unexpected(std::error_code(error, std::system_category()));
    return unless_to_itself(std::move(stream));
  }

  // ─── Asynchronous I/O ────────────────────────────────────────────────────

  /**
   * @brief Asynchronously read data into a buffer.
   *
   * Waits for a Reactor event until the socket becomes readable.
   *
   * @param buf Buffer to store received data.
   * @returns Number of bytes read. 0 on EOF. error_code on failure.
   */
  StreamRead read(std::span<std::byte> buf) noexcept {
    return {fd_, {buf.data(), buf.size()}, buf.size(), state_};
  }

  /**
   * @brief Only for a Unix socket: the other side never sends file descriptors with its bytes.
   *
   * Saves a call of the system for many reads. If some come nevertheless, a read may wait although there is something.
   */
  void expect_no_files() noexcept { state_.kind = StreamState::Kind::NeverStopsEarly; }

  /**
   * @brief Asynchronously write data from a buffer.
   *
   * Waits for a Reactor event until the socket becomes writable.
   *
   * @param buf Buffer containing data to send.
   * @returns Number of bytes sent. error_code on failure.
   */
  StreamWrite write(std::span<const std::byte> buf) noexcept {
    return {fd_, {buf.data(), buf.size()}, buf.size(), state_};
  }

  /**
   * @brief Write the ENTIRE buffer, looping over short writes.
   *
   * Partial writes are the norm under back-pressure on a high-fan-out socket;
   * `write()` may send fewer bytes than requested. This retries until all bytes
   * are sent — prefer it over a hand-rolled short-write loop (a classic bug
   * that truncates responses or busy-loops).
   *
   * @param buf Bytes to send in full.
   * @returns empty Result on success; an error code (or connection_reset on a
   *          0-byte write) on failure.
   */
  [[nodiscard]] Step<Result<void>> write_all(std::span<const std::byte> buf) {
    while (!buf.empty()) {
      auto now = write(buf);
      if (!now.await_ready()) return write_rest(buf);
      const auto n = now.await_resume();
      if (const auto e = no_progress(n)) return std::unexpected(e);
      buf = buf.subspan(*n);
    }
    return Result<void>{};
  }

  /**
   * @brief Read EXACTLY `buf.size()` bytes, looping over short reads.
   *
   * @param buf Destination buffer; filled completely on success.
   * @returns empty Result on success; connection_reset if EOF arrives before
   *          the buffer is full, or the underlying read error.
   */
  [[nodiscard]] Step<Result<void>> read_exact(std::span<std::byte> buf) {
    while (!buf.empty()) {
      auto now = read(buf);
      if (!now.await_ready()) return read_rest(buf);
      const auto n = now.await_resume();
      if (const auto e = no_progress(n)) return std::unexpected(e);
      buf = buf.subspan(*n);
    }
    return Result<void>{};
  }

  /**
   * @brief Asynchronous scatter read from multiple buffers (readv).
   *
   * Waits for a Reactor read event, then calls `readv(2)`.
   *
   * @param bufs Array of iovec entries, each pointing to an independent buffer.
   * @returns Total bytes read. 0 on EOF. error_code on failure.
   */
  StreamReadv readv(std::span<iovec> bufs) noexcept {
    const detail::MsgOp<EventType::Read> op{bufs};
    return {fd_, op, op.size(), state_};
  }

  /**
   * @brief Asynchronous gather write to multiple buffers (writev).
   *
   * Waits for a Reactor write event, then calls `writev(2)`.
   *
   * @param bufs Array of const iovec entries, each pointing to a buffer to send.
   * @returns Total bytes sent. error_code on failure.
   */
  StreamWritev writev(std::span<const iovec> bufs) noexcept {
    const detail::MsgOp<EventType::Write> op{bufs};
    return {fd_, op, op.size(), state_};
  }

  // ─── Socket Options ──────────────────────────────────────────────────────

  /**
   * @brief Set the TCP_NODELAY option (disables Nagle's algorithm).
   *
   * Useful for low-latency applications that need small packets sent immediately
   * without buffering delay.
   *
   * @param v true to enable TCP_NODELAY, false to disable.
   */
  void set_nodelay(bool v) const noexcept {
    int flag = v ? 1 : 0;
    ::setsockopt(fd_, IPPROTO_TCP, TCP_NODELAY, &flag, sizeof(flag));
  }

  /**
   * @brief Set the SO_KEEPALIVE option (enables TCP keepalive).
   *
   * Periodically checks whether an idle connection is still alive.
   *
   * @param v true to enable keepalive, false to disable.
   */
  void set_keepalive(bool v) const noexcept {
    int flag = v ? 1 : 0;
    ::setsockopt(fd_, SOL_SOCKET, SO_KEEPALIVE, &flag, sizeof(flag));
  }

  // ─── Accessors ───────────────────────────────────────────────────────────

  /**
   * @brief Returns the underlying file descriptor.
   * @returns Socket fd. -1 if invalid.
   */
  [[nodiscard]] int fd() const noexcept { return fd_; }

  /** @brief Before another thread uses it, on the thread that has: nothing may wait for it. */
  void leave_reactor() noexcept {
    if (Reactor *r = Reactor::current(); r != nullptr && fd_ >= 0) r->forget(fd_);
    state_ = {};
  }

private:
  static Task<Result<TcpStream>> wait_for(TcpStream stream) {
    if (const int e = (co_await async_connected(stream.fd())).error; e != 0)
      co_return std::unexpected(std::error_code(e, std::system_category()));
    co_return unless_to_itself(std::move(stream));
  }
  /// Nobody listens at a port of this machine, and the system gives just that port to the socket that wants to connect: then
  /// it is connected to itself. A server could not have its port until that ends.
  static Result<TcpStream> unless_to_itself(TcpStream stream) noexcept {
    sockaddr_storage ours{};
    sockaddr_storage theirs{};
    socklen_t n = sizeof(ours);
    socklen_t m = sizeof(theirs);
    if (::getsockname(stream.fd_, reinterpret_cast<sockaddr *>(&ours), &n) == 0 && ::getpeername(stream.fd_, reinterpret_cast<sockaddr *>(&theirs), &m) == 0 &&
        n == m && std::memcmp(&ours, &theirs, n) == 0) {
      const linger now{.l_onoff = 1, .l_linger = 0}; // the port is free at once
      (void)::setsockopt(stream.fd_, SOL_SOCKET, SO_LINGER, &now, sizeof(now));
      return std::unexpected(std::make_error_code(std::errc::connection_refused));
    }
    return stream;
  }
  friend struct TcpStreamTest;
  static std::error_code no_progress(const Result<size_t> &n) noexcept {
    if (!n) return n.error();
    return *n == 0 ? std::make_error_code(std::errc::connection_reset) : std::error_code{};
  }
  Task<Result<void>> write_rest(std::span<const std::byte> buf) {
    while (!buf.empty()) {
      const auto n = co_await write(buf);
      if (const auto e = no_progress(n)) co_return std::unexpected(e);
      buf = buf.subspan(*n);
    }
    co_return Result<void>{};
  }
  Task<Result<void>> read_rest(std::span<std::byte> buf) {
    while (!buf.empty()) {
      const auto n = co_await read(buf);
      if (const auto e = no_progress(n)) co_return std::unexpected(e);
      buf = buf.subspan(*n);
    }
    co_return Result<void>{};
  }

  /** @brief The managed TCP socket file descriptor. */
  int fd_;
  StreamState state_;
};

} // namespace qbuem

/** @} */ // end of qbuem_net
