#pragma once

/**
 * @file qbuem/crypto/base64.hpp
 * @brief Base64 and Base64url (RFC 4648 §4 and §5).
 * @ingroup qbuem_crypto
 *
 * @code
 * std::string text = base64_encode(data);        // with '='
 * std::string id   = base64url_encode(data);     // without
 *
 * auto back = base64url_decode(id);              // std::expected
 * if (!back) return back.error();
 *
 * std::array<char, base64_encoded_size(32)> buf; // without an allocation
 * size_t n = base64_encode(digest, buf);
 * @endcode
 *
 * The decoders take text with or without '=', and nothing else: no line breaks, no
 * '=' in a wrong number, and no bits after the end that an encoder would not write.
 * Two different texts therefore never decode to the same bytes, other than by '='.
 *
 * Uses NEON, or AVX2 or SSSE3 if the processor has it. Not in constant time.
 */

#include <array>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <string_view>

#include <qbuem/crypto/detail.hpp>

namespace qbuem::crypto {

/** @brief The length of @p n bytes in Base64 without '='. */
[[nodiscard]] constexpr size_t base64_encoded_size_nopad(size_t n) noexcept {
  return n / 3 * 4 + (n % 3 == 0 ? 0 : n % 3 + 1);
}

/** @brief The length of @p n bytes in Base64 with '='. */
[[nodiscard]] constexpr size_t base64_encoded_size(size_t n) noexcept { return (n + 2) / 3 * 4; }

/** @brief The most bytes that @p n characters can stand for. */
[[nodiscard]] constexpr size_t base64_decoded_max(size_t n) noexcept {
  return n / 4 * 3 + (n % 4 == 0 ? 0 : n % 4 - 1);
}

namespace detail::b64 {

struct Alphabet {
  alignas(64) std::array<char, 64> chars{};
  alignas(64) std::array<uint8_t, 256> values{}; ///< 0xFF for what is not in it

  consteval Alphabet(char c62, char c63) noexcept {
    for (size_t i = 0; i < 26; ++i) {
      chars[i] = static_cast<char>('A' + i);
      chars[26 + i] = static_cast<char>('a' + i);
    }
    for (size_t i = 0; i < 10; ++i)
      chars[52 + i] = static_cast<char>('0' + i);
    chars[62] = c62;
    chars[63] = c63;
    values.fill(0xFF);
    for (size_t i = 0; i < 64; ++i)
      values[static_cast<uint8_t>(chars[i])] = static_cast<uint8_t>(i);
  }
};
inline constexpr Alphabet kStd{'+', '/'};
inline constexpr Alphabet kUrl{'-', '_'};

// ─── Many characters at once ─────────────────────────────────────────────────
//
// `encode_*` return how many bytes they took, a multiple of 3; `decode_*` how many
// characters, a multiple of 4. They stop early at characters that are wrong, and
// leave it to the simple code after them to say so.

#if defined(QBUEM_CRYPTO_ARM)
inline size_t encode_wide(const uint8_t *src, size_t n, char *dst, const Alphabet &a) noexcept {
  const uint8x16x4_t table = vld1q_u8_x4(reinterpret_cast<const uint8_t *>(a.chars.data()));
  const uint8x16_t low6 = vdupq_n_u8(63);
  size_t i = 0;
  for (; n - i >= 48; i += 48, dst += 64) {
    const uint8x16x3_t in = vld3q_u8(src + i);
    uint8x16x4_t out;
    out.val[0] = vshrq_n_u8(in.val[0], 2);
    out.val[1] = vandq_u8(vsliq_n_u8(vshrq_n_u8(in.val[1], 4), in.val[0], 4), low6);
    out.val[2] = vandq_u8(vsliq_n_u8(vshrq_n_u8(in.val[2], 6), in.val[1], 2), low6);
    out.val[3] = vandq_u8(in.val[2], low6);
    for (uint8x16_t &v : out.val)
      v = vqtbl4q_u8(table, v);
    vst4q_u8(reinterpret_cast<uint8_t *>(dst), out);
  }
  return i;
}

inline size_t decode_wide(const char *src, size_t n, uint8_t *dst, const Alphabet &a) noexcept {
  const uint8x16x4_t t0 = vld1q_u8_x4(a.values.data());
  const uint8x16x4_t t1 = vld1q_u8_x4(a.values.data() + 64);
  const uint8x16_t b64 = vdupq_n_u8(64);
  size_t i = 0;
  for (; n - i >= 64; i += 64, dst += 48) {
    uint8x16x4_t in = vld4q_u8(reinterpret_cast<const uint8_t *>(src + i));
    uint8x16_t bad = vdupq_n_u8(0);
    for (uint8x16_t &v : in.val) {
      const uint8x16_t c = v;
      v = vqtbx4q_u8(vqtbl4q_u8(t0, c), t1, veorq_u8(c, b64));
      bad = vorrq_u8(bad, vorrq_u8(v, c)); // the top bit is set if either has it
    }
    if (vmaxvq_u8(bad) >= 128)
      break;
    uint8x16x3_t out;
    out.val[0] = vorrq_u8(vshlq_n_u8(in.val[0], 2), vshrq_n_u8(in.val[1], 4));
    out.val[1] = vorrq_u8(vshlq_n_u8(in.val[1], 4), vshrq_n_u8(in.val[2], 2));
    out.val[2] = vorrq_u8(vshlq_n_u8(in.val[2], 6), in.val[3]);
    vst3q_u8(dst, out);
  }
  return i;
}
#elif defined(QBUEM_CRYPTO_X86)
// After Wojciech Muła and Daniel Lemire, "Faster Base64 Encoding and Decoding using
// AVX2 Instructions", 2018.
QBUEM_TARGET_SSSE3 inline size_t encode_ssse3(const uint8_t *src, size_t n, char *dst,
                                              const Alphabet &a) noexcept {
  const __m128i order = _mm_setr_epi8(1, 0, 2, 1, 4, 3, 5, 4, 7, 6, 8, 7, 10, 9, 11, 10);
  const char d = '0' - 52;
  const __m128i shift =
      _mm_setr_epi8('a' - 26, d, d, d, d, d, d, d, d, d, d, static_cast<char>(a.chars[62] - 62),
                    static_cast<char>(a.chars[63] - 63), 'A', 0, 0);
  size_t i = 0;
  for (; n - i >= 16; i += 12, dst += 16) {
    const __m128i in =
        _mm_shuffle_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i *>(src + i)), order);
    const __m128i idx = _mm_or_si128(
        _mm_mulhi_epu16(_mm_and_si128(in, _mm_set1_epi32(0x0fc0fc00)), _mm_set1_epi32(0x04000040)),
        _mm_mullo_epi16(_mm_and_si128(in, _mm_set1_epi32(0x003f03f0)), _mm_set1_epi32(0x01000010)));
    const __m128i upper = _mm_and_si128(_mm_cmpgt_epi8(_mm_set1_epi8(26), idx), _mm_set1_epi8(13));
    const __m128i range = _mm_or_si128(_mm_subs_epu8(idx, _mm_set1_epi8(51)), upper);
    _mm_storeu_si128(reinterpret_cast<__m128i *>(dst),
                     _mm_add_epi8(idx, _mm_shuffle_epi8(shift, range)));
  }
  return i;
}

QBUEM_TARGET_AVX2 inline size_t encode_avx2(const uint8_t *src, size_t n, char *dst,
                                            const Alphabet &a) noexcept {
  const __m256i order = _mm256_setr_epi8(1, 0, 2, 1, 4, 3, 5, 4, 7, 6, 8, 7, 10, 9, 11, 10, 1, 0, 2,
                                         1, 4, 3, 5, 4, 7, 6, 8, 7, 10, 9, 11, 10);
  const char d = '0' - 52;
  const __m256i shift = _mm256_broadcastsi128_si256(
      _mm_setr_epi8('a' - 26, d, d, d, d, d, d, d, d, d, d, static_cast<char>(a.chars[62] - 62),
                    static_cast<char>(a.chars[63] - 63), 'A', 0, 0));
  size_t i = 0;
  for (; n - i >= 28; i += 24, dst += 32) {
    const __m256i both = _mm256_inserti128_si256(
        _mm256_castsi128_si256(_mm_loadu_si128(reinterpret_cast<const __m128i *>(src + i))),
        _mm_loadu_si128(reinterpret_cast<const __m128i *>(src + i + 12)), 1);
    const __m256i in = _mm256_shuffle_epi8(both, order);
    const __m256i idx = _mm256_or_si256(
        _mm256_mulhi_epu16(_mm256_and_si256(in, _mm256_set1_epi32(0x0fc0fc00)),
                           _mm256_set1_epi32(0x04000040)),
        _mm256_mullo_epi16(_mm256_and_si256(in, _mm256_set1_epi32(0x003f03f0)),
                           _mm256_set1_epi32(0x01000010)));
    const __m256i upper =
        _mm256_and_si256(_mm256_cmpgt_epi8(_mm256_set1_epi8(26), idx), _mm256_set1_epi8(13));
    const __m256i range = _mm256_or_si256(_mm256_subs_epu8(idx, _mm256_set1_epi8(51)), upper);
    _mm256_storeu_si256(reinterpret_cast<__m256i *>(dst),
                        _mm256_add_epi8(idx, _mm256_shuffle_epi8(shift, range)));
  }
  return i;
}

__attribute__((always_inline)) QBUEM_TARGET_AVX2 inline __m256i between(__m256i c, char low,
                                                                       char high) noexcept {
  return _mm256_and_si256(_mm256_cmpgt_epi8(c, _mm256_set1_epi8(static_cast<char>(low - 1))),
                          _mm256_cmpgt_epi8(_mm256_set1_epi8(static_cast<char>(high + 1)), c));
}
__attribute__((always_inline)) QBUEM_TARGET_AVX2 inline __m256i pick(__m256i mask, int v) noexcept {
  return _mm256_and_si256(mask, _mm256_set1_epi8(static_cast<char>(v)));
}

QBUEM_TARGET_AVX2 inline size_t decode_avx2(const char *src, size_t n, uint8_t *dst,
                                            const Alphabet &a) noexcept {
  const __m256i pack = _mm256_setr_epi8(2, 1, 0, 6, 5, 4, 10, 9, 8, 14, 13, 12, -1, -1, -1, -1, 2, 1,
                                        0, 6, 5, 4, 10, 9, 8, 14, 13, 12, -1, -1, -1, -1);
  const __m256i join = _mm256_setr_epi32(0, 1, 2, 4, 5, 6, 7, 7);
  const __m256i c62 = _mm256_set1_epi8(a.chars[62]);
  const __m256i c63 = _mm256_set1_epi8(a.chars[63]);
  size_t i = 0;
  // 24 bytes are made and 32 written: eight more have to follow, so 12 characters.
  for (; n - i >= 44; i += 32, dst += 24) {
    const __m256i c = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(src + i));
    const __m256i upper = between(c, 'A', 'Z');
    const __m256i lower = between(c, 'a', 'z');
    const __m256i digit = between(c, '0', '9');
    const __m256i is62 = _mm256_cmpeq_epi8(c, c62);
    const __m256i is63 = _mm256_cmpeq_epi8(c, c63);
    const __m256i good = _mm256_or_si256(_mm256_or_si256(_mm256_or_si256(upper, lower), digit),
                                         _mm256_or_si256(is62, is63));
    if (_mm256_movemask_epi8(good) != -1)
      break;
    const __m256i shift = _mm256_or_si256(
        _mm256_or_si256(_mm256_or_si256(pick(upper, -65), pick(lower, -71)), pick(digit, 4)),
        _mm256_or_si256(pick(is62, 62 - a.chars[62]), pick(is63, 63 - a.chars[63])));
    const __m256i v = _mm256_add_epi8(c, shift);
    const __m256i pairs = _mm256_maddubs_epi16(v, _mm256_set1_epi32(0x01400140));
    const __m256i quads = _mm256_madd_epi16(pairs, _mm256_set1_epi32(0x00011000));
    _mm256_storeu_si256(reinterpret_cast<__m256i *>(dst),
                        _mm256_permutevar8x32_epi32(_mm256_shuffle_epi8(quads, pack), join));
  }
  return i;
}

inline size_t encode_wide(const uint8_t *src, size_t n, char *dst, const Alphabet &a) noexcept {
  if (n >= 28 && cpu().avx2)
    return encode_avx2(src, n, dst, a);
  return n >= 16 && cpu().ssse3 ? encode_ssse3(src, n, dst, a) : 0;
}
inline size_t decode_wide(const char *src, size_t n, uint8_t *dst, const Alphabet &a) noexcept {
  return n >= 44 && cpu().avx2 ? decode_avx2(src, n, dst, a) : 0;
}
#else
inline size_t encode_wide(const uint8_t *, size_t, char *, const Alphabet &) noexcept { return 0; }
inline size_t decode_wide(const char *, size_t, uint8_t *, const Alphabet &) noexcept { return 0; }
#endif

// ─── All of it ───────────────────────────────────────────────────────────────

/** Writes `base64_encoded_size(n)` characters, or without '=' `..._nopad(n)`. */
inline size_t encode(std::span<const uint8_t> data, char *dst, const Alphabet &a,
                     bool pad) noexcept {
  const uint8_t *p = data.data();
  size_t n = data.size();
  char *out = dst;
  if (n >= 16) {
    const size_t k = encode_wide(p, n, out, a);
    p += k;
    n -= k;
    out += k / 3 * 4;
  }
  for (; n >= 3; n -= 3, p += 3, out += 4) {
    const uint32_t v = static_cast<uint32_t>(p[0]) << 16 | static_cast<uint32_t>(p[1]) << 8 | p[2];
    out[0] = a.chars[v >> 18];
    out[1] = a.chars[(v >> 12) & 63];
    out[2] = a.chars[(v >> 6) & 63];
    out[3] = a.chars[v & 63];
  }
  if (n != 0) {
    const uint32_t v = static_cast<uint32_t>(p[0]) << 16 |
                       (n == 2 ? static_cast<uint32_t>(p[1]) << 8 : 0U);
    *out++ = a.chars[v >> 18];
    *out++ = a.chars[(v >> 12) & 63];
    if (n == 2)
      *out++ = a.chars[(v >> 6) & 63];
    if (pad)
      for (size_t i = n; i < 3; ++i)
        *out++ = '=';
  }
  return static_cast<size_t>(out - dst);
}

/** The characters before the '=', or an error if there is a wrong number of those. */
[[nodiscard]] inline Result<std::string_view> without_padding(std::string_view s) noexcept {
  if (s.ends_with('=')) {
    if (s.size() % 4 != 0)
      return fail(std::errc::illegal_byte_sequence);
    s.remove_suffix(1);
    if (s.ends_with('='))
      s.remove_suffix(1);
  }
  if (s.size() % 4 == 1)
    return fail(std::errc::illegal_byte_sequence);
  return s;
}

/** Decodes characters from `without_padding`; there is room for all that they mean. */
[[nodiscard]] inline bool decode(std::string_view s, uint8_t *dst, const Alphabet &a) noexcept {
  const char *p = s.data();
  size_t n = s.size();
  if (n >= 44) {
    const size_t k = decode_wide(p, n, dst, a);
    p += k;
    n -= k;
    dst += k / 4 * 3;
  }
  const auto value = [&a](char c) { return uint32_t{a.values[static_cast<uint8_t>(c)]}; };
  uint32_t bad = 0;
  for (; n >= 4; n -= 4, p += 4, dst += 3) {
    const uint32_t v0 = value(p[0]);
    const uint32_t v1 = value(p[1]);
    const uint32_t v2 = value(p[2]);
    const uint32_t v3 = value(p[3]);
    bad |= v0 | v1 | v2 | v3;
    dst[0] = static_cast<uint8_t>(v0 << 2 | v1 >> 4);
    dst[1] = static_cast<uint8_t>(v1 << 4 | v2 >> 2);
    dst[2] = static_cast<uint8_t>(v2 << 6 | v3);
  }
  if (n != 0) {
    const uint32_t v0 = value(p[0]);
    const uint32_t v1 = value(p[1]);
    bad |= v0 | v1;
    dst[0] = static_cast<uint8_t>(v0 << 2 | v1 >> 4);
    if (n == 3) {
      const uint32_t v2 = value(p[2]);
      bad |= v2 | (v2 & 3) << 7; // the last two bits belong to nothing
      dst[1] = static_cast<uint8_t>(v1 << 4 | v2 >> 2);
    } else {
      bad |= (v1 & 15) << 7;
    }
  }
  return bad < 64;
}

[[nodiscard]] inline Result<std::string> decode_string(std::string_view text, const Alphabet &a) {
  auto s = without_padding(text);
  if (!s)
    return std::unexpected(s.error());
  std::string out;
  bool ok = false;
  out.resize_and_overwrite(base64_decoded_max(s->size()), [&](char *p, size_t n) noexcept {
    ok = decode(*s, reinterpret_cast<uint8_t *>(p), a);
    return ok ? n : 0;
  });
  if (!ok)
    return fail(std::errc::illegal_byte_sequence);
  return out;
}

[[nodiscard]] inline Result<size_t> decode_into(std::string_view text, std::span<uint8_t> out,
                                                const Alphabet &a) noexcept {
  auto s = without_padding(text);
  if (!s)
    return std::unexpected(s.error());
  const size_t n = base64_decoded_max(s->size());
  if (n > out.size())
    return fail(std::errc::value_too_large);
  if (!decode(*s, out.data(), a))
    return fail(std::errc::illegal_byte_sequence);
  return n;
}

/// `data` must not be a part of `out`.
inline void append(std::string &out, std::span<const uint8_t> data, const Alphabet &a, bool pad) {
  const size_t before = out.size();
  out.resize_and_overwrite(before + (pad ? base64_encoded_size(data.size()) : base64_encoded_size_nopad(data.size())),
                           [&](char *p, size_t) noexcept { return before + encode(data, p + before, a, pad); });
}

[[nodiscard]] inline std::string encode_string(std::span<const uint8_t> data, const Alphabet &a,
                                               bool pad) {
  std::string out;
  append(out, data, a, pad);
  return out;
}

} // namespace detail::b64

/** @brief Base64 with '='. */
[[nodiscard]] inline std::string base64_encode(std::span<const uint8_t> data) {
  return detail::b64::encode_string(data, detail::b64::kStd, true);
}
/// The same for the characters of a text.
[[nodiscard]] inline std::string base64_encode(std::string_view s) {
  return base64_encode(detail::bytes(s));
}

/**
 * @brief Base64 with '=' into @p out.
 * @returns The number of characters, `base64_encoded_size(data.size())`, or 0 if
 *          @p out is shorter than that.
 */
[[nodiscard]] inline size_t base64_encode(std::span<const uint8_t> data,
                                          std::span<char> out) noexcept {
  if (out.size() < base64_encoded_size(data.size()))
    return 0;
  return detail::b64::encode(data, out.data(), detail::b64::kStd, true);
}

/** @brief Base64url, without '=' unless @p padding. */
[[nodiscard]] inline std::string base64url_encode(std::span<const uint8_t> data,
                                                  bool padding = false) {
  return detail::b64::encode_string(data, detail::b64::kUrl, padding);
}
/// The same for the characters of a text.
[[nodiscard]] inline std::string base64url_encode(std::string_view s, bool padding = false) {
  return base64url_encode(detail::bytes(s), padding);
}

/** @brief The bytes of a Base64 text, or `errc::illegal_byte_sequence`. */
[[nodiscard]] inline Result<std::string> base64_decode(std::string_view text) {
  return detail::b64::decode_string(text, detail::b64::kStd);
}
/** @brief The bytes of a Base64url text, or `errc::illegal_byte_sequence`. */
[[nodiscard]] inline Result<std::string> base64url_decode(std::string_view text) {
  return detail::b64::decode_string(text, detail::b64::kUrl);
}

/**
 * @brief Decodes into @p out and returns the number of bytes.
 * @returns Also `errc::value_too_large` if @p out is too short. After an error the
 *          contents of @p out are not defined.
 */
[[nodiscard]] inline Result<size_t> base64_decode(std::string_view text,
                                                  std::span<uint8_t> out) noexcept {
  return detail::b64::decode_into(text, out, detail::b64::kStd);
}
/// The same for Base64url.
[[nodiscard]] inline Result<size_t> base64url_decode(std::string_view text,
                                                     std::span<uint8_t> out) noexcept {
  return detail::b64::decode_into(text, out, detail::b64::kUrl);
}

} // namespace qbuem::crypto
