#pragma once

/**
 * @file qbuem/crypto/sha256.hpp
 * @brief SHA-256 and SHA-224 (FIPS 180-4).
 * @ingroup qbuem_crypto
 *
 * Uses the SHA-256 instructions of the processor if it has them (x86 SHA extensions,
 * ARMv8 cryptography extensions), whatever the program was compiled for.
 *
 * @code
 * Sha256Digest d = sha256("abc");
 *
 * Sha256Context h;                  // in parts
 * h.update(first);
 * h.update(second);
 * Sha256Digest both = h.finalize(); // h can go on after this
 * @endcode
 */

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <cstring>
#include <span>
#include <string_view>

#include <qbuem/crypto/detail.hpp>

namespace qbuem::crypto {

/** @brief 256-bit SHA-256 digest. */
using Sha256Digest = std::array<uint8_t, 32>;
/** @brief 224-bit SHA-224 digest. */
using Sha224Digest = std::array<uint8_t, 28>;

namespace detail::sha256 {

using State = std::array<uint32_t, 8>;

alignas(64) inline constexpr std::array<uint32_t, 64> K = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u,
    0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
    0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
    0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
    0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu,
    0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u,
    0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
    0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
    0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u,
    0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u,
    0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
    0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u,
};

inline constexpr State H0_256 = {
    0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
    0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u,
};
inline constexpr State H0_224 = {
    0xc1059ed8u, 0x367cd507u, 0x3070dd17u, 0xf70e5939u,
    0xffc00b31u, 0x68581511u, 0x64f98fa7u, 0xbefa4fa4u,
};

inline void compress_scalar(State &state, const uint8_t *p, size_t blocks) noexcept {
  for (; blocks != 0; --blocks, p += 64) {
    std::array<uint32_t, 16> w;
    for (size_t i = 0; i < 16; ++i)
      w[i] = load<uint32_t, std::endian::big>(p + i * 4);
    auto [a, b, c, d, e, f, g, h] = state;
    for (size_t i = 0; i < 64; ++i) {
      if (i >= 16) {
        const uint32_t x = w[(i + 1) & 15];
        const uint32_t y = w[(i + 14) & 15];
        w[i & 15] += w[(i + 9) & 15] + (std::rotr(x, 7) ^ std::rotr(x, 18) ^ (x >> 3)) +
                     (std::rotr(y, 17) ^ std::rotr(y, 19) ^ (y >> 10));
      }
      const uint32_t t1 = h + (std::rotr(e, 6) ^ std::rotr(e, 11) ^ std::rotr(e, 25)) +
                          ((e & f) ^ (~e & g)) + K[i] + w[i & 15];
      const uint32_t t2 =
          (std::rotr(a, 2) ^ std::rotr(a, 13) ^ std::rotr(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
      h = g;
      g = f;
      f = e;
      e = d + t1;
      d = c;
      c = b;
      b = a;
      a = t1 + t2;
    }
    state[0] += a;
    state[1] += b;
    state[2] += c;
    state[3] += d;
    state[4] += e;
    state[5] += f;
    state[6] += g;
    state[7] += h;
  }
}

#if defined(QBUEM_CRYPTO_ARM)
QBUEM_TARGET_SHA2 inline void compress_hw(State &state, const uint8_t *p, size_t blocks) noexcept {
  uint32x4_t abcd = vld1q_u32(state.data());
  uint32x4_t efgh = vld1q_u32(state.data() + 4);
  for (; blocks != 0; --blocks, p += 64) {
    const uint32x4_t abcd0 = abcd;
    const uint32x4_t efgh0 = efgh;
    uint32x4_t w[4];
#pragma GCC unroll 4
    for (size_t i = 0; i < 4; ++i)
      w[i] = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(p + i * 16)));
#pragma GCC unroll 16
    for (size_t i = 0; i < 16; ++i) {
      if (i >= 4)
        w[i & 3] = vsha256su1q_u32(vsha256su0q_u32(w[i & 3], w[(i + 1) & 3]), w[(i + 2) & 3],
                                   w[(i + 3) & 3]);
      const uint32x4_t wk = vaddq_u32(w[i & 3], vld1q_u32(&K[i * 4]));
      const uint32x4_t t = vsha256hq_u32(abcd, efgh, wk);
      efgh = vsha256h2q_u32(efgh, abcd, wk);
      abcd = t;
    }
    abcd = vaddq_u32(abcd, abcd0);
    efgh = vaddq_u32(efgh, efgh0);
  }
  vst1q_u32(state.data(), abcd);
  vst1q_u32(state.data() + 4, efgh);
}
#elif defined(QBUEM_CRYPTO_X86)
QBUEM_TARGET_SHA2 inline void compress_hw(State &state, const uint8_t *p, size_t blocks) noexcept {
  const __m128i swap = _mm_set_epi64x(0x0c0d0e0f08090a0bLL, 0x0405060700010203LL);
  auto *s = reinterpret_cast<__m128i *>(state.data());
  // The instructions want the words as {a,b,e,f} and {c,d,g,h}.
  __m128i t = _mm_shuffle_epi32(_mm_loadu_si128(s), 0xB1);
  __m128i cdgh = _mm_shuffle_epi32(_mm_loadu_si128(s + 1), 0x1B);
  __m128i abef = _mm_alignr_epi8(t, cdgh, 8);
  cdgh = _mm_blend_epi16(cdgh, t, 0xF0);
  for (; blocks != 0; --blocks, p += 64) {
    const __m128i abef0 = abef;
    const __m128i cdgh0 = cdgh;
    __m128i w[4];
#pragma GCC unroll 4
    for (size_t i = 0; i < 4; ++i)
      w[i] = _mm_shuffle_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i *>(p + i * 16)), swap);
#pragma GCC unroll 16
    for (size_t i = 0; i < 16; ++i) {
      if (i >= 4) {
        const __m128i w1 = w[(i + 3) & 3];
        const __m128i x = _mm_add_epi32(_mm_sha256msg1_epu32(w[i & 3], w[(i + 1) & 3]),
                                        _mm_alignr_epi8(w1, w[(i + 2) & 3], 4));
        w[i & 3] = _mm_sha256msg2_epu32(x, w1);
      }
      const __m128i wk =
          _mm_add_epi32(w[i & 3], _mm_load_si128(reinterpret_cast<const __m128i *>(&K[i * 4])));
      cdgh = _mm_sha256rnds2_epu32(cdgh, abef, wk);
      abef = _mm_sha256rnds2_epu32(abef, cdgh, _mm_shuffle_epi32(wk, 0x0E));
    }
    abef = _mm_add_epi32(abef, abef0);
    cdgh = _mm_add_epi32(cdgh, cdgh0);
  }
  t = _mm_shuffle_epi32(abef, 0x1B);
  cdgh = _mm_shuffle_epi32(cdgh, 0xB1);
  _mm_storeu_si128(s, _mm_blend_epi16(t, cdgh, 0xF0));
  _mm_storeu_si128(s + 1, _mm_alignr_epi8(cdgh, t, 8));
}
#endif

/** Takes @p blocks blocks of 64 bytes into @p state. */
inline void compress(State &state, const uint8_t *p, size_t blocks) noexcept {
#if defined(QBUEM_CRYPTO_ARM) || defined(QBUEM_CRYPTO_X86)
  if (has_sha256()) [[likely]]
    return compress_hw(state, p, blocks);
#endif
  compress_scalar(state, p, blocks); // not covered: processors without the instructions; tested by itself
}

} // namespace detail::sha256

/** @brief SHA-256 or SHA-224 over data that comes in parts. */
class Sha256Context {
public:
  /// Bytes that it works on at a time.
  static constexpr size_t kBlockSize = 64;
  /// Bytes of a SHA-256 digest.
  static constexpr size_t kDigestSize = 32;
  /// What finalize() gives.
  using DigestType = Sha256Digest;

  /// Which hash it is. SHA-224 begins with other numbers and gives fewer bytes.
  enum class Variant : uint8_t { SHA256, SHA224 };

  /// Nothing has been hashed yet.
  explicit constexpr Sha256Context(Variant v = Variant::SHA256) noexcept
      : state_(v == Variant::SHA224 ? detail::sha256::H0_224 : detail::sha256::H0_256) {}

  /** @brief Starts again, as SHA-256. */
  void reset() noexcept { *this = Sha256Context{}; }

  /// The next part of the message.
  void update(std::span<const uint8_t> data) noexcept {
    if (data.empty())
      return;
    const uint8_t *p = data.data();
    size_t n = data.size();
    const size_t held = static_cast<size_t>(total_ % 64);
    total_ += n;
    if (held != 0) {
      const size_t take = std::min(n, 64 - held);
      std::memcpy(buf_.data() + held, p, take);
      if (held + take < 64)
        return;
      detail::sha256::compress(state_, buf_.data(), 1);
      p += take;
      n -= take;
    }
    if (n >= 64) {
      detail::sha256::compress(state_, p, n / 64);
      p += n / 64 * 64;
      n %= 64;
    }
    if (n != 0)
      std::memcpy(buf_.data(), p, n);
  }
  /// The same for a text.
  void update(std::string_view s) noexcept { update(detail::bytes(s)); }

  /** @brief The digest of what came so far. The context is not changed. */
  [[nodiscard]] Sha256Digest finalize() const noexcept { return finish<32>(); }

  /** @brief The digest of a context made with `Variant::SHA224`. */
  [[nodiscard]] Sha224Digest finalize_224() const noexcept { return finish<28>(); }

  /** @brief The state after whole blocks, for HMAC and PBKDF2. */
  [[nodiscard]] const detail::sha256::State &state() const noexcept { return state_; }

private:
  template <size_t N>
  [[nodiscard]] std::array<uint8_t, N> finish() const noexcept {
    detail::sha256::State st = state_;
    std::array<uint8_t, 128> last{};
    const size_t held = static_cast<size_t>(total_ % 64);
    std::memcpy(last.data(), buf_.data(), held);
    last[held] = 0x80;
    const size_t blocks = held < 56 ? 1 : 2;
    detail::store<std::endian::big>(last.data() + blocks * 64 - 8, total_ * 8);
    detail::sha256::compress(st, last.data(), blocks);
    std::array<uint8_t, N> out;
    for (size_t i = 0; i < N / 4; ++i)
      detail::store<std::endian::big>(out.data() + i * 4, st[i]);
    return out;
  }

  detail::sha256::State state_;
  uint64_t total_ = 0;
  std::array<uint8_t, 64> buf_{};
};

/** @brief SHA-256 of @p data. */
[[nodiscard]] inline Sha256Digest sha256(std::span<const uint8_t> data) noexcept {
  Sha256Context h;
  h.update(data);
  return h.finalize();
}
/// The same for a text.
[[nodiscard]] inline Sha256Digest sha256(std::string_view s) noexcept {
  return sha256(detail::bytes(s));
}

/** @brief SHA-224 of @p data. */
[[nodiscard]] inline Sha224Digest sha224(std::span<const uint8_t> data) noexcept {
  Sha256Context h{Sha256Context::Variant::SHA224};
  h.update(data);
  return h.finalize_224();
}
/// The same for a text.
[[nodiscard]] inline Sha224Digest sha224(std::string_view s) noexcept {
  return sha224(detail::bytes(s));
}

} // namespace qbuem::crypto
