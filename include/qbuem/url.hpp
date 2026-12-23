#pragma once

/**
 * @file qbuem/url.hpp
 * @brief URL utility functions: percent-encoding / decoding.
 *
 * Header-only, zero external dependencies.
 */

#include <algorithm>
#include <array>
#include <cstddef>
#include <string>
#include <string_view>

namespace qbuem {

namespace detail {

inline int hex_digit(char c) noexcept {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  return -1;
}

inline constexpr auto kUnreserved = [] {
  std::array<bool, 256> is{};
  for (const char c : std::string_view("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_.~"))
    is[static_cast<unsigned char>(c)] = true;
  return is;
}();

} // namespace detail

/**
 * Decode a percent-encoded URL component.
 *
 * Converts `%XX` sequences to the corresponding bytes and `+` to space
 * (application/x-www-form-urlencoded convention).
 *
 * Invalid `%XX` sequences (non-hex digits) are left unchanged.
 *
 * Example:
 *   url_decode("hello%20world%21") → "hello world!"
 *   url_decode("q=foo+bar")         → "q=foo bar"
 *
 * @param encoded  Percent-encoded string_view.
 * @returns        Decoded std::string.
 */
[[nodiscard]] inline std::string url_decode(std::string_view encoded) {
  std::string out;
  out.resize_and_overwrite(encoded.size(), [encoded](char *const begin, size_t) noexcept { // it does not get longer
    char *to = begin;
    for (size_t i = 0; i < encoded.size(); ++i) {
      const char c = encoded[i];
      if (c == '%' && i + 2 < encoded.size()) {
        const int hi = detail::hex_digit(encoded[i + 1]);
        const int lo = detail::hex_digit(encoded[i + 2]);
        if (hi >= 0 && lo >= 0) {
          *to++ = static_cast<char>((hi << 4) | lo);
          i += 2;
          continue;
        }
      }
      *to++ = c == '+' ? ' ' : c;
    }
    return static_cast<size_t>(to - begin);
  });
  return out;
}

/**
 * Percent-encode a string for use in a URL query component.
 *
 * Encodes all characters except unreserved characters
 * (A-Z a-z 0-9 - _ . ~) as per RFC 3986 §2.3.
 *
 * Example:
 *   url_encode("hello world!") → "hello%20world%21"
 *
 * @param raw  Raw string to encode.
 * @returns    Percent-encoded std::string.
 */
[[nodiscard]] inline std::string url_encode(std::string_view raw) {
  const auto plain = [](char c) { return detail::kUnreserved[static_cast<unsigned char>(c)]; };
  const auto others = static_cast<size_t>(std::ranges::count_if(raw, [&](char c) { return !plain(c); }));
  std::string out;
  out.resize_and_overwrite(raw.size() + 2 * others, [&](char *to, size_t n) noexcept {
    for (const char c : raw) {
      if (plain(c)) {
        *to++ = c;
      } else {
        *to++ = '%';
        *to++ = "0123456789ABCDEF"[static_cast<unsigned char>(c) >> 4];
        *to++ = "0123456789ABCDEF"[static_cast<unsigned char>(c) & 15];
      }
    }
    return n;
  });
  return out;
}

} // namespace qbuem
