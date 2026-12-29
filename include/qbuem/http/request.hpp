#pragma once

/**
 * @file qbuem/http/request.hpp
 * @brief HTTP request value type — method, path, header, and body accessors.
 * @defgroup qbuem_http_request HTTP Request
 * @ingroup qbuem_http
 *
 * Request is an immutable value type. body() returns raw bytes;
 * JSON parsing is the application's responsibility.
 * Convenience accessors: query(), cookie(), form(), param().
 * path() returns only the part before '?'.
 * @{
 */

#include <qbuem/common.hpp>
#include <qbuem/core/task.hpp>

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace qbuem {

// ---------------------------------------------------------------------------
// Header-name / header-token helpers (RFC 9110: field names and most field
// tokens are case-insensitive). ASCII only, locale-independent, no allocation.
// ---------------------------------------------------------------------------
/// Are they the same but for upper and lower case? Only for ASCII letters.
[[nodiscard]] constexpr bool ascii_iequals(std::string_view a,
                                           std::string_view b) noexcept {
  if (a.size() != b.size()) return false;
  for (size_t i = 0; i < a.size(); ++i) {
    char x = a[i];
    char y = b[i];
    if (x == y) continue;
    if (x >= 'A' && x <= 'Z') x = static_cast<char>(x + 32);
    if (y >= 'A' && y <= 'Z') y = static_cast<char>(y + 32);
    if (x != y) return false;
  }
  return true;
}

namespace detail {
/// One of 64 bits for a field name, the same in any case. Of a set of names it tells at once that another one is not
/// in it, unless both have the same bit.
[[nodiscard]] constexpr uint64_t name_bit(std::string_view name) noexcept {
  if (name.empty()) return 1;
  const auto lower = [](char c) { return static_cast<unsigned>(static_cast<unsigned char>(c)) | 0x20U; };
  return uint64_t{1} << ((lower(name.front()) + name.size() * 5 + lower(name.back()) * 11) & 63U);
}
} // namespace detail

/** Strip optional whitespace (SP / HTAB) from both ends of a field value. */
[[nodiscard]] constexpr std::string_view trim_ows(std::string_view s) noexcept {
  while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
  while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) s.remove_suffix(1);
  return s;
}

/** True when the comma-separated list @p value contains @p token. */
[[nodiscard]] constexpr bool header_has_token(std::string_view value,
                                              std::string_view token) noexcept {
  while (!value.empty()) {
    const size_t comma = value.find(',');
    if (ascii_iequals(trim_ows(value.substr(0, comma)), token)) return true;
    if (comma == std::string_view::npos) break;
    value.remove_prefix(comma + 1);
  }
  return false;
}

/// The method of a request.
enum class Method { Get, Post, Put, Delete, Patch, Options, Head, Unknown };

/// `Method::Unknown` if it is none of them. Upper case only.
inline Method string_to_method(std::string_view m) {
  if (m == "GET")     return Method::Get;
  if (m == "POST")    return Method::Post;
  if (m == "PUT")     return Method::Put;
  if (m == "DELETE")  return Method::Delete;
  if (m == "PATCH")   return Method::Patch;
  if (m == "OPTIONS") return Method::Options;
  if (m == "HEAD")    return Method::Head;
  return Method::Unknown;
}

/** @brief "GET" for `Method::Get`, "UNKNOWN" for `Method::Unknown`. */
[[nodiscard]] inline std::string_view method_to_string(Method m) noexcept {
  switch (m) {
  case Method::Get: return "GET";
  case Method::Post: return "POST";
  case Method::Put: return "PUT";
  case Method::Delete: return "DELETE";
  case Method::Patch: return "PATCH";
  case Method::Options: return "OPTIONS";
  case Method::Head: return "HEAD";
  case Method::Unknown: break;
  }
  return "UNKNOWN";
}

/** @brief Where a request gets its body from while it is still arriving. */
class RequestStream {
public:
  RequestStream() = default;
  RequestStream(const RequestStream &) = delete;
  RequestStream &operator=(const RequestStream &) = delete;
  virtual ~RequestStream() = default;

  /// The next part of the body, empty at the end. Valid until the next call.
  virtual Step<std::string_view> read() = 0;
  /// Has the whole body been read?
  [[nodiscard]] virtual bool is_complete() const noexcept = 0;
  /// Whether read() will not wait from here on. May say no if it does not know.
  [[nodiscard]] virtual bool has_arrived() const noexcept { return is_complete(); }
};

/**
 * @brief HTTP Request.
 *
 * Body is exposed as raw bytes via body(). JSON parsing is the application's
 * responsibility — use your preferred library (simdjson, nlohmann/json, glaze,
 * …) directly on body().
 *
 * Convenience accessors:
 *   query(key)  — URL query parameter (?key=val)
 *   cookie(key) — Cookie header field (Cookie: key=val; ...)
 *   form(key)   — application/x-www-form-urlencoded body field
 *   param(key)  — URL path parameter (:name segments)
 *
 * The path() accessor returns only the path component (before '?').
 */
class Request {
public:
  Request() = default;

  /// Its method.
  Method           method()        const { return method_; }
  /// The path without the query, as it came: `%20` is still `%20`.
  std::string_view path()          const { return path_; }
  /// The body, if it is all there. See read() for one that is still arriving.
  std::string_view body()          const { return body_; }
  /// What comes after the `?`, still encoded.
  std::string_view query_string()  const { return query_string_; }

  /**
   * @brief The next part of the body, valid until the next call. Empty at the end.
   *
   * For handlers registered with `App::stream()`: they start when the header is there, `body()`
   * is empty unless everything has come at once, and the client can send only as much as is read.
   * The size is not limited, count it yourself. Everywhere else this gives the whole body at once.
   */
  Step<std::string_view> read() const {
    if (stream_ != nullptr) return stream_->read();
    return std::exchange(body_read_, true) ? std::string_view{} : body_;
  }

  /** @brief After `read()` gave nothing: whether that was the end, and not a broken connection. */
  [[nodiscard]] bool is_complete() const noexcept { return stream_ == nullptr || stream_->is_complete(); }

  /** @brief All of the body is there: `read()` will not wait any more. */
  [[nodiscard]] bool has_arrived() const noexcept { return stream_ == nullptr || stream_->has_arrived(); }

  /**
   * Return the client IP address as seen by the server's accept() call.
   *
   * This is the immediate peer address (may be a load-balancer or proxy IP).
   * Behind proxies of your own use `middleware::client_address()`. Do not read `X-Forwarded-For`
   * with `header()`: its first line may come from the client, who can write anything.
   */
  std::string_view remote_addr()   const { return remote_addr_; }

  /** Return a header value. Field names are case-insensitive (RFC 9110 §5.1). */
  std::string_view header(std::string_view key) const noexcept {
    if ((header_names_ & detail::name_bit(key)) == 0) return {};
    for (uint8_t i = 0; i < header_count_; ++i)
      if (ascii_iequals(headers_flat_[i].first, key))
        return headers_flat_[i].second;
    return {};
  }

  /**
   * @brief The value of a field that is there several times: 0 is the last line of that name, 1 the one before it.
   *
   * For what proxies add at the end. `header()` gives the first line, which the client may have written.
   */
  std::string_view header_from_last(std::string_view key, size_t n = 0) const noexcept {
    if ((header_names_ & detail::name_bit(key)) == 0) return {};
    for (size_t i = header_count_; i-- > 0;)
      if (ascii_iequals(headers_flat_[i].first, key) && n-- == 0)
        return headers_flat_[i].second;
    return {};
  }

  /// The part of the path that a route calls `:key`; empty if there is none.
  std::string_view param(std::string_view key) const noexcept {
    for (uint8_t i = 0; i < param_count_; ++i)
      if (params_flat_[i].first == key)
        return params_flat_[i].second;
    return {};
  }

  /**
   * Return the value of a URL query parameter (?key=val&...).
   *
   * Looks through the query string at each call. The last one of several wins.
   * Values are returned percent-encoded; decode if needed.
   */
  std::string_view query(std::string_view key) const {
    // The last one wins. The parser limits the length, so a scan is enough.
    std::string_view found;
    for (std::string_view rest = query_string_; !rest.empty();) {
      const size_t end = std::min(rest.find('&'), rest.size());
      const std::string_view pair = rest.substr(0, end);
      const size_t eq = pair.find('=');
      if (eq != std::string_view::npos && pair.substr(0, eq) == key) found = pair.substr(eq + 1);
      rest.remove_prefix(std::min(end + 1, rest.size()));
    }
    return found;
  }

  /**
   * Return the value of a named cookie from the Cookie request header.
   * Format: "name=val; name2=val2"
   */
  std::string_view cookie(std::string_view key) const {
    return scan_kv(header("Cookie"), ';', key);
  }

  /**
   * Return the value of a field from an application/x-www-form-urlencoded body.
   * Returns empty when Content-Type does not match or the key is absent.
   */
  std::string_view form(std::string_view key) const {
    if (header("Content-Type").find("application/x-www-form-urlencoded")
        == std::string_view::npos)
      return {};
    return scan_kv(body_, '&', key);
  }

  /**
   * @brief What a middleware has found out about the request, such as who sent it.
   *
   * Unlike a header it never comes from the client: only the server sets attributes.
   * @returns The value, valid as long as the request, or an empty string. The case of
   *          @p name does not matter.
   */
  [[nodiscard]] std::string_view attribute(std::string_view name) const noexcept {
    for (size_t i = 0; i < attribute_count_; ++i)
      if (ascii_iequals(attributes_[i].first, name)) return attributes_[i].second;
    return {};
  }

  /** @brief Set an attribute for the middlewares after this one and for the handler. */
  void set_attribute(std::string_view name, std::string_view value) const {
    for (size_t i = 0; i < attribute_count_; ++i) {
      if (ascii_iequals(attributes_[i].first, name)) {
        attributes_[i].second.assign(value);
        return;
      }
    }
    if (attribute_count_ == attributes_.size()) attributes_.emplace_back();
    auto &[n, v] = attributes_[attribute_count_++]; // with the memory of an earlier request
    n.assign(name);
    v.assign(value);
  }

  /** @brief Forget the request, for the next one to be parsed into this object. */
  void clear() noexcept {
    method_ = Method::Unknown;
    path_ = query_string_ = body_ = {};
    remote_addr_.clear();
    header_count_ = param_count_ = 0;
    header_names_ = 0;
    if (attribute_count_ > kKeptAttributes) attributes_.clear();
    for (size_t i = 0; i < std::min(attribute_count_, kKeptAttributes); ++i)
      if (attributes_[i].second.capacity() > kKeptValue) attributes_[i].second = {};
    attribute_count_ = 0;
    stream_ = nullptr;
    body_read_ = false;
  }

  // ── Setters used by the parser / router ────────────────────────────────────

  /// Set the method.
  void set_method(Method m) noexcept { method_ = m; }

  /** Split the raw request-target at '?'; routing uses only path_. */
  void set_path(std::string_view raw) noexcept {
    size_t q = raw.find('?');
    if (q == std::string_view::npos) {
      path_         = raw;
      query_string_ = {};
    } else {
      path_         = raw.substr(0, q);
      query_string_ = raw.substr(q + 1);
    }
  }

  /// Set the body. It is not copied.
  void set_body(std::string_view b) noexcept { body_ = b; }
  /// Where read() gets the body from.
  void set_stream(RequestStream *stream) noexcept { stream_ = stream; }

  /**
   * Store a header key/value pair. Both views MUST remain valid for the
   * lifetime of this Request (they reference the connection receive buffer).
   * Up to kMaxInlineHeaders entries are stored inline (zero allocation).
   *
   * @return false when the table is full and the header was NOT stored. The
   *         parser turns that into a 431 instead of silently losing a header.
   */
  bool add_header(std::string_view key, std::string_view value) noexcept {
    if (header_count_ >= kMaxInlineHeaders) [[unlikely]] return false;
    headers_flat_[header_count_++] = {key, value};
    header_names_ |= detail::name_bit(key);
    return true;
  }

  /// Set a path parameter. Neither text is copied.
  void set_param(std::string_view key, std::string_view value) noexcept {
    if (param_count_ < kMaxInlineParams) [[likely]]
      params_flat_[param_count_++] = {key, value};
  }

  /**
   * Store the remote (client) IP address as seen by the server.
   * Called by the server after accept(); NOT based on request headers.
   * Stored as an owned string because the socket address is ephemeral.
   */
  void set_remote_addr(std::string_view addr) {
    remote_addr_ = std::string(addr);
  }

private:
  /**
   * Shared key=value scanner used by query(), cookie(), and form().
   *
   * @param src   The string to scan (query string, Cookie header, or body).
   * @param sep   Pair separator ('&' for query/form, ';' for cookies).
   * @param key   The key to search for.
   */
  static std::string_view scan_kv(std::string_view src, char sep,
                                   std::string_view key) {
    while (!src.empty()) {
      // Skip leading whitespace (cookie values have "; " with a space)
      while (!src.empty() && src[0] == ' ')
        src.remove_prefix(1);

      size_t delim = src.find(sep);
      std::string_view pair = (delim == std::string_view::npos)
                                  ? src
                                  : src.substr(0, delim);

      size_t eq = pair.find('=');
      if (eq != std::string_view::npos && pair.substr(0, eq) == key)
        return pair.substr(eq + 1);

      if (delim == std::string_view::npos) break;
      src = src.substr(delim + 1);
    }
    return {};
  }

  // Maximum number of headers stored inline (zero allocation).
  // Typical HTTP requests have 5-15 headers; browsers behind a CDN / proxy chain
  // can exceed 32, so leave headroom. Beyond this the parser answers 431.
  static constexpr uint8_t kMaxInlineHeaders = 64;
  // Maximum number of URL path parameters (:name segments).
  static constexpr uint8_t kMaxInlineParams  = 16;

  Method           method_       = Method::Unknown;
  // Zero-copy string_view fields — reference the connection receive buffer.
  // The buffer MUST outlive this Request object (standard HTTP server lifecycle).
  std::string_view path_;
  std::string_view query_string_;
  std::string_view body_;
  RequestStream *stream_ = nullptr;
  mutable bool body_read_ = false;
  // Owned string — set by the server from socket data (ephemeral address struct).
  std::string      remote_addr_;

  // Inline flat-array header storage — zero heap allocation for all typical requests.
  // Key and value are string_views into the original receive buffer (zero-copy).
  // INVARIANT: the receive buffer MUST outlive this Request object.
  std::array<std::pair<std::string_view, std::string_view>, kMaxInlineHeaders>
      headers_flat_{};
  uint64_t header_names_ = 0; // name_bit() of each
  uint8_t header_count_ = 0;

  // Inline flat-array path-parameter storage.
  std::array<std::pair<std::string_view, std::string_view>, kMaxInlineParams>
      params_flat_{};
  uint8_t param_count_ = 0;

  // Middlewares get a const Request, for they must not change what the client has sent.
  static constexpr size_t kKeptAttributes = 8;
  static constexpr size_t kKeptValue = 256;
  mutable std::vector<std::pair<std::string, std::string>> attributes_;
  mutable size_t attribute_count_ = 0;
};

} // namespace qbuem

/** @} */
