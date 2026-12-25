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
 * @brief Finds the body of a message in the bytes that follow the header, part by part.
 *
 * It keeps none of them. The size of a body is not limited, that of what surrounds it is.
 */
class HttpBodyReader {
public:
  /** @brief A body of known length. */
  explicit HttpBodyReader(uint64_t length = 0) noexcept : left_(length), complete_(length == 0) {}
  /** @brief A body with `Transfer-Encoding: chunked`. */
  [[nodiscard]] static HttpBodyReader chunked() noexcept;

  /**
   * @brief Take the next part of the body from the front of `data`.
   *
   * Without a part, either the body `is_complete()` and the rest of `data` is not part of it, or
   * more bytes are needed: then call again with the rest, at most 1 KiB, and the new ones after it.
   *
   * @return 0, or the HTTP status to answer with if the bytes are wrong.
   */
  [[nodiscard]] int next(std::string_view &data, std::string_view &part);

  /** @brief True once the end has been read, trailers included. */
  [[nodiscard]] bool is_complete() const noexcept { return complete_; }
  /** @brief Bytes that are known to follow: of the body, or of the current chunk. */
  [[nodiscard]] uint64_t left() const noexcept { return left_; }

private:
  uint64_t left_ = 0;
  uint64_t body_ = 0;        // announced so far, in chunks
  uint64_t around_ = 0;      // bytes of the lines between chunks
  size_t trailer_size_ = 0;
  bool chunked_ = false;
  bool in_chunk_ = false;    // the CRLF after a chunk is still to come
  bool last_chunk_ = false;  // in the trailer section
  bool complete_ = false;
};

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
  /// What it is waiting for, or how it has ended.
  enum class State : uint8_t { Head, Body, Complete, Error };

  /// Default limit of the body size: 1 MiB.
  static constexpr size_t MAX_BODY_SIZE   = 1u * 1024u * 1024u;
  /// Limit of request line and header together, and of a trailer section: 8 KiB.
  static constexpr size_t MAX_HEADER_SIZE = 8u * 1024u;

  HttpParser() = default;
  /// @param max_body_size More is an error, with status 413.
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

  /// Is the whole request there?
  [[nodiscard]] bool is_complete() const noexcept { return state_ == State::Complete; }
  /// How far it is.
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

  /**
   * @brief To read the body as it arrives, instead of going on with `parse()`.
   *
   * Only right after the call of `parse()` that has read the header, which may have failed with
   * 413. The body begins `head_size()` bytes behind the start of the data.
   */
  [[nodiscard]] HttpBodyReader body_reader() const noexcept {
    return chunked_ ? HttpBodyReader::chunked() : HttpBodyReader(body_length_);
  }
  /// Bytes of request line and header, with the empty line.
  [[nodiscard]] size_t head_size() const noexcept { return head_size_; }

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
  int         error_status_ = 0;
  size_t      max_body_     = MAX_BODY_SIZE;
  size_t      seen_         = 0;     // bytes looked at for the end of the header
  const char *base_         = nullptr; // where the header was when it was read
  size_t      head_size_    = 0;
  uint64_t    body_length_  = 0;
  size_t      total_        = 0;
  size_t      at_           = 0;     // next byte of a chunked body
  HttpBodyReader chunks_;
  std::string chunk_body_;
};

} // namespace qbuem
