#pragma once
// Characters of HTTP messages, for the parsers. Not installed.

#include <array>
#include <cstdint>
#include <string_view>

namespace qbuem::syntax {

enum : uint8_t {
  kToken = 1, // tchar, RFC 9110 §5.6.2
  kText = 2,  // allowed in a field value: HTAB, SP, visible, obs-text
  kTarget = 4 // allowed in a request target: visible or obs-text
};

inline constexpr std::array<uint8_t, 256> kClass = [] {
  std::array<uint8_t, 256> t{};
  for (unsigned c = 0; c < 256; ++c) {
    const bool visible = c > 0x20 && c != 0x7f;
    if (visible) t[c] = kText | kTarget;
    if (c == ' ' || c == '\t') t[c] = kText;
    if ((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
        (c < 0x80 && std::string_view("!#$%&'*+-.^_`|~").find(static_cast<char>(c)) != std::string_view::npos))
      t[c] |= kToken;
  }
  return t;
}();

inline bool all(std::string_view s, uint8_t what) noexcept {
  uint8_t common = what;
  for (const char c : s) common &= kClass[static_cast<uint8_t>(c)];
  return common != 0;
}

inline int hex_digit(char c) noexcept {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

inline constexpr size_t kMaxChunkLine = 1024;

} // namespace qbuem::syntax
