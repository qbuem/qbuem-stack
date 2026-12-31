#pragma once

/**
 * @file qbuem/core/bytes.hpp
 * @brief Numbers in a given order of their bytes, and hexadecimal digits. For the library itself.
 * @ingroup qbuem_core
 */

#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>

namespace qbuem::detail {

/// The number at `p`, which need not be aligned.
template <typename T, std::endian Order>
[[nodiscard]] inline T load(const void *p) noexcept {
  T v;
  std::memcpy(&v, p, sizeof(T));
  return std::endian::native == Order ? v : std::byteswap(v);
}

/// Write `v` to `p`, which need not be aligned.
template <std::endian Order, typename T>
inline void store(void *p, T v) noexcept {
  if (std::endian::native != Order) v = std::byteswap(v);
  std::memcpy(p, &v, sizeof(T));
}

/// The value of a hexadecimal digit, or -1.
[[nodiscard]] constexpr int hex_digit(char c) noexcept {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

/// Write the two digits of `b`, in lower case. Returns the place behind them.
constexpr char *put_hex(char *to, uint8_t b) noexcept {
  *to++ = "0123456789abcdef"[b >> 4U];
  *to++ = "0123456789abcdef"[b & 15U];
  return to;
}
/// The same at the end of a text.
inline void append_hex(std::string &to, uint8_t b) {
  char two[2]; // NOLINT(modernize-avoid-c-arrays,cppcoreguidelines-pro-type-member-init)
  put_hex(two, b);
  to.append(two, 2);
}

} // namespace qbuem::detail
