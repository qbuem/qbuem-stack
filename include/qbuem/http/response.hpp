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
#include <qbuem/core/text.hpp>
#include <qbuem/core/task.hpp>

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
  /// The cookie is sent for paths that begin with this.
  std::string path       = "/";
  /// Empty: only for the host that has set it.
  std::string domain = {};      // empty → omit Domain attribute
  /// "Strict", "Lax" or "None". Empty: the browser decides.
  std::string same_site  = "";  // "Strict" | "Lax" | "None" | "" (omit)
  /// Seconds that it is kept. Below 0: until the browser is closed.
  int         max_age    = -1;  // < 0 → omit Max-Age (session cookie)
  /// Scripts of the page cannot read it.
  bool        http_only  = false;
  /// Sent over HTTPS only.
  bool        secure     = false;
};

class Response;

/// Sends parts of a response while the handler is running.
class ResponseStream {
public:
  /// What is sent at a time.
  struct Part {
    /// For its status and header, when it is the first part.
    const Response &response;
    std::string_view bytes; ///< As they go to the client, unless the protocol has its own framing.
    bool first; ///< Status and header have not been sent yet.
    bool last; ///< Nothing follows.
  };
  ResponseStream() = default;
  ResponseStream(const ResponseStream &) = delete;
  ResponseStream &operator=(const ResponseStream &) = delete;
  virtual ~ResponseStream() = default;
  /// @returns False if the client is gone. The bytes stay valid until then.
  virtual Step<bool> send(Part part) = 0;
  /// False if the client is known to be gone. From any thread.
  [[nodiscard]] virtual bool is_open() const noexcept { return true; }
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

  /// Set the status. It is 200 if nobody does.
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

  /// Set the body, as a copy.
  Response &body(std::string_view b);

  /** @brief Take over a string as the body, without copying it. */
  template <typename S>
    requires std::same_as<S, std::string>
  Response &body(S &&b) noexcept {
    body_ = std::move(b);
    return *this;
  }

  /** @brief Exchange the body for @p other, so that the memory of both is used again. */
  Response &swap_body(std::string &other) noexcept {
    body_.swap(other);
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
  [[nodiscard]] bool has_trailers() const noexcept { return !trailers_.empty(); }

  /** @brief Return the encoded trailer block (including terminal CRLF). */
  [[nodiscard]] std::string encode_trailers() const;

  /**
   * @brief Append a Set-Cookie response header.
   *
   * Multiple cookies are supported; each call appends one Set-Cookie line. A ';' in the name or the value becomes a
   * space, like the end of a line: what comes after it would be an attribute, such as `Domain`.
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
    std::array<char, detail::kHttpDateSize + 1> date; // NOLINT(cppcoreguidelines-pro-type-member-init)
    if (!detail::put_http_date(date.data(), t)) return *this;
    return header("Last-Modified", std::string_view(date.data(), detail::kHttpDateSize));
  }

  /**
   * @brief Return the value of a response header (empty string_view if not set).
   *
   * Names are compared without regard to case. The view is valid until the header is changed.
   */
  [[nodiscard]] std::string_view get_header(std::string_view key) const noexcept;

  /// Calls `f(name, value)` for every header field, in order.
  template <typename F>
  void for_each_header(F &&f) const { for_each_line(fields_, f); }
  /// `f(name, value)` for each trailer.
  template <typename F>
  void for_each_trailer(F &&f) const { for_each_line(trailers_, f); }

  /** @brief Return the response body. */
  [[nodiscard]] std::string_view get_body() const { return body_; }

  /** @brief Return the HTTP status code. */
  [[nodiscard]] int status_code() const { return status_code_; }

  /// The whole response as HTTP/1.1.
  [[nodiscard]] std::string serialize() const;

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
  [[nodiscard]] std::string serialize_header() const;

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
  [[nodiscard]] bool has_sendfile() const noexcept { return !sendfile_path_.empty(); }
  /// The file to be sent, empty if there is none.
  [[nodiscard]] const std::string &get_sendfile_path() const noexcept { return sendfile_path_; }
  /// Bytes of the file to be sent.
  [[nodiscard]] size_t sendfile_size() const noexcept { return sendfile_size_; }

  /** @brief True when response uses chunked transfer encoding. */
  [[nodiscard]] bool is_chunked() const noexcept { return chunked_; }
  /** @brief Returns the pre-encoded chunked body (framing included). */
  [[nodiscard]] std::string_view chunk_buf() const noexcept { return chunk_buf_; }

  // ── Streaming ──────────────────────────────────────────────────────────────
  // Without flush() a response is sent when the handler has returned. An AsyncHandler can send
  // parts of it before: co_await flush() after chunk(). Where that is not possible (HTTP/1.0,
  // HEAD, plain handlers) flush() does nothing, and everything is sent at the end.

  /**
   * @brief Send the header, if that has not been done, and the chunks so far.
   *
   * Returns when the kernel has taken it all. If the client does not take anything for the
   * write timeout of the App, the connection is given up; is_stream_open() is false then.
   *
   * What another coroutine flushes meanwhile is sent after that, by this one.
   */
  Step<void> flush();
  /// flush(), and the end of the response. Happens by itself when the handler returns.
  Step<void> flush_end();

  /// Part of the response has been sent: status and header cannot be changed any more.
  [[nodiscard]] bool is_streamed() const noexcept { return streamed_; }
  /// The end of the response has been sent.
  [[nodiscard]] bool is_stream_ended() const noexcept { return stream_ended_; }
  /// flush() can send something. A loop that streams should end when this is false: the client is gone.
  [[nodiscard]] bool is_stream_open() const noexcept { return stream_ != nullptr && stream_->is_open(); }
  /// Bytes of the body that have been sent by flush().
  [[nodiscard]] std::size_t streamed_bytes() const noexcept { return streamed_bytes_; }

  /// For connections: false if the protocol has no chunks (HTTP/1.0) or its own framing. chunk()
  /// then adds to the body. Not changed by clear().
  void set_framed(bool framed) noexcept { framed_ = framed; }
  /// See set_framed().
  [[nodiscard]] bool is_framed() const noexcept { return framed_; }
  /// For connections: where flush() sends to.
  void set_stream(ResponseStream *stream) noexcept { stream_ = stream; }

private:
  void append_field(std::string_view key, std::string_view value);

  template <typename F>
  static void for_each_line(std::string_view lines, F &f) {
    while (!lines.empty()) {
      const size_t end = lines.find("\r\n");
      const size_t colon = lines.find(':');
      std::string_view value = lines.substr(colon + 1, end - colon - 1);
      while (!value.empty() && (value.front() == ' ' || value.front() == '\t')) value.remove_prefix(1);
      while (!value.empty() && (value.back() == ' ' || value.back() == '\t')) value.remove_suffix(1);
      f(lines.substr(0, colon), value);
      lines.remove_prefix(end + 2);
    }
  }

  int         status_code_ = 200;
  std::string fields_; // header fields as they are sent: "Name: value\r\n" each
  uint64_t names_ = 0; // detail::name_bit() of each, and maybe of some that have gone
  std::string body_;

  // Zero-copy sendfile path (empty = not set)
  std::string sendfile_path_;
  size_t      sendfile_size_ = 0;

  // Chunked transfer encoding accumulator
  bool        chunked_      = false;
  bool        ended_        = false; // end_chunks() was called
  bool        framed_       = true;
  std::string chunk_buf_;   // encoded chunked body (framing included)

  ResponseStream *stream_ = nullptr;
  std::string part_;         // what is being sent
  bool sending_ = false;     // and that is not finished
  bool flush_again_ = false; // somebody wanted to send meanwhile
  bool end_again_ = false;
  bool        streamed_      = false;
  bool        stream_ended_  = false;
  std::size_t streamed_bytes_ = 0;

  struct Sending { // one part; given up if it ends before finish()
    Response *response;
    explicit Sending(Response *r) noexcept : response(r) {}
    Sending(Sending &&o) noexcept : response(std::exchange(o.response, nullptr)) {}
    Sending(const Sending &) = delete;
    Sending &operator=(const Sending &) = delete;
    Sending &operator=(Sending &&) = delete;
    ~Sending() { if (response != nullptr) response->sending_given_up(); }
  };
  Step<void> send_part(bool end);
  static Task<void> wait_for_part(Sending sending, Step<bool> step, bool end);
  void part_sent(bool ok, bool end) noexcept;
  void sending_given_up() noexcept;

  std::string trailers_; // fields sent after the last chunk (RFC 9110 §6.5), like fields_
};

/** @brief Reason phrase of a status code, "Unknown" if it has none. */
[[nodiscard]] std::string_view reason_phrase(int status) noexcept;

} // namespace qbuem

/** @} */
