#pragma once

/**
 * @file qbuem/http/response.hpp
 * @brief HTTP response builder — status code, header, and body chain API.
 * @defgroup qbuem_http_response HTTP Response
 * @ingroup qbuem_http
 *
 * Response uses the builder pattern; chain status(), header(), and body().
 * chunk()/end_chunks() for chunked transfer, sendfile_path() for zero-copy
 * file serving, set_cookie() for cookie configuration.
 * @{
 */

#include <qbuem/common.hpp>
#include <qbuem/core/task.hpp>   // Task<void> for the streaming flush API

#include <array>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <string>
#include <string_view>
#include <utility>

namespace qbuem {

/** @brief Options for the Set-Cookie response header. */
struct CookieOptions {
  std::string path       = "/";
  std::string domain;           // empty → omit Domain attribute
  std::string same_site  = "";  // "Strict" | "Lax" | "None" | "" (omit)
  int         max_age    = -1;  // < 0 → omit Max-Age (session cookie)
  bool        http_only  = false;
  bool        secure     = false;
};

/**
 * @brief HTTP Response builder.
 *
 * Use body() with a pre-serialized string for structured data (JSON, etc.).
 * There is intentionally no built-in JSON method — serialize with whichever
 * library you choose and pass the result to body().
 *
 * Cookie example:
 *   res.set_cookie("session", "abc123",
 *                  CookieOptions{.http_only=true, .same_site="Lax"});
 */
class Response {
public:
  Response() = default;

  Response &status(int code);

  /**
   * @brief Set a header field, replacing an earlier one of that name in any case.
   *
   * CR, LF and NUL in the value become spaces, so that data from a request cannot add fields or
   * end the header. A name that is not an HTTP token is ignored, and so are `Content-Length` and
   * `Transfer-Encoding`, which follow from the body. `Set-Cookie` is added, never replaced.
   */
  Response &header(std::string_view key, std::string_view value);

  /** @brief Add a header field, keeping earlier ones of the same name (`Link`, `Vary`). */
  Response &add_header(std::string_view key, std::string_view value);

  Response &body(std::string_view b);

  /** @brief Take over a string as the body, without copying it. */
  template <typename S>
    requires std::same_as<S, std::string>
  Response &body(S &&b) noexcept {
    body_ = std::move(b);
    return *this;
  }

  /**
   * @brief Append a chunk to a chunked-encoding response.
   *
   * Call chunk() one or more times instead of body() to stream a response
   * using HTTP/1.1 Transfer-Encoding: chunked.  The final response is
   * serialized with chunked framing; no Content-Length is emitted.
   *
   * Example:
   *   res.chunk("Hello, ").chunk("world!").end_chunks();
   */
  Response &chunk(std::string_view data);

  /**
   * @brief Finalize a chunked response (appends the terminal 0-length chunk).
   *
   * Must be called after all chunk() calls.  Sets Transfer-Encoding: chunked
   * and clears Content-Length from the response.
   */
  Response &end_chunks();

  /**
   * @brief Add an HTTP Trailer header field (RFC 7230 §4.1.2).
   *
   * Trailers are header-like fields sent AFTER the last chunk in a
   * chunked-encoded response.  They allow including metadata (e.g. checksums,
   * server timing, digital signatures) that is only known after the body has
   * been generated.
   *
   * Must be used together with chunked transfer encoding (chunk() / end_chunks()).
   * The `Trailer` header is added automatically to announce the trailer names.
   *
   * Example:
   *   res.chunk("data...").end_chunks()
   *      .trailer("X-Checksum", "sha256=abc123")
   *      .trailer("Server-Timing", "db;dur=12");
   *
   * @param key   Trailer field name (must not be Transfer-Encoding / Content-Length).
   * @param value Trailer field value.
   */
  Response &trailer(std::string_view key, std::string_view value);

  /** @brief True when at least one trailer has been added. */
  bool has_trailers() const noexcept { return !trailers_.empty(); }

  /** @brief Return the encoded trailer block (including terminal CRLF). */
  std::string encode_trailers() const;

  /**
   * @brief Append a Set-Cookie response header.
   *
   * Multiple cookies are supported; each call appends one Set-Cookie line.
   */
  Response &set_cookie(std::string_view name, std::string_view value,
                       const CookieOptions& opts = CookieOptions{});

  /**
   * @brief Set the ETag response header.
   *
   * The value is wrapped in double-quotes to form a strong entity-tag per
   * RFC 7232.  Pass an already-quoted string to use a weak ETag (W/"...").
   *
   * Example:
   *   res.etag("abc123");         // ETag: "abc123"
   *   res.etag("W/\"v2\"");       // ETag: W/"v2"  (weak, caller quotes)
   */
  Response &etag(std::string_view value) {
    // If the caller already quoted the value, use as-is; otherwise wrap it.
    if (!value.empty() && value.front() == '"')
      return header("ETag", value);
    if (value.size() >= 2 && value[0] == 'W' && value[1] == '/')
      return header("ETag", value);
    return header("ETag", "\"" + std::string(value) + "\"");
  }

  /**
   * @brief Set the Last-Modified response header from a UTC time_t.
   *
   * Formats the timestamp as an HTTP-date (RFC 7231 §7.1.1.1).
   */
  Response &last_modified(std::time_t t) {
    std::tm tm{};
    gmtime_r(&t, &tm);
    std::array<char, 48> buf{};
    std::strftime(buf.data(), buf.size(), "%a, %d %b %Y %H:%M:%S GMT", &tm);
    return header("Last-Modified", buf.data());
  }

  /**
   * @brief Return the value of a response header (empty string_view if not set).
   *
   * Names are compared without regard to case. The view is valid until the header is changed.
   */
  [[nodiscard]] std::string_view get_header(std::string_view key) const noexcept;

  /** @brief Return the response body. */
  std::string_view get_body() const { return body_; }

  /** @brief Return the HTTP status code. */
  int status_code() const { return status_code_; }

  std::string serialize() const;

  /**
   * @brief Append status line, header and empty line to `out`.
   *
   * @param length Value of `Content-Length`; negative for none.
   * @param extra  More complete header lines, each with its CRLF.
   */
  void append_header(std::string &out, int64_t length, std::string_view extra = {}) const;

  /** @brief Whether this status can have a body at all: not 1xx, 204 and 304. */
  [[nodiscard]] bool may_have_body() const noexcept {
    return status_code_ >= 200 && status_code_ != 204 && status_code_ != 304;
  }

  /** @brief Make it as new, but keep the memory of its buffers for the next use. */
  void clear() noexcept;

  /**
   * @brief Build only the HTTP response header (status line + headers).
   *
   * Used with writev() scatter-gather to send header + body in one syscall
   * without concatenating them into a single allocation.
   */
  std::string serialize_header() const;

  /**
   * @brief Opt-in zero-copy file serving via sendfile(2) on Linux.
   *
   * Instead of reading the file into body(), stores the filesystem path.
   * The send loop calls sendfile() after sending the HTTP header,
   * transferring file data directly from page-cache to socket — no user-space
   * copy and no heap allocation for the file body.
   *
   * Content-Length must be set before calling this if the file size is known.
   * On non-Linux platforms the caller is responsible for setting body() instead.
   *
   * @param path   Absolute or relative filesystem path to the file.
   * @param size   File size in bytes (used for Content-Length).
   */
  Response &sendfile_path(std::string_view path, size_t size);

  /** @brief True when send should use sendfile() rather than write(). */
  bool has_sendfile() const noexcept { return !sendfile_path_.empty(); }
  const std::string &get_sendfile_path() const noexcept { return sendfile_path_; }
  size_t sendfile_size() const noexcept { return sendfile_size_; }

  /** @brief True when response uses chunked transfer encoding. */
  bool is_chunked() const noexcept { return chunked_; }
  /** @brief Returns the pre-encoded chunked body (framing included). */
  std::string_view chunk_buf() const noexcept { return chunk_buf_; }

  // ── Streaming (flush-on-suspend) — opt-in true chunked/SSE streaming ────────
  // Without this, chunk()/SSE buffer into chunk_buf_ and only reach the socket
  // when the handler returns. When the connection injects a socket fd (async
  // handlers only — see App::listen), flush() writes the pending chunk buffer to
  // the socket MID-handler, sending the HTTP header on the first flush, so a
  // long-lived SSE/stream loop streams live. No-op if set_stream_fd was not called
  // (every existing response is unchanged: stream_fd_ stays -1, streamed_ false).

  /** @brief Inject the connection's socket fd to enable mid-handler streaming. */
  void set_stream_fd(int fd) noexcept { stream_fd_ = fd; }
  /** @brief True once flush() has written part of the response to the socket. */
  bool is_streamed() const noexcept { return streamed_; }
  /** @brief True once flush_end() has written the end of the response. */
  bool is_stream_ended() const noexcept { return stream_ended_; }
  /** @brief True while the stream fd is live; becomes false after a failed flush
   *  (client disconnect) — a streaming loop should stop when this goes false. */
  bool is_stream_open() const noexcept { return stream_fd_ >= 0; }
  /** @brief Total bytes flushed to the socket by flush()/flush_end(). */
  std::size_t streamed_bytes() const noexcept { return streamed_bytes_; }

  /**
   * @brief Flush the pending chunk buffer to the socket (header first).
   *
   * No-op unless set_stream_fd() was called. Sends the serialized HTTP header
   * (with Transfer-Encoding: chunked) on the first flush, then the accumulated
   * chunk frames, then clears the buffer. Must run on the connection's reactor
   * thread (uses Reactor::current()). After any flush, is_streamed() is true and
   * the connection skips its normal post-handler send.
   */
  qbuem::Task<void> flush();

  /** @brief Flush any remainder + the terminal 0-length chunk, closing the stream. */
  qbuem::Task<void> flush_end();

private:
  void append_field(std::string_view key, std::string_view value);

  int         status_code_ = 200;
  std::string fields_; // header fields as they are sent: "Name: value\r\n" each
  std::string body_;

  // Zero-copy sendfile path (empty = not set)
  std::string sendfile_path_;
  size_t      sendfile_size_ = 0;

  // Chunked transfer encoding accumulator
  bool        chunked_      = false;
  bool        ended_        = false; // end_chunks() was called
  std::string chunk_buf_;   // encoded chunked body (framing included)

  // Streaming (flush-on-suspend) state — see set_stream_fd()/flush().
  int         stream_fd_     = -1;     // socket fd injected by the connection (-1 = buffered)
  bool        header_sent_   = false;  // HTTP header already written to the socket
  bool        streamed_      = false;  // some bytes already streamed → skip post-handler send
  bool        stream_ended_  = false;  // the terminal chunk is written
  std::size_t streamed_bytes_ = 0;     // bytes written by flush()/flush_end()

  std::string trailers_; // fields sent after the last chunk (RFC 9110 §6.5), like fields_
};

/** @brief Reason phrase of a status code, "Unknown" if it has none. */
[[nodiscard]] std::string_view reason_phrase(int status) noexcept;

} // namespace qbuem

/** @} */
