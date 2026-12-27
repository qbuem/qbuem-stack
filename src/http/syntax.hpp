#pragma once
// Characters of HTTP messages, for the parsers. Not installed.

#include <array>
#include <bit>
#include <cstdint>
#include <cstring>
#include <string_view>

#if defined(__ARM_NEON)
#include <arm_neon.h>
#elif defined(__SSE2__)
#include <emmintrin.h>
#endif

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

/// The first byte from `p` on that is not of the class, or `end`.
template <uint8_t kWhat>
const char *skip(const char *p, const char *end) noexcept {
  static_assert(kWhat == kToken || kWhat == kText || kWhat == kTarget);
  if constexpr (kWhat != kToken) { // 16 at a time: not below (or equal to) a space, no DEL, but maybe a tab
#if defined(__ARM_NEON)
    for (; end - p >= 16; p += 16) {
      const uint8x16_t c = vld1q_u8(reinterpret_cast<const uint8_t *>(p));
      uint8x16_t wrong = vceqq_u8(c, vdupq_n_u8(0x7f));
      if constexpr (kWhat == kTarget) wrong = vorrq_u8(wrong, vcleq_u8(c, vdupq_n_u8(' ')));
      else wrong = vorrq_u8(wrong, vbicq_u8(vcltq_u8(c, vdupq_n_u8(' ')), vceqq_u8(c, vdupq_n_u8('\t'))));
      const uint64_t nibbles = vget_lane_u64(vreinterpret_u64_u8(vshrn_n_u16(vreinterpretq_u16_u8(wrong), 4)), 0);
      if (nibbles != 0) return p + std::countr_zero(nibbles) / 4;
    }
#elif defined(__SSE2__)
    for (; end - p >= 16; p += 16) {
      __m128i c; // NOLINT(cppcoreguidelines-pro-type-member-init)
      std::memcpy(&c, p, sizeof(c));
      // Without a sign: c <= 0x1f is min(c, 0x1f) == c.
      const __m128i last = _mm_set1_epi8(kWhat == kTarget ? 0x20 : 0x1f);
      __m128i wrong = _mm_cmpeq_epi8(_mm_min_epu8(c, last), c);
      if constexpr (kWhat == kText) wrong = _mm_andnot_si128(_mm_cmpeq_epi8(c, _mm_set1_epi8('\t')), wrong);
      wrong = _mm_or_si128(wrong, _mm_cmpeq_epi8(c, _mm_set1_epi8(0x7f)));
      if (const auto mask = static_cast<unsigned>(_mm_movemask_epi8(wrong)); mask != 0) return p + std::countr_zero(mask);
    }
#endif
  }
  while (p != end && (kClass[static_cast<uint8_t>(*p)] & kWhat) != 0) ++p;
  return p;
}

/// Whether it can be the value of a Host field: nothing that would end a host, or could be taken for a list.
inline bool may_be_host(std::string_view s) noexcept { return s.find_first_of("/?#@\\,\"<> \t") == std::string_view::npos; }

inline int hex_digit(char c) noexcept {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

inline constexpr size_t kMaxChunkLine = 1024;

} // namespace qbuem::syntax
