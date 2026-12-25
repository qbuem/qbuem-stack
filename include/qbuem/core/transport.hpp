#pragma once

/**
 * @file qbuem/core/transport.hpp
 * @brief ITransport — one interface for streams with and without TLS
 * @defgroup qbuem_transport Transport
 * @ingroup qbuem_core
 *
 * For protocols that should run over plain TCP and over TLS. There is no TLS in this library, because it depends on
 * no other: derive from this class with the one of your choice, and `fetch()` can use it. The servers have none
 * either: put a proxy that ends it in front of them.
 * @{
 */

#include <qbuem/common.hpp>
#include <qbuem/core/task.hpp>

#include <cstddef>
#include <span>
#include <string_view>
#include <system_error>

namespace qbuem {

/**
 * @brief Abstract interface for a bidirectional stream transport layer.
 *
 * Both a plain TCP connection and a TLS wrapper are represented via this
 * interface. All I/O methods are non-blocking coroutines that suspend on the
 * Reactor thread without blocking.
 *
 * ### Lifetime Rules
 * - One `read()` and one `write()` may wait at the same time, not two of a kind.
 * - No operation may wait during `close()` or when the transport is destroyed, none may start
 *   afterwards.
 * - Destroying need not close: see the implementation.
 *
 * ### Implementation Guide
 * - `read()`:  On EAGAIN/EWOULDBLOCK register a read event with the Reactor and co_await.
 * - `write()`: On send-buffer saturation register a write event with the Reactor and co_await.
 * - TLS: Calling `read()`/`write()` before `handshake()` completes must return an error.
 */
class ITransport {
public:
  virtual ~ITransport() = default;

  /**
   * @brief Read data into `buf`.
   *
   * @param buf Receive buffer. Returns 0 immediately if the size is 0.
   * @returns Number of bytes read. 0 on EOS (EOF/connection closed).
   *          On error, an `errc::*` code.
   */
  virtual Step<Result<size_t>> read(std::span<std::byte> buf) = 0;

  /**
   * @brief Read what is there, without waiting: `errc::operation_would_block` if that is nothing.
   *
   * For code that waits for the socket in its own way. `read()` is no way to find out: it may know that
   * waiting is due without looking at the socket, and leaves that to the reactor.
   */
  [[nodiscard]] virtual Result<size_t> try_read(std::span<std::byte> /*buf*/) {
    return std::unexpected(std::make_error_code(std::errc::operation_not_supported));
  }

  /**
   * @brief Transmit data from `buf`: at least one byte, not necessarily all.
   *
   * @param buf Send buffer. Returns 0 immediately if empty.
   * @returns Number of bytes sent.
   */
  virtual Step<Result<size_t>> write(std::span<const std::byte> buf) = 0;

  /**
   * @brief Perform the TLS handshake.
   *
   * Plain TCP implementations return `ok()` immediately as a no-op.
   * TLS implementations must complete the handshake before `read()`/`write()` can be used.
   *
   * @returns `ok()` on success. TLS alert code on failure.
   */
  virtual Step<Result<void>> handshake() = 0;

  /**
   * @brief Close the transport layer.
   *
   * TLS implementations send a `close_notify` alert.
   * TCP implementations call `shutdown(SHUT_WR)` then close the socket.
   *
   * Calling this on an already-closed transport is a no-op.
   */
  virtual Step<Result<void>> close() = 0;

  /**
   * @brief Whether an unused connection can be used once more: nothing has arrived, not even its end.
   *
   * One that cannot tell says yes.
   */
  [[nodiscard]] virtual bool is_quiet() noexcept { return true; }

  /** @brief Before another thread uses it, on the thread that has: nothing may wait for it. */
  virtual void leave_reactor() noexcept {}

  /**
   * @brief Return the protocol name negotiated via ALPN.
   *
   * Only valid after a successful TLS handshake.
   *
   * @returns `"h2"` (HTTP/2), `"http/1.1"` (HTTP/1.1), or `""` (no negotiation).
   */
  [[nodiscard]] virtual std::string_view negotiated_protocol() const noexcept { return ""; }

  /**
   * @brief Return the peer X.509 certificate fingerprint (optional).
   *
   * Used for client authentication in mTLS environments.
   * Returns an empty string if not supported.
   */
  [[nodiscard]] virtual std::string_view peer_certificate_fingerprint() const noexcept {
    return "";
  }
};

} // namespace qbuem

/** @} */
