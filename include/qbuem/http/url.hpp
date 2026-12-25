#pragma once

/**
 * @file qbuem/http/url.hpp
 * @brief The parts of an http or https URL.
 * @ingroup qbuem_http
 */

#include <qbuem/common.hpp>

#include <cstdint>
#include <string>
#include <string_view>

namespace qbuem {

/// The parts of an `http` or `https` URL.
struct ParsedUrl {
  std::string scheme;  ///< "http" or "https"
  std::string host;    ///< Name or address, lower case. An IPv6 address has no brackets here.
  uint16_t port = 0;   ///< 80 or 443 if the URL does not say.
  std::string path;    ///< With the query: "/path?query". At least "/".

  /**
   * @brief Take a URL apart.
   *
   * `http://host`, `http://host:8080/path?query`, `http://[::1]/`. The fragment (`#...`) is
   * dropped, "/a/../b" becomes "/b", and what is not ASCII in the path gets percent-encoded.
   *
   * @returns `errc::invalid_argument` for anything else: other schemes, spaces and control
   *          characters, a user name (`user@host`), port 0.
   */
  [[nodiscard]] static Result<ParsedUrl> parse(std::string_view url);

  /** @brief What `reference` means on this page: a complete URL, "//host/x", "/x", "x", "../x" or "?q". */
  [[nodiscard]] Result<ParsedUrl> resolve(std::string_view reference) const;

  /** @brief For the Host field: brackets around an IPv6 address, and the port unless it is the usual one. */
  [[nodiscard]] std::string authority() const;
  /** @brief The same at the end of `out`. */
  void append_authority(std::string &out) const;

  /// Are scheme, host and port the same?
  [[nodiscard]] bool same_origin(const ParsedUrl &other) const noexcept {
    return scheme == other.scheme && host == other.host && port == other.port;
  }
};

} // namespace qbuem
