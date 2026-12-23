#pragma once

#include <qbuem/http/request.hpp>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace qbuem {

/**
 * @brief Parser of HTTP/1.x requests.
 *
 * - Bodies with `Content-Length` and with `Transfer-Encoding: chunked`.
 * - Limits: 8 KiB of header, 64 fields, and a body size that can be set.
 * - Whatever another implementation might read as a different message is an error: bare LF,
 *   folded lines, spaces before a colon, repeated or contradicting lengths, control characters.
 *
 * Bytes are collected by the caller. Call `parse()` each time more have arrived, always with all
 * bytes of the request so far; the buffer may have moved. Nothing is read twice but the header
 * of a request that did not arrive in one piece. Use `reset()` before the next request.
 */
class HttpParser {
public:
  enum class State : uint8_t { Head, Body, Complete, Error };

  /// Default limit of the body size: 1 MiB.
  static constexpr size_t MAX_BODY_SIZE   = 1u * 1024u * 1024u;
  /// Limit of request line and header together, and of a trailer section: 8 KiB.
  static constexpr size_t MAX_HEADER_SIZE = 8u * 1024u;

  HttpParser() = default;
  explicit HttpParser(size_t max_body_size) noexcept : max_body_(max_body_size) {}

  /**
   * @brief Look at the request in `data`.
   *
   * @return The size of the request once it is complete, 0 as long as it is not, and nullopt if
   *         it is wrong: see `error_status()`. `req` refers to `data` and, for a chunked body, to
   *         this parser.
   */
  std::optional<size_t> parse(std::string_view data, Request &req);

  /** @brief Get ready for another request, keeping memory for its body. */
  void reset() noexcept;

  [[nodiscard]] bool is_complete() const noexcept { return state_ == State::Complete; }
  [[nodiscard]] State state()      const noexcept { return state_; }

  /** @brief True once the header has been read. Time to answer `Expect: 100-continue`. */
  [[nodiscard]] bool headers_complete() const noexcept { return state_ == State::Body || is_complete(); }

  /**
   * @brief HTTP status to answer with after an error.
   *
   * 400 bad syntax, 413 body too large, 431 header too large, 501 unknown transfer encoding,
   * 505 unknown version.
   */
  [[nodiscard]] int error_status() const noexcept { return error_status_; }

  /** @brief True when the request line declared HTTP/1.0 (no implicit keep-alive). */
  [[nodiscard]] bool is_http_1_0() const noexcept { return http_1_0_; }

  /** @brief True when the body arrives with Transfer-Encoding: chunked. */
  [[nodiscard]] bool is_chunked() const noexcept { return chunked_; }

  /** @brief Take the body of a chunked request, for a Request that outlives the parser. */
  [[nodiscard]] std::string take_chunked_body() noexcept { return std::move(chunk_body_); }

private:
  int parse_head(std::string_view data, Request &req);
  int parse_chunks(std::string_view data);

  std::optional<size_t> fail(int status) noexcept {
    error_status_ = status;
    state_        = State::Error;
    return std::nullopt;
  }

  State       state_        = State::Head;
  bool        chunked_      = false;
  bool        http_1_0_     = false;
  bool        in_chunk_     = false; // the CRLF after a chunk is still to come
  bool        last_chunk_   = false; // in the trailer section
  int         error_status_ = 0;
  size_t      max_body_     = MAX_BODY_SIZE;
  size_t      seen_         = 0;     // bytes looked at for the end of the header
  const char *base_         = nullptr; // where the header was when it was read
  size_t      head_size_    = 0;
  size_t      body_length_  = 0;
  size_t      total_        = 0;
  size_t      at_           = 0;     // next byte of a chunked body
  size_t      chunk_left_   = 0;
  size_t      trailer_size_ = 0;
  std::string chunk_body_;
};

} // namespace qbuem
