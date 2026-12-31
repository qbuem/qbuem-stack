#pragma once

/**
 * @file qbuem/transport/plain_transport.hpp
 * @brief Concrete ITransport implementation for plain TCP connections.
 * @defgroup qbuem_transport_impl Transport Implementations
 * @ingroup qbuem_transport
 *
 * `PlainTransport` is a concrete `ITransport` implementation that uses
 * a plain TCP fd without TLS.
 *
 * ### Design principles
 * - Fully implements the `ITransport` interface
 * - Reactor-based async I/O via `AsyncRead` / `AsyncWrite` awaiters
 * - `handshake()`: returns ok() immediately since this is plain TCP (no-op)
 * - `close()`: closes the fd after `shutdown(SHUT_WR)`
 * @{
 */

#include <qbuem/common.hpp>
#include <qbuem/core/error.hpp>
#include <qbuem/core/awaiters.hpp>
#include <qbuem/core/task.hpp>
#include <qbuem/core/transport.hpp>

#include <cerrno>
#include <span>
#include <sys/socket.h>
#include <unistd.h>

namespace qbuem {

/**
 * @brief Concrete ITransport implementation for plain TCP connections.
 *
 * Wraps a non-blocking TCP socket fd and implements the `ITransport` interface.
 * Performs direct reads and writes to the socket without TLS processing.
 *
 * ### Typical usage pattern
 * @code
 * // The socket of a connection, no longer owned by anyone else
 * auto transport = std::make_unique<PlainTransport>(client_fd);
 * auto n = co_await transport->read(buffer);
 * co_await transport->close();
 * @endcode
 *
 * @note The destructor does not close the fd. Close it by calling `close()` explicitly
 *       or when the owning TcpStream is destroyed.
 *       Use this class when fd lifetime is managed externally.
 */
class PlainTransport : public ITransport {
public:
  /**
   * @brief Constructs a PlainTransport with the specified fd.
   *
   * @param fd Non-blocking TCP socket file descriptor.
   *           Must have `O_NONBLOCK` set.
   */
  explicit PlainTransport(int fd) noexcept : fd_(fd) {}

  /**
   * @brief Destructor.
   *
   * Does not close the fd. The fd lifetime is managed by the caller.
   * Call `close()` explicitly if this instance should own the fd.
   */
  ~PlainTransport() override = default;

  // ─── ITransport implementation ──────────────────────────────────────────

  /**
   * @brief Asynchronously reads data from the socket.
   *
   * Waits only if there is no data yet.
   *
   * @param buf Buffer to store received data. Returns 0 immediately if empty.
   * @returns Number of bytes read. 0 on EOF/connection close. error_code on error.
   */
  Step<Result<size_t>> read(std::span<std::byte> buf) override {
    if (buf.empty()) return Result<size_t>(0);
    return detail::step_of(StreamRead{fd_, {buf.data(), buf.size()}, buf.size(), state_});
  }

  /** @brief Reads what is there, without waiting. */
  [[nodiscard]] Result<size_t> try_read(std::span<std::byte> buf) override {
    if (buf.empty()) return Result<size_t>(0);
    StreamRead now{fd_, {buf.data(), buf.size()}, buf.size(), state_};
    (void)now.attempt();
    return now.await_resume();
  }

  /**
   * @brief Asynchronously writes data to the socket.
   *
   * Waits only if the socket has no room.
   *
   * @param buf Data buffer to send. Returns 0 immediately if empty.
   * @returns Number of bytes sent. error_code on error.
   */
  Step<Result<size_t>> write(std::span<const std::byte> buf) override {
    if (buf.empty()) return Result<size_t>(0);
    return detail::step_of(StreamWrite{fd_, {buf.data(), buf.size()}, buf.size(), state_});
  }

  /**
   * @brief TLS handshake (no-op for plain TCP).
   *
   * No handshake is required for plain TCP connections, so ok() is returned immediately.
   *
   * @returns Always `Result<void>{}`.
   */
  Step<Result<void>> handshake() override {
    return Result<void>{};
  }

  /**
   * @brief Closes the transport layer.
   *
   * Terminates writes via `shutdown(SHUT_WR)` and then closes the fd.
   * Is a no-op if already closed.
   *
   * @returns `Result<void>{}` on success, error code on failure.
   */
  Step<Result<void>> close() override {
    if (fd_ < 0) {
      return Result<void>{};
    }
    int fd = fd_;
    fd_ = -1;
    // Send FIN by shutting down writes (receive side remains open)
    ::shutdown(fd, SHUT_WR);
    if (::close(fd) != 0) {
      return qbuem::detail::system_failure();
    }
    return Result<void>{};
  }

  /**
   * @brief Returns the ALPN negotiated protocol (empty string for plain TCP).
   * @returns Always `""`.
   */
  std::string_view negotiated_protocol() const noexcept override {
    return "";
  }

  // ─── Accessors ───────────────────────────────────────────────────────────

  /**
   * @brief Returns the internal file descriptor.
   * @returns Socket fd. -1 after close().
   */
  int fd() const noexcept { return fd_; }

private:
  /** @brief The managed TCP socket file descriptor. */
  int fd_;
  StreamState state_;
};

} // namespace qbuem

/** @} */ // end of qbuem_transport_impl
