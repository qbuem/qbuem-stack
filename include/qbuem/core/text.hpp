#pragma once

/**
 * @file qbuem/core/text.hpp
 * @brief Writing foreign text into logs without it being able to look like something else.
 * @ingroup qbuem_core
 */

#include <qbuem/core/bytes.hpp>

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <string>
#include <string_view>

namespace qbuem::detail {

/// Of ASCII letters only, whatever the locale is.
[[nodiscard]] constexpr char ascii_lower(char c) noexcept { return c >= 'A' && c <= 'Z' ? static_cast<char>(c | 0x20) : c; }

/// Without any of `unwanted` at both ends.
[[nodiscard]] constexpr std::string_view trim(std::string_view s, std::string_view unwanted = " \t") noexcept {
  const size_t from = s.find_first_not_of(unwanted);
  return from == std::string_view::npos ? std::string_view{} : s.substr(from, s.find_last_not_of(unwanted) - from + 1);
}

/// "Sun, 06 Nov 1994 08:49:37 GMT" (RFC 9110, section 5.6.7).
inline constexpr size_t kHttpDateSize = 29;
/// Write it, and one zero byte more. False if the year has not four digits.
inline bool put_http_date(char *to, std::time_t t) noexcept {
  std::tm tm{};
  return ::gmtime_r(&t, &tm) != nullptr && std::strftime(to, kHttpDateSize + 1, "%a, %d %b %Y %H:%M:%S GMT", &tm) == kHttpDateSize;
}

/** @brief Is this well-formed UTF-8 (no overlong forms, no surrogates)? */
[[nodiscard]] inline bool valid_utf8(const uint8_t* s, size_t len) noexcept {
  size_t i = 0;
  while (i < len) {
    if (len - i >= 8) {
      uint64_t w = 0;
      std::memcpy(&w, s + i, 8);
      if ((w & 0x8080808080808080ULL) == 0) {
        i += 8;
        continue;
      }
    }
    const uint8_t c = s[i];
    if (c < 0x80) {
      ++i;
      continue;
    }
    size_t extra = 0;
    uint8_t low = 0x80; // range of the second byte
    uint8_t high = 0xBF;
    if (c >= 0xC2 && c <= 0xDF) {
      extra = 1;
    } else if (c >= 0xE0 && c <= 0xEF) {
      extra = 2;
      if (c == 0xE0) low = 0xA0;
      if (c == 0xED) high = 0x9F;
    } else if (c >= 0xF0 && c <= 0xF4) {
      extra = 3;
      if (c == 0xF0) low = 0x90;
      if (c == 0xF4) high = 0x8F;
    } else {
      return false;
    }
    if (len - i <= extra || s[i + 1] < low || s[i + 1] > high) return false;
    for (size_t k = 2; k <= extra; ++k)
      if ((s[i + k] & 0xC0U) != 0x80U) return false;
    i += extra + 1;
  }
  return true;
}
[[nodiscard]] inline bool valid_utf8(std::string_view s) noexcept {
  return valid_utf8(reinterpret_cast<const uint8_t *>(s.data()), s.size());
}

/// Is all of `s` printable ASCII, and without quotes and backslashes if `Quotes`? May say no if it is, never the other way.
template <bool Quotes>
[[nodiscard]] inline bool all_plain(std::string_view s) noexcept {
  constexpr uint64_t kOnes = 0x0101010101010101ULL;
  constexpr uint64_t kHigh = 0x80 * kOnes;
  const auto special = [](uint64_t w) {
    const auto zero = [](uint64_t x) { return (x - kOnes) & ~x; };
    uint64_t found = w | (w - 0x20 * kOnes) | zero(w ^ (0x7F * kOnes));
    if constexpr (Quotes) found |= zero(w ^ ('"' * kOnes)) | zero(w ^ ('\\' * kOnes));
    return found & kHigh;
  };
  const auto word = [&](size_t at) {
    uint64_t w = 0;
    std::memcpy(&w, s.data() + at, 8);
    return w;
  };
  if (s.size() < 8) {
    uint64_t w = 0x20 * kOnes;
    if (!s.empty()) std::memcpy(&w, s.data(), s.size());
    return special(w) == 0;
  }
  uint64_t found = special(word(s.size() - 8));
  for (size_t i = 0; i + 8 < s.size(); i += 8) found |= special(word(i));
  return found == 0;
}

/// Append `s`, but `write(c)` for control characters, quotes if `quotes`, and what is not UTF-8.
template <bool Quotes, typename Write>
void append_but(std::string &out, std::string_view s, Write write) {
  if (all_plain<Quotes>(s)) [[likely]] {
    out += s;
    return;
  }
  static constexpr auto kKind = [] { // 1: always, 2: if `s` is not UTF-8
    std::array<uint8_t, 256> kind{};
    for (size_t c = 0; c < kind.size(); ++c)
      kind[c] = c < 0x20 || c == 0x7F || (Quotes && (c == '"' || c == '\\')) ? 1 : c >= 0x80 ? 2 : 0;
    return kind;
  }();
  const uint8_t special = valid_utf8(s) ? 1 : 3;
  size_t from = 0; // nothing of this is written yet
  for (size_t i = 0; i < s.size(); ++i) {
    const auto c = static_cast<unsigned char>(s[i]);
    if ((kKind[c] & special) == 0) [[likely]] continue;
    out.append(s, from, i - from);
    write(c);
    from = i + 1;
  }
  out.append(s, from);
}

/** @brief Append `s` as the inside of a JSON string. Bytes that are not UTF-8 become U+FFFD. */
inline void append_json(std::string &out, std::string_view s) {
  append_but<true>(out, s, [&out](unsigned char c) {
    if (c == '"' || c == '\\') {
      out += '\\';
      out += static_cast<char>(c);
    } else if (c < 0x80) {
      out += "\\u00";
      append_hex(out, c);
    } else {
      out += "\xEF\xBF\xBD";
    }
  });
}

/** @brief Append `s` with control characters and bytes that are not UTF-8 as `\xNN`, so that it stays one line. */
inline void append_line(std::string &out, std::string_view s) {
  append_but<false>(out, s, [&out](unsigned char c) {
    out += "\\x";
    append_hex(out, c);
  });
}

/** @brief Times as "2026-01-31T23:59:59.123456Z". Converts the part up to the second only when it changes. */
class Timestamps {
public:
  void append(std::string &out, std::chrono::system_clock::time_point t, int digits) {
    const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(t.time_since_epoch()).count();
    const auto second = static_cast<std::time_t>(ns / 1'000'000'000);
    if (second != second_ || text_.empty()) {
      second_ = second;
      std::tm tm{};
      ::gmtime_r(&second, &tm);
      text_.resize(32);
      text_.resize(std::strftime(text_.data(), text_.size(), "%Y-%m-%dT%H:%M:%S.", &tm));
    }
    out += text_;
    auto rest = static_cast<uint32_t>(ns % 1'000'000'000);
    for (uint32_t unit = 100'000'000; digits-- > 0 && unit > 0; unit /= 10) {
      out += static_cast<char>('0' + rest / unit);
      rest %= unit;
    }
    out += 'Z';
  }

private:
  std::time_t second_ = 0;
  std::string text_;
};

} // namespace qbuem::detail
