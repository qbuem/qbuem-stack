#pragma once

/**
 * @file qbuem/middleware/header_list.hpp
 * @brief Header fields with several values, for the middlewares.
 * @ingroup qbuem_middleware
 */

#include <algorithm>
#include <string>
#include <string_view>

#include <qbuem/http/request.hpp>
#include <qbuem/http/response.hpp>

namespace qbuem::middleware {

/** @brief Adds @p field to the `Vary` header of a response, unless it is there already. */
inline void add_vary(Response &res, std::string_view field) {
  const std::string_view old = res.get_header("Vary");
  if (old.empty())
    res.header("Vary", field);
  else if (!header_has_token(old, "*") && !header_has_token(old, field))
    res.header("Vary", std::string(old).append(", ").append(field));
}

/**
 * @brief Does an `Accept-Encoding` header allow the coding @p token (RFC 9110 §12.5.3)?
 *
 * By name, or by `*` if it is not named. `q=0` means no.
 */
[[nodiscard]] inline bool accepts_encoding(std::string_view header, std::string_view token) noexcept {
  bool any = false;
  while (!header.empty()) {
    const size_t comma = std::min(header.find(','), header.size());
    const std::string_view item = header.substr(0, comma);
    header.remove_prefix(std::min(comma + 1, header.size()));

    const size_t semicolon = std::min(item.find(';'), item.size());
    const std::string_view name = trim_ows(item.substr(0, semicolon));
    std::string_view q = trim_ows(item.substr(std::min(semicolon + 1, item.size())));
    bool zero = false;
    if (q.size() >= 3 && (q[0] == 'q' || q[0] == 'Q') && q[1] == '=') {
      q.remove_prefix(2);
      zero = q[0] == '0' && q.find_first_of("123456789") == std::string_view::npos;
    }
    if (ascii_iequals(name, token))
      return !zero;
    if (name == "*")
      any = !zero;
  }
  return any;
}

/** @brief The media type of a `Content-Type` header, without its parameters. */
[[nodiscard]] inline std::string_view media_type(std::string_view header) noexcept {
  return trim_ows(header.substr(0, std::min(header.find(';'), header.size())));
}

} // namespace qbuem::middleware
