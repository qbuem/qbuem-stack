#pragma once

/**
 * @file qbuem/crypto/aes_gcm.hpp
 * @brief Authenticated encryption with AES-128-GCM and AES-256-GCM (NIST SP 800-38D).
 * @ingroup qbuem_crypto
 *
 * Needs the AES and carry-less multiplication instructions of the processor, which
 * x86-64 has had since about 2010 and nearly every 64-bit ARM server and phone has.
 * AES in plain C++ would either be very slow or tell the key by its timing, so there
 * is none: `create()` returns an error, and ChaCha20-Poly1305 does the job.
 *
 * @code
 * auto aes = AesGcm256::create(key);
 * if (!aes) ... // use chacha20_poly1305_seal()
 * if (auto r = aes->seal(nonce, aad, plaintext, ciphertext, tag); !r) ...
 * @endcode
 *
 * @warning Never use a nonce twice with the same key: others could then forge tags.
 */

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <span>

#include <qbuem/crypto/detail.hpp>

namespace qbuem::crypto {

/// Never use one twice with the same key.
using AesGcmNonce = std::array<uint8_t, 12>;
/// Proves that nobody has changed the message.
using AesGcmTag = std::array<uint8_t, 16>;

/** @brief Whether this processor has the instructions that AesGcm needs. */
[[nodiscard]] inline bool has_aes_ni() noexcept { return detail::has_aes(); }

namespace detail::aes {

#if defined(QBUEM_CRYPTO_ARM) || defined(QBUEM_CRYPTO_X86)
#  define QBUEM_AES_GCM 1

/** Blocks that are encrypted, and multiplied, at once. */
inline constexpr size_t kWide = 8;

/** What a key is turned into. Bytes, so that it may be kept and passed anywhere. */
struct alignas(16) Schedule {
  std::array<uint8_t, 15 * 16> round{};
  std::array<uint8_t, kWide * 16> h{}; // the powers 1 to 8 of the hash key
  unsigned rounds = 0;
};

// ─── What differs between the processors ─────────────────────────────────────

#  if defined(QBUEM_CRYPTO_ARM)
using V = uint8x16_t;
#    define QBUEM_AES_FN QBUEM_TARGET_AES __attribute__((always_inline)) inline

QBUEM_AES_FN V vload(const uint8_t *p) noexcept { return vld1q_u8(p); }
QBUEM_AES_FN void vstore(uint8_t *p, V v) noexcept { vst1q_u8(p, v); }
QBUEM_AES_FN V vxor(V a, V b) noexcept { return veorq_u8(a, b); }
QBUEM_AES_FN V vreverse(V a) noexcept {
  const V r = vrev64q_u8(a);
  return vextq_u8(r, r, 8);
}
QBUEM_AES_FN V vswap(V a) noexcept { return vextq_u8(a, a, 8); }
QBUEM_AES_FN V mul_low(V a, V b) noexcept {
  return vreinterpretq_u8_p128(vmull_p64(vgetq_lane_p64(vreinterpretq_p64_u8(a), 0),
                                         vgetq_lane_p64(vreinterpretq_p64_u8(b), 0)));
}
QBUEM_AES_FN V mul_high(V a, V b) noexcept {
  return vreinterpretq_u8_p128(vmull_high_p64(vreinterpretq_p64_u8(a), vreinterpretq_p64_u8(b)));
}
/** The low half of @p a in the high half, zeros below; and the other way round. */
QBUEM_AES_FN V vup(V a) noexcept { return vextq_u8(vdupq_n_u8(0), a, 8); }
QBUEM_AES_FN V vdown(V a) noexcept { return vextq_u8(a, vdupq_n_u8(0), 8); }
QBUEM_AES_FN V vwords(uint64_t low, uint64_t high) noexcept {
  return vreinterpretq_u8_u64(vcombine_u64(vcreate_u64(low), vcreate_u64(high)));
}

/** Encrypts @p N blocks. */
template <size_t N>
QBUEM_AES_FN void encrypt(const Schedule &ks, V *b) noexcept {
  const uint8_t *k = ks.round.data();
  for (unsigned r = 0; r + 1 < ks.rounds; ++r, k += 16) {
    const V key = vld1q_u8(k);
#    pragma GCC unroll 8
    for (size_t i = 0; i < N; ++i)
      b[i] = vaesmcq_u8(vaeseq_u8(b[i], key));
  }
  const V key = vld1q_u8(k);
  const V last = vld1q_u8(k + 16);
#    pragma GCC unroll 8
  for (size_t i = 0; i < N; ++i)
    b[i] = veorq_u8(vaeseq_u8(b[i], key), last);
}

/** The S-box of AES on the four bytes of a word. */
QBUEM_AES_FN uint32_t sub_word(uint32_t w) noexcept {
  // With the same word in every column, shifting the rows changes nothing.
  const V v = vaeseq_u8(vreinterpretq_u8_u32(vdupq_n_u32(w)), vdupq_n_u8(0));
  return vgetq_lane_u32(vreinterpretq_u32_u8(v), 0);
}
#  else
using V = __m128i;
#    define QBUEM_AES_FN QBUEM_TARGET_AES __attribute__((always_inline)) inline

QBUEM_AES_FN V vload(const uint8_t *p) noexcept {
  return _mm_loadu_si128(reinterpret_cast<const __m128i *>(p));
}
QBUEM_AES_FN void vstore(uint8_t *p, V v) noexcept {
  _mm_storeu_si128(reinterpret_cast<__m128i *>(p), v);
}
QBUEM_AES_FN V vxor(V a, V b) noexcept { return _mm_xor_si128(a, b); }
QBUEM_AES_FN V vreverse(V a) noexcept {
  return _mm_shuffle_epi8(a, _mm_set_epi8(0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15));
}
QBUEM_AES_FN V vswap(V a) noexcept { return _mm_shuffle_epi32(a, 0x4E); }
QBUEM_AES_FN V mul_low(V a, V b) noexcept { return _mm_clmulepi64_si128(a, b, 0x00); }
QBUEM_AES_FN V mul_high(V a, V b) noexcept { return _mm_clmulepi64_si128(a, b, 0x11); }
QBUEM_AES_FN V vup(V a) noexcept { return _mm_slli_si128(a, 8); }
QBUEM_AES_FN V vdown(V a) noexcept { return _mm_srli_si128(a, 8); }
QBUEM_AES_FN V vwords(uint64_t low, uint64_t high) noexcept {
  return _mm_set_epi64x(static_cast<long long>(high), static_cast<long long>(low));
}

template <size_t N>
QBUEM_AES_FN void encrypt(const Schedule &ks, V *b) noexcept {
  const uint8_t *k = ks.round.data();
  V key = vload(k);
#    pragma GCC unroll 8
  for (size_t i = 0; i < N; ++i)
    b[i] = _mm_xor_si128(b[i], key);
  for (unsigned r = 1; r < ks.rounds; ++r) {
    key = vload(k += 16);
#    pragma GCC unroll 8
    for (size_t i = 0; i < N; ++i)
      b[i] = _mm_aesenc_si128(b[i], key);
  }
  key = vload(k + 16);
#    pragma GCC unroll 8
  for (size_t i = 0; i < N; ++i)
    b[i] = _mm_aesenclast_si128(b[i], key);
}

QBUEM_AES_FN uint32_t sub_word(uint32_t w) noexcept {
  const V v = _mm_aesenclast_si128(_mm_set1_epi32(static_cast<int>(w)), _mm_setzero_si128());
  return static_cast<uint32_t>(_mm_cvtsi128_si32(v));
}
#  endif

// ─── The hash of GCM ─────────────────────────────────────────────────────────
//
// With the bytes of all blocks reversed and the hash key multiplied by x, the field
// is the one of POLYVAL (RFC 8452, appendix A), where a product is reduced with two
// multiplications. The products of eight blocks are added up and reduced once.

struct Product {
  V low;
  V mid;
  V high;
};

QBUEM_AES_FN void mul_add(Product &p, V a, V b) noexcept {
  p.low = vxor(p.low, mul_low(a, b));
  p.high = vxor(p.high, mul_high(a, b));
  p.mid = vxor(p.mid, mul_low(vxor(a, vswap(a)), vxor(b, vswap(b))));
}

QBUEM_AES_FN V reduce(const Product &p) noexcept {
  const V poly = vwords(0xC200000000000000ULL, 0);
  const V mid = vxor(p.mid, vxor(p.low, p.high));
  V low = vxor(p.low, vup(mid));
  const V high = vxor(p.high, vdown(mid));
  low = vxor(vswap(low), mul_low(low, poly));
  low = vxor(vswap(low), mul_low(low, poly));
  return vxor(high, low);
}

QBUEM_AES_FN V mul(V a, V b) noexcept {
  const V zero = vwords(0, 0);
  Product p{zero, zero, zero};
  mul_add(p, a, b);
  return reduce(p);
}

/** Takes up to eight blocks into @p acc. The powers of the key are at @p h. */
QBUEM_AES_FN V hash_blocks(V acc, const V *x, size_t n, const uint8_t *h) noexcept {
  const V zero = vwords(0, 0);
  Product p{zero, zero, zero};
#  pragma GCC unroll 8
  for (size_t i = 0; i < n; ++i) {
    const V b = vreverse(x[i]);
    mul_add(p, i == 0 ? vxor(b, acc) : b, vload(h + (n - 1 - i) * 16));
  }
  return reduce(p);
}

// ─── Keys ────────────────────────────────────────────────────────────────────

QBUEM_TARGET_AES inline void expand(Schedule &ks, const uint8_t *key, size_t key_bytes) noexcept {
  const size_t nk = key_bytes / 4;
  ks.rounds = static_cast<unsigned>(nk + 6);
  uint8_t *w = ks.round.data();
  std::memcpy(w, key, key_bytes);
  uint32_t rcon = 1;
  for (size_t i = nk; i < size_t{4} * (ks.rounds + 1); ++i) {
    uint32_t t = load<uint32_t, std::endian::little>(w + (i - 1) * 4);
    if (i % nk == 0) {
      t = std::rotr(sub_word(t), 8) ^ rcon;
      rcon = (rcon << 1) ^ ((rcon >> 7) * 0x11B);
    } else if (nk > 6 && i % nk == 4) {
      t = sub_word(t);
    }
    store<std::endian::little>(w + i * 4, t ^ load<uint32_t, std::endian::little>(w + (i - nk) * 4));
  }

  V b[1] = {vwords(0, 0)};
  encrypt<1>(ks, b);
  std::array<uint8_t, 16> raw;
  vstore(raw.data(), vreverse(b[0]));
  const auto low = load<uint64_t, std::endian::little>(raw.data());
  const auto high = load<uint64_t, std::endian::little>(raw.data() + 8);
  const uint64_t carry = uint64_t{0} - (high >> 63);
  const V h = vwords((low << 1) ^ (carry & 1),
                     ((high << 1) | (low >> 63)) ^ (carry & 0xC200000000000000ULL));
  V power = h;
  vstore(ks.h.data(), h);
  for (size_t i = 1; i < kWide; ++i) {
    power = mul(power, h);
    vstore(ks.h.data() + i * 16, power);
  }
  secure_zero(raw);
}

// ─── GCM ─────────────────────────────────────────────────────────────────────

/** Takes @p data, filled up with zeros to whole blocks, into @p acc. */
QBUEM_AES_FN V hash(const Schedule &ks, V acc, const uint8_t *p, size_t len) noexcept {
  V x[kWide];
  for (; len >= kWide * 16; p += kWide * 16, len -= kWide * 16) {
#  pragma GCC unroll 8
    for (size_t i = 0; i < kWide; ++i)
      x[i] = vload(p + i * 16);
    acc = hash_blocks(acc, x, kWide, ks.h.data());
  }
  size_t n = 0;
  for (; len >= 16; p += 16, len -= 16)
    x[n++] = vload(p);
  if (len != 0) {
    std::array<uint8_t, 16> last{};
    std::memcpy(last.data(), p, len);
    x[n++] = vload(last.data());
  }
  return n == 0 ? acc : hash_blocks(acc, x, n, ks.h.data());
}

QBUEM_AES_FN V counter_block(const AesGcmNonce &nonce, uint32_t counter) noexcept {
  std::array<uint8_t, 16> b;
  std::memcpy(b.data(), nonce.data(), 12);
  store<std::endian::big>(b.data() + 12, counter);
  return vload(b.data());
}

/** Encrypts or decrypts; @p acc takes in the ciphertext if @p Hash. */
template <bool Hash>
QBUEM_TARGET_AES inline void crypt(const Schedule &ks, const AesGcmNonce &nonce, const uint8_t *src,
                                   uint8_t *dst, size_t len, uint8_t *acc_bytes) noexcept {
  V acc = vload(acc_bytes);
  uint32_t counter = 2;
  V b[kWide];
  for (; len >= kWide * 16; src += kWide * 16, dst += kWide * 16, len -= kWide * 16) {
#  pragma GCC unroll 8
    for (size_t i = 0; i < kWide; ++i)
      b[i] = counter_block(nonce, counter + static_cast<uint32_t>(i));
    counter += static_cast<uint32_t>(kWide);
    encrypt<kWide>(ks, b);
#  pragma GCC unroll 8
    for (size_t i = 0; i < kWide; ++i) {
      b[i] = vxor(b[i], vload(src + i * 16));
      vstore(dst + i * 16, b[i]);
    }
    if constexpr (Hash)
      acc = hash_blocks(acc, b, kWide, ks.h.data());
  }
  if (len != 0) {
    const size_t n = (len + 15) / 16;
    std::array<uint8_t, kWide * 16> t{};
    std::memcpy(t.data(), src, len);
    for (size_t i = 0; i < n; ++i)
      b[i] = counter_block(nonce, counter + static_cast<uint32_t>(i));
    if (n == 1)
      encrypt<1>(ks, b);
    else if (n <= 4)
      encrypt<4>(ks, b);
    else
      encrypt<kWide>(ks, b);
    for (size_t i = 0; i < n; ++i)
      vstore(t.data() + i * 16, vxor(b[i], vload(t.data() + i * 16)));
    std::memcpy(dst, t.data(), len);
    if constexpr (Hash)
      acc = hash(ks, acc, dst, len);
    secure_zero(t);
  }
  vstore(acc_bytes, acc);
}

QBUEM_TARGET_AES inline void hash_into(const Schedule &ks, uint8_t *acc, const uint8_t *p,
                                       size_t len) noexcept {
  vstore(acc, hash(ks, vload(acc), p, len));
}

/** The tag from the hash of the data and of the lengths. */
QBUEM_TARGET_AES inline AesGcmTag tag(const Schedule &ks, const AesGcmNonce &nonce,
                                      const uint8_t *acc, uint64_t aad_len,
                                      uint64_t len) noexcept {
  std::array<uint8_t, 16> lengths;
  store<std::endian::big>(lengths.data(), aad_len * 8);
  store<std::endian::big>(lengths.data() + 8, len * 8);
  const V h = hash(ks, vload(acc), lengths.data(), lengths.size());
  V b[1] = {counter_block(nonce, 1)};
  encrypt<1>(ks, b);
  AesGcmTag out;
  vstore(out.data(), vxor(vreverse(h), b[0]));
  return out;
}
#  undef QBUEM_AES_FN
#endif

/** The counter of the blocks is 32 bits wide; 0 and 1 are not for data. */
inline constexpr uint64_t kMaxBytes = ((uint64_t{1} << 32) - 2) * 16;

} // namespace detail::aes

/**
 * @brief AES-GCM with one key. `seal()` and `open()` may be called from many threads.
 * @tparam KeyBytes 16 or 32.
 */
template <size_t KeyBytes>
class AesGcm {
  static_assert(KeyBytes == 16 || KeyBytes == 32, "AES-GCM takes keys of 16 or 32 bytes");

public:
  /// A key.
  using KeyArray = std::array<uint8_t, KeyBytes>;

  /** @brief Prepares a key. `errc::function_not_supported` without AES instructions. */
  [[nodiscard]] static Result<AesGcm> create(const KeyArray &key) noexcept {
#if defined(QBUEM_AES_GCM)
    if (detail::has_aes()) {
      AesGcm out;
      detail::aes::expand(out.ks_, key.data(), KeyBytes);
      return out;
    }
#endif
    // not covered from here: processors without the instructions
    (void)key;
    return detail::fail(std::errc::function_not_supported);
    // covered again
  }

  /**
   * @brief Encrypts @p plaintext into @p ciphertext, which may be the same memory.
   * @param aad Data that is not encrypted but has to be the same for opening.
   * @returns `errc::invalid_argument` if @p ciphertext is too short, or if the
   *          message is longer than 64 GiB.
   */
  [[nodiscard]] Result<void> seal(const AesGcmNonce &nonce, std::span<const uint8_t> aad,
                                  std::span<const uint8_t> plaintext, std::span<uint8_t> ciphertext,
                                  AesGcmTag &tag) const noexcept {
    if (ciphertext.size() < plaintext.size() || plaintext.size() > detail::aes::kMaxBytes)
      return detail::fail(std::errc::invalid_argument);
#if defined(QBUEM_AES_GCM)
    std::array<uint8_t, 16> acc{};
    if (!aad.empty())
      detail::aes::hash_into(ks_, acc.data(), aad.data(), aad.size());
    detail::aes::crypt<true>(ks_, nonce, plaintext.data(), ciphertext.data(), plaintext.size(),
                             acc.data());
    tag = detail::aes::tag(ks_, nonce, acc.data(), aad.size(), plaintext.size());
    return {};
#else
    (void)nonce, (void)aad, (void)tag;
    return detail::fail(std::errc::function_not_supported);
#endif
  }

  /**
   * @brief Checks the tag, then decrypts into @p plaintext, which may be the same memory.
   * @returns `errc::bad_message` if the tag is wrong; @p plaintext is then not written.
   */
  [[nodiscard]] Result<void> open(const AesGcmNonce &nonce, std::span<const uint8_t> aad,
                                  std::span<const uint8_t> ciphertext, const AesGcmTag &tag,
                                  std::span<uint8_t> plaintext) const noexcept {
    if (plaintext.size() < ciphertext.size() || ciphertext.size() > detail::aes::kMaxBytes)
      return detail::fail(std::errc::invalid_argument);
#if defined(QBUEM_AES_GCM)
    std::array<uint8_t, 16> acc{};
    if (!aad.empty())
      detail::aes::hash_into(ks_, acc.data(), aad.data(), aad.size());
    if (!ciphertext.empty())
      detail::aes::hash_into(ks_, acc.data(), ciphertext.data(), ciphertext.size());
    const AesGcmTag right =
        detail::aes::tag(ks_, nonce, acc.data(), aad.size(), ciphertext.size());
    if (!detail::same_bytes(right.data(), tag.data(), tag.size()))
      return detail::fail(std::errc::bad_message);
    detail::aes::crypt<false>(ks_, nonce, ciphertext.data(), plaintext.data(), ciphertext.size(),
                              acc.data());
    return {};
#else
    (void)nonce, (void)aad, (void)tag;
    return detail::fail(std::errc::function_not_supported);
#endif
  }

  /** @brief Clears the key. The object is of no use after this. */
  void wipe() noexcept {
#if defined(QBUEM_AES_GCM)
    secure_zero(ks_);
#endif
  }

private:
  AesGcm() = default;
#if defined(QBUEM_AES_GCM)
  detail::aes::Schedule ks_;
#endif
};

/** @brief AES-GCM with a key of 128 bits. */
using AesGcm128 = AesGcm<16>;
/** @brief AES-GCM with a key of 256 bits. */
using AesGcm256 = AesGcm<32>;

} // namespace qbuem::crypto
