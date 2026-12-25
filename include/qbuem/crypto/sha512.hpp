#pragma once

/**
 * @file qbuem/crypto/sha512.hpp
 * @brief SHA-512, SHA-384, SHA-512/256 and SHA-512/224 (FIPS 180-4).
 * @ingroup qbuem_crypto
 *
 * Uses the SHA-512 instructions of ARMv8.2 if the processor has them. On x86 it is
 * plain C++: the instructions there are too new to be tested by this project.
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

/// What SHA-512 gives.
using Sha512Digest = std::array<uint8_t, 64>;
/// What SHA-384 gives.
using Sha384Digest = std::array<uint8_t, 48>;
/// What SHA-512/256 gives.
using Sha512_256Digest = std::array<uint8_t, 32>;
/// What SHA-512/224 gives.
using Sha512_224Digest = std::array<uint8_t, 28>;

namespace detail::sha512 {

using State = std::array<uint64_t, 8>;

alignas(64) inline constexpr std::array<uint64_t, 80> K = {
    0x428a2f98d728ae22ULL, 0x7137449123ef65cdULL, 0xb5c0fbcfec4d3b2fULL,
    0xe9b5dba58189dbbcULL, 0x3956c25bf348b538ULL, 0x59f111f1b605d019ULL,
    0x923f82a4af194f9bULL, 0xab1c5ed5da6d8118ULL, 0xd807aa98a3030242ULL,
    0x12835b0145706fbeULL, 0x243185be4ee4b28cULL, 0x550c7dc3d5ffb4e2ULL,
    0x72be5d74f27b896fULL, 0x80deb1fe3b1696b1ULL, 0x9bdc06a725c71235ULL,
    0xc19bf174cf692694ULL, 0xe49b69c19ef14ad2ULL, 0xefbe4786384f25e3ULL,
    0x0fc19dc68b8cd5b5ULL, 0x240ca1cc77ac9c65ULL, 0x2de92c6f592b0275ULL,
    0x4a7484aa6ea6e483ULL, 0x5cb0a9dcbd41fbd4ULL, 0x76f988da831153b5ULL,
    0x983e5152ee66dfabULL, 0xa831c66d2db43210ULL, 0xb00327c898fb213fULL,
    0xbf597fc7beef0ee4ULL, 0xc6e00bf33da88fc2ULL, 0xd5a79147930aa725ULL,
    0x06ca6351e003826fULL, 0x142929670a0e6e70ULL, 0x27b70a8546d22ffcULL,
    0x2e1b21385c26c926ULL, 0x4d2c6dfc5ac42aedULL, 0x53380d139d95b3dfULL,
    0x650a73548baf63deULL, 0x766a0abb3c77b2a8ULL, 0x81c2c92e47edaee6ULL,
    0x92722c851482353bULL, 0xa2bfe8a14cf10364ULL, 0xa81a664bbc423001ULL,
    0xc24b8b70d0f89791ULL, 0xc76c51a30654be30ULL, 0xd192e819d6ef5218ULL,
    0xd69906245565a910ULL, 0xf40e35855771202aULL, 0x106aa07032bbd1b8ULL,
    0x19a4c116b8d2d0c8ULL, 0x1e376c085141ab53ULL, 0x2748774cdf8eeb99ULL,
    0x34b0bcb5e19b48a8ULL, 0x391c0cb3c5c95a63ULL, 0x4ed8aa4ae3418acbULL,
    0x5b9cca4f7763e373ULL, 0x682e6ff3d6b2b8a3ULL, 0x748f82ee5defb2fcULL,
    0x78a5636f43172f60ULL, 0x84c87814a1f0ab72ULL, 0x8cc702081a6439ecULL,
    0x90befffa23631e28ULL, 0xa4506cebde82bde9ULL, 0xbef9a3f7b2c67915ULL,
    0xc67178f2e372532bULL, 0xca273eceea26619cULL, 0xd186b8c721c0c207ULL,
    0xeada7dd6cde0eb1eULL, 0xf57d4f7fee6ed178ULL, 0x06f067aa72176fbaULL,
    0x0a637dc5a2c898a6ULL, 0x113f9804bef90daeULL, 0x1b710b35131c471bULL,
    0x28db77f523047d84ULL, 0x32caab7b40c72493ULL, 0x3c9ebe0a15c9bebcULL,
    0x431d67c49c100d4cULL, 0x4cc5d4becb3e42b6ULL, 0x597f299cfc657e2aULL,
    0x5fcb6fab3ad6faecULL, 0x6c44198c4a475817ULL,
};

inline constexpr State H0_512 = {
    0x6a09e667f3bcc908ULL, 0xbb67ae8584caa73bULL,
    0x3c6ef372fe94f82bULL, 0xa54ff53a5f1d36f1ULL,
    0x510e527fade682d1ULL, 0x9b05688c2b3e6c1fULL,
    0x1f83d9abfb41bd6bULL, 0x5be0cd19137e2179ULL,
};
inline constexpr State H0_384 = {
    0xcbbb9d5dc1059ed8ULL, 0x629a292a367cd507ULL,
    0x9159015a3070dd17ULL, 0x152fecd8f70e5939ULL,
    0x67332667ffc00b31ULL, 0x8eb44a8768581511ULL,
    0xdb0c2e0d64f98fa7ULL, 0x47b5481dbefa4fa4ULL,
};
inline constexpr State H0_512_256 = {
    0x22312194fc2bf72cULL, 0x9f555fa3c84c64c2ULL,
    0x2393b86b6f53b151ULL, 0x963877195940eabdULL,
    0x96283ee2a88effe3ULL, 0xbe5e1e2553863992ULL,
    0x2b0199fc2c85b8aaULL, 0x0eb72ddc81c52ca2ULL,
};
inline constexpr State H0_512_224 = {
    0x8c3d37c819544da2ULL, 0x73e1996689dcd4d6ULL,
    0x1dfab7ae32ff9c82ULL, 0x679dd514582f9fcfULL,
    0x0f6d2b697bd44da8ULL, 0x77e36f7304c48942ULL,
    0x3f9d85a86a1d36c8ULL, 0x1112e6ad91d692a1ULL,
};

inline void compress_scalar(State &state, const uint8_t *p, size_t blocks) noexcept {
  for (; blocks != 0; --blocks, p += 128) {
    std::array<uint64_t, 16> w;
    for (size_t i = 0; i < 16; ++i)
      w[i] = load<uint64_t, std::endian::big>(p + i * 8);
    auto [a, b, c, d, e, f, g, h] = state;
#pragma GCC unroll 16
    for (size_t i = 0; i < 80; ++i) {
      if (i >= 16) {
        const uint64_t x = w[(i + 1) & 15];
        const uint64_t y = w[(i + 14) & 15];
        w[i & 15] += w[(i + 9) & 15] + (std::rotr(x, 1) ^ std::rotr(x, 8) ^ (x >> 7)) +
                     (std::rotr(y, 19) ^ std::rotr(y, 61) ^ (y >> 6));
      }
      const uint64_t t1 = h + (std::rotr(e, 14) ^ std::rotr(e, 18) ^ std::rotr(e, 41)) +
                          ((e & f) ^ (~e & g)) + K[i] + w[i & 15];
      const uint64_t t2 =
          (std::rotr(a, 28) ^ std::rotr(a, 34) ^ std::rotr(a, 39)) + ((a & b) ^ (a & c) ^ (b & c));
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
QBUEM_TARGET_SHA512 inline void compress_hw(State &state, const uint8_t *p,
                                            size_t blocks) noexcept {
  uint64x2_t ab = vld1q_u64(state.data());
  uint64x2_t cd = vld1q_u64(state.data() + 2);
  uint64x2_t ef = vld1q_u64(state.data() + 4);
  uint64x2_t gh = vld1q_u64(state.data() + 6);
  for (; blocks != 0; --blocks, p += 128) {
    const uint64x2_t ab0 = ab;
    const uint64x2_t cd0 = cd;
    const uint64x2_t ef0 = ef;
    const uint64x2_t gh0 = gh;
    uint64x2_t w[8];
#pragma GCC unroll 8
    for (size_t i = 0; i < 8; ++i)
      w[i] = vreinterpretq_u64_u8(vrev64q_u8(vld1q_u8(p + i * 16)));
#pragma GCC unroll 40
    for (size_t i = 0; i < 40; ++i) {
      if (i >= 8)
        w[i & 7] = vsha512su1q_u64(vsha512su0q_u64(w[i & 7], w[(i + 1) & 7]), w[(i + 7) & 7],
                                   vextq_u64(w[(i + 4) & 7], w[(i + 5) & 7], 1));
      const uint64x2_t wk = vaddq_u64(w[i & 7], vld1q_u64(&K[i * 2]));
      const uint64x2_t in = vaddq_u64(vextq_u64(wk, wk, 1), gh);
      const uint64x2_t t = vsha512hq_u64(in, vextq_u64(ef, gh, 1), vextq_u64(cd, ef, 1));
      gh = ef;
      ef = vaddq_u64(cd, t);
      const uint64x2_t next = vsha512h2q_u64(t, cd, ab);
      cd = ab;
      ab = next;
    }
    ab = vaddq_u64(ab, ab0);
    cd = vaddq_u64(cd, cd0);
    ef = vaddq_u64(ef, ef0);
    gh = vaddq_u64(gh, gh0);
  }
  vst1q_u64(state.data(), ab);
  vst1q_u64(state.data() + 2, cd);
  vst1q_u64(state.data() + 4, ef);
  vst1q_u64(state.data() + 6, gh);
}
#endif

/** Takes @p blocks blocks of 128 bytes into @p state. */
inline void compress(State &state, const uint8_t *p, size_t blocks) noexcept {
#if defined(QBUEM_CRYPTO_ARM)
  if (has_sha512())
    return compress_hw(state, p, blocks);
#endif
  compress_scalar(state, p, blocks); // not covered: processors without the instructions; tested by itself
}

} // namespace detail::sha512

/** @brief SHA-512, or one of its shorter variants, over data that comes in parts. */
class Sha512Context {
public:
  /// Bytes that it works on at a time.
  static constexpr size_t kBlockSize = 128;
  /// Bytes of a SHA-512 digest.
  static constexpr size_t kDigestSize = 64;
  /// What finalize() gives.
  using DigestType = Sha512Digest;

  /// Which hash it is. The shorter ones begin with other numbers and give fewer bytes.
  enum class Variant : uint8_t { SHA512, SHA384, SHA512_256, SHA512_224 };

  /// Nothing has been hashed yet.
  explicit constexpr Sha512Context(Variant v = Variant::SHA512) noexcept
      : state_(initial(v)), variant_(v) {}

  /** @brief Starts again, as the same variant. */
  void reset() noexcept { *this = Sha512Context{variant_}; }

  /// The next part of the message.
  void update(std::span<const uint8_t> data) noexcept {
    if (data.empty())
      return;
    const uint8_t *p = data.data();
    size_t n = data.size();
    const size_t held = static_cast<size_t>(total_ % 128);
    total_ += n;
    if (held != 0) {
      const size_t take = std::min(n, 128 - held);
      std::memcpy(buf_.data() + held, p, take);
      if (held + take < 128)
        return;
      detail::sha512::compress(state_, buf_.data(), 1);
      p += take;
      n -= take;
    }
    if (n >= 128) {
      detail::sha512::compress(state_, p, n / 128);
      p += n / 128 * 128;
      n %= 128;
    }
    if (n != 0)
      std::memcpy(buf_.data(), p, n);
  }
  /// The same for a text.
  void update(std::string_view s) noexcept { update(detail::bytes(s)); }

  /** @brief The digest of what came so far. The context is not changed. */
  [[nodiscard]] Sha512Digest finalize() const noexcept { return finish<64>(); }
  /** @brief The digest of a context made with the variant of that name. */
  [[nodiscard]] Sha384Digest finalize_384() const noexcept { return finish<48>(); }
  /// For Variant::SHA512_256.
  [[nodiscard]] Sha512_256Digest finalize_512_256() const noexcept { return finish<32>(); }
  /// For Variant::SHA512_224.
  [[nodiscard]] Sha512_224Digest finalize_512_224() const noexcept { return finish<28>(); }

  /** @brief The state after whole blocks, for HMAC and PBKDF2. */
  [[nodiscard]] const detail::sha512::State &state() const noexcept { return state_; }

private:
  static constexpr const detail::sha512::State &initial(Variant v) noexcept {
    switch (v) {
    case Variant::SHA384:
      return detail::sha512::H0_384;
    case Variant::SHA512_256:
      return detail::sha512::H0_512_256;
    case Variant::SHA512_224:
      return detail::sha512::H0_512_224;
    case Variant::SHA512:
      break;
    }
    return detail::sha512::H0_512;
  }

  template <size_t N>
  [[nodiscard]] std::array<uint8_t, N> finish() const noexcept {
    detail::sha512::State st = state_;
    std::array<uint8_t, 256> last{};
    const size_t held = static_cast<size_t>(total_ % 128);
    std::memcpy(last.data(), buf_.data(), held);
    last[held] = 0x80;
    const size_t blocks = held < 112 ? 1 : 2;
    detail::store<std::endian::big>(last.data() + blocks * 128 - 16, total_ >> 61);
    detail::store<std::endian::big>(last.data() + blocks * 128 - 8, total_ << 3);
    detail::sha512::compress(st, last.data(), blocks);
    std::array<uint8_t, 64> all;
    for (size_t i = 0; i < 8; ++i)
      detail::store<std::endian::big>(all.data() + i * 8, st[i]);
    std::array<uint8_t, N> out;
    std::memcpy(out.data(), all.data(), N);
    return out;
  }

  detail::sha512::State state_;
  uint64_t total_ = 0;
  std::array<uint8_t, 128> buf_{};
  Variant variant_;
};

/** @brief SHA-512 of @p data. */
[[nodiscard]] inline Sha512Digest sha512(std::span<const uint8_t> data) noexcept {
  Sha512Context h;
  h.update(data);
  return h.finalize();
}
/// The same for a text.
[[nodiscard]] inline Sha512Digest sha512(std::string_view s) noexcept {
  return sha512(detail::bytes(s));
}

/** @brief SHA-384 of @p data. */
[[nodiscard]] inline Sha384Digest sha384(std::span<const uint8_t> data) noexcept {
  Sha512Context h{Sha512Context::Variant::SHA384};
  h.update(data);
  return h.finalize_384();
}
/// The same for a text.
[[nodiscard]] inline Sha384Digest sha384(std::string_view s) noexcept {
  return sha384(detail::bytes(s));
}

/** @brief SHA-512/256 of @p data. */
[[nodiscard]] inline Sha512_256Digest sha512_256(std::span<const uint8_t> data) noexcept {
  Sha512Context h{Sha512Context::Variant::SHA512_256};
  h.update(data);
  return h.finalize_512_256();
}
/// The same for a text.
[[nodiscard]] inline Sha512_256Digest sha512_256(std::string_view s) noexcept {
  return sha512_256(detail::bytes(s));
}

/** @brief SHA-512/224 of @p data. */
[[nodiscard]] inline Sha512_224Digest sha512_224(std::span<const uint8_t> data) noexcept {
  Sha512Context h{Sha512Context::Variant::SHA512_224};
  h.update(data);
  return h.finalize_512_224();
}

} // namespace qbuem::crypto
