#pragma once

/**
 * @file qbuem/crypto/chacha20.hpp
 * @brief The ChaCha20 stream cipher (RFC 8439).
 * @ingroup qbuem_crypto
 *
 * It only hides data. Whoever can change the ciphertext can change the plaintext, so
 * use `chacha20_poly1305_seal()` or `seal_easy()` unless something else protects it.
 * Never use a nonce twice with the same key.
 *
 * Works on 8 blocks at a time, or 4 on x86 without AVX2. The time does not depend on the data.
 */

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <cstring>
#include <span>

#include <qbuem/crypto/detail.hpp>

namespace qbuem::crypto {

/// A key: 256 random bits.
using ChaCha20Key = std::array<uint8_t, 32>;
/// Never use one twice with the same key.
using ChaCha20Nonce = std::array<uint8_t, 12>;
/// What one step of the cipher gives.
using ChaCha20Block = std::array<uint8_t, 64>;

namespace detail::chacha {

/** The 16 words that a block starts from (RFC 8439 §2.3). */
using Input = std::array<uint32_t, 16>;

[[nodiscard]] inline Input input(const uint8_t *key, const uint8_t *nonce,
                                 uint32_t counter) noexcept {
  Input in{0x61707865U, 0x3320646eU, 0x79622d32U, 0x6b206574U};
  for (size_t i = 0; i < 8; ++i)
    in[4 + i] = load<uint32_t, std::endian::little>(key + i * 4);
  in[12] = counter;
  for (size_t i = 0; i < 3; ++i)
    in[13 + i] = load<uint32_t, std::endian::little>(nonce + i * 4);
  return in;
}

template <typename V>
__attribute__((always_inline)) inline void rounds(V (&x)[16]) noexcept {
#define QBUEM_CHACHA_QR(a, b, c, d)                                                                \
  a += b, d ^= a, d = (d << 16) | (d >> 16);                                                       \
  c += d, b ^= c, b = (b << 12) | (b >> 20);                                                       \
  a += b, d ^= a, d = (d << 8) | (d >> 24);                                                        \
  c += d, b ^= c, b = (b << 7) | (b >> 25)
  for (int i = 0; i < 10; ++i) {
    QBUEM_CHACHA_QR(x[0], x[4], x[8], x[12]);
    QBUEM_CHACHA_QR(x[1], x[5], x[9], x[13]);
    QBUEM_CHACHA_QR(x[2], x[6], x[10], x[14]);
    QBUEM_CHACHA_QR(x[3], x[7], x[11], x[15]);
    QBUEM_CHACHA_QR(x[0], x[5], x[10], x[15]);
    QBUEM_CHACHA_QR(x[1], x[6], x[11], x[12]);
    QBUEM_CHACHA_QR(x[2], x[7], x[8], x[13]);
    QBUEM_CHACHA_QR(x[3], x[4], x[9], x[14]);
  }
#undef QBUEM_CHACHA_QR
}

inline void block(const Input &in, uint8_t *out) noexcept {
  uint32_t x[16];
  std::memcpy(x, in.data(), sizeof(x));
  rounds(x);
  for (size_t i = 0; i < 16; ++i)
    store<std::endian::little>(out + i * 4, x[i] + in[i]);
}

#if defined(QBUEM_CRYPTO_ARM) || defined(QBUEM_CRYPTO_X86)
#  define QBUEM_CHACHA_WIDE 1

/** XORs @p N blocks at a time, one word of each block per vector. */
template <size_t N, typename V>
__attribute__((always_inline)) inline size_t xor_wide(Input &in, const uint8_t *src, uint8_t *dst,
                                                      size_t len) noexcept {
  constexpr size_t kLanes = N / 4; // groups of four 32-bit words in a vector
  size_t done = 0;
  for (; len - done >= N * 64; done += N * 64) {
    V x[16];
    V first[16];
    for (size_t i = 0; i < 16; ++i)
      first[i] = V{} + in[i];
    for (size_t i = 0; i < N; ++i)
      first[12][i] += static_cast<uint32_t>(i);
    std::memcpy(x, first, sizeof(x));
    rounds(x);
    for (size_t g = 0; g < 16; g += 4) {
      // Turn four vectors of one word each into rows of four words of one block.
      const V a = x[g] + first[g];
      const V b = x[g + 1] + first[g + 1];
      const V c = x[g + 2] + first[g + 2];
      const V d = x[g + 3] + first[g + 3];
      V row[4];
      if constexpr (N == 4) {
        const V ab0 = __builtin_shufflevector(a, b, 0, 4, 1, 5);
        const V ab1 = __builtin_shufflevector(a, b, 2, 6, 3, 7);
        const V cd0 = __builtin_shufflevector(c, d, 0, 4, 1, 5);
        const V cd1 = __builtin_shufflevector(c, d, 2, 6, 3, 7);
        row[0] = __builtin_shufflevector(ab0, cd0, 0, 1, 4, 5);
        row[1] = __builtin_shufflevector(ab0, cd0, 2, 3, 6, 7);
        row[2] = __builtin_shufflevector(ab1, cd1, 0, 1, 4, 5);
        row[3] = __builtin_shufflevector(ab1, cd1, 2, 3, 6, 7);
      } else {
        const V ab0 = __builtin_shufflevector(a, b, 0, 8, 1, 9, 4, 12, 5, 13);
        const V ab1 = __builtin_shufflevector(a, b, 2, 10, 3, 11, 6, 14, 7, 15);
        const V cd0 = __builtin_shufflevector(c, d, 0, 8, 1, 9, 4, 12, 5, 13);
        const V cd1 = __builtin_shufflevector(c, d, 2, 10, 3, 11, 6, 14, 7, 15);
        row[0] = __builtin_shufflevector(ab0, cd0, 0, 1, 8, 9, 4, 5, 12, 13);
        row[1] = __builtin_shufflevector(ab0, cd0, 2, 3, 10, 11, 6, 7, 14, 15);
        row[2] = __builtin_shufflevector(ab1, cd1, 0, 1, 8, 9, 4, 5, 12, 13);
        row[3] = __builtin_shufflevector(ab1, cd1, 2, 3, 10, 11, 6, 7, 14, 15);
      }
      using Quad = uint32_t __attribute__((vector_size(16)));
      for (size_t r = 0; r < 4; ++r) {
        Quad part[kLanes];
        std::memcpy(part, &row[r], sizeof(V));
        for (size_t l = 0; l < kLanes; ++l) {
          const size_t at = done + (l * 4 + r) * 64 + g * 4;
          Quad t;
          std::memcpy(&t, src + at, 16);
          t ^= part[l];
          std::memcpy(dst + at, &t, 16);
        }
      }
    }
    in[12] += static_cast<uint32_t>(N);
  }
  return done;
}

inline size_t xor_4(Input &in, const uint8_t *src, uint8_t *dst, size_t len) noexcept {
  using V = uint32_t __attribute__((vector_size(16)));
  return xor_wide<4, V>(in, src, dst, len);
}
#  if defined(QBUEM_CRYPTO_X86)
QBUEM_TARGET_AVX2 inline size_t xor_8(Input &in, const uint8_t *src, uint8_t *dst,
                                      size_t len) noexcept {
  using V = uint32_t __attribute__((vector_size(32)));
  return xor_wide<8, V>(in, src, dst, len);
}
#  else
inline size_t xor_8(Input &in, const uint8_t *src, uint8_t *dst, size_t len) noexcept {
  // Two registers for each: twice the work for units that would wait otherwise.
  using V = uint32_t __attribute__((vector_size(32)));
  return xor_wide<8, V>(in, src, dst, len);
}
#  endif
#endif

/** XORs the key stream from @p in on over @p len bytes. @p src may be @p dst. */
inline void xor_stream(Input in, const uint8_t *src, uint8_t *dst, size_t len) noexcept {
  size_t done = 0;
#if defined(QBUEM_CHACHA_WIDE)
#  if defined(QBUEM_CRYPTO_X86)
  if (len >= 512 && cpu().avx2)
#  else
  if (len >= 512)
#  endif
    done = xor_8(in, src, dst, len);
  if (len - done >= 256)
    done += xor_4(in, src + done, dst + done, len - done);
  if (len - done > 128) { // three or four blocks cost as much as one and a half
    std::array<uint8_t, 256> t{};
    std::memcpy(t.data(), src + done, len - done);
    (void)xor_4(in, t.data(), t.data(), t.size());
    std::memcpy(dst + done, t.data(), len - done);
    secure_zero(t);
    return;
  }
#endif
  while (done < len) {
    std::array<uint8_t, 64> ks;
    block(in, ks.data());
    ++in[12];
    const size_t n = std::min<size_t>(64, len - done);
    size_t i = 0;
    for (; i + 8 <= n; i += 8)
      store<std::endian::native>(dst + done + i,
                                 load<uint64_t, std::endian::native>(src + done + i) ^
                                     load<uint64_t, std::endian::native>(ks.data() + i));
    for (; i < n; ++i)
      dst[done + i] = src[done + i] ^ ks[i];
    done += n;
  }
}

} // namespace detail::chacha

/** @brief A ChaCha20 key stream that goes on from call to call. */
class ChaCha20 {
public:
  /** @param counter The number of the first block; 1 for the data of an AEAD. */
  ChaCha20(const ChaCha20Key &key, const ChaCha20Nonce &nonce, uint32_t counter = 0) noexcept
      : in_(detail::chacha::input(key.data(), nonce.data(), counter)) {}

  /** @brief Goes to the start of block @p counter. */
  void seek(uint32_t counter) noexcept {
    in_[12] = counter;
    used_ = 64;
  }

  /** @brief Encrypts or decrypts in place. */
  void xor_into(std::span<uint8_t> data) noexcept { xor_into(data, data); }

  /** @brief Encrypts or decrypts as many bytes as both spans have. */
  void xor_into(std::span<const uint8_t> src, std::span<uint8_t> dst) noexcept {
    const size_t len = std::min(src.size(), dst.size());
    size_t done = 0;
    while (done < len && used_ < 64) {
      dst[done] = src[done] ^ rest_[used_++];
      ++done;
    }
    const size_t whole = (len - done) / 64 * 64;
    if (whole != 0) {
      detail::chacha::xor_stream(in_, src.data() + done, dst.data() + done, whole);
      in_[12] += static_cast<uint32_t>(whole / 64);
      done += whole;
    }
    if (done < len) {
      detail::chacha::block(in_, rest_.data());
      ++in_[12];
      used_ = 0;
      while (done < len) {
        dst[done] = src[done] ^ rest_[used_++];
        ++done;
      }
    }
  }

  /** @brief The key stream of one block. Does not change the position. */
  [[nodiscard]] ChaCha20Block keystream_block(uint32_t counter) const noexcept {
    auto in = in_;
    in[12] = counter;
    ChaCha20Block out;
    detail::chacha::block(in, out.data());
    return out;
  }

  /** @brief Clears the key. The object is of no use after this. */
  void wipe() noexcept {
    secure_zero(in_);
    secure_zero(rest_);
  }

private:
  detail::chacha::Input in_;
  std::array<uint8_t, 64> rest_{};
  size_t used_ = 64;
};

/** @brief Encrypts or decrypts in place, from block @p counter on. */
inline void chacha20_xor(const ChaCha20Key &key, const ChaCha20Nonce &nonce, uint32_t counter,
                         std::span<uint8_t> data) noexcept {
  detail::chacha::xor_stream(detail::chacha::input(key.data(), nonce.data(), counter), data.data(),
                             data.data(), data.size());
}

/** @brief Encrypts or decrypts as many bytes as both spans have. */
inline void chacha20_xor(const ChaCha20Key &key, const ChaCha20Nonce &nonce, uint32_t counter,
                         std::span<const uint8_t> src, std::span<uint8_t> dst) noexcept {
  detail::chacha::xor_stream(detail::chacha::input(key.data(), nonce.data(), counter), src.data(),
                             dst.data(), std::min(src.size(), dst.size()));
}

} // namespace qbuem::crypto
