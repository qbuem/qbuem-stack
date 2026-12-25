#pragma once

/**
 * @file qbuem/buf/simd_erasure.hpp
 * @brief Reed-Solomon: k pieces of data and m more, of which any m may be lost.
 * @defgroup qbuem_simd_erasure Erasure Coding
 * @ingroup qbuem_buf
 *
 * @code
 * ErasureCoder coder(10, 4);
 * std::vector<std::span<std::byte>> shards = ...;   // 10 with data, 4 to be filled, all equally long
 * if (auto r = coder.encode(shards); !r) return r;
 * // ... later, some are gone:
 * auto r = coder.reconstruct(shards, present);      // restores all of them, or says it cannot
 * @endcode
 *
 * It restores what is known to be missing. It does not notice that a piece is wrong: keep a checksum
 * with each.
 *
 * The added pieces are computed with a Cauchy matrix over GF(2^8) with the polynomial 0x11d. Other
 * libraries may use another matrix, so their pieces do not go together with these.
 * @{
 */

#include <qbuem/common.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <stdexcept>
#include <system_error>
#include <utility>
#include <vector>

#if defined(__x86_64__)
#include <immintrin.h>
#elif defined(__aarch64__)
#include <arm_neon.h>
#endif

namespace qbuem {

/** @brief Arithmetic with bytes in which every number but 0 has an inverse. Addition is XOR. */
namespace gf256 {

/// The product in this field.
[[nodiscard]] constexpr uint8_t mul(uint8_t a, uint8_t b) noexcept {
  unsigned r = 0;
  for (unsigned x = a; b != 0; b >>= 1U, x = (x << 1U) ^ ((x & 0x80U) != 0 ? 0x11DU : 0U))
    if ((b & 1U) != 0) r ^= x;
  return static_cast<uint8_t>(r);
}

/// Powers of 2, twice over, and their logarithms.
inline constexpr auto kExp = [] {
  std::array<uint8_t, 510> t{};
  uint8_t x = 1;
  for (size_t i = 0; i < 255; ++i, x = mul(x, 2)) t[i] = t[i + 255] = x;
  return t;
}();
/// The logarithm of each number but 0, see kExp.
inline constexpr auto kLog = [] {
  std::array<uint8_t, 256> t{};
  for (size_t i = 0; i < 255; ++i) t[kExp[i]] = static_cast<uint8_t>(i);
  return t;
}();

/// The same as mul(), with tables.
[[nodiscard]] constexpr uint8_t fast_mul(uint8_t a, uint8_t b) noexcept {
  return a == 0 || b == 0 ? uint8_t{0} : kExp[size_t{kLog[a]} + kLog[b]];
}
/// 0 for 0.
[[nodiscard]] constexpr uint8_t inv(uint8_t a) noexcept { return a == 0 ? uint8_t{0} : kExp[size_t{255} - kLog[a]]; }

} // namespace gf256

namespace detail {

/// The products of a number with 0x00..0x0F and with 0x00..0xF0: any product is the XOR of two of them.
struct GfTable {
  alignas(16) std::array<uint8_t, 16> low{};
  alignas(16) std::array<uint8_t, 16> high{};

  explicit constexpr GfTable(uint8_t c = 0) noexcept {
    for (unsigned i = 0; i < 16; ++i) {
      low[i] = gf256::fast_mul(c, static_cast<uint8_t>(i));
      high[i] = gf256::fast_mul(c, static_cast<uint8_t>(i << 4U));
    }
  }
};

// Each of these makes out[i] the sum of table[c] times from[c][i], a block at a time, so that a block of `out` is
// written once and never read. They return how far they came.
#if defined(__x86_64__)
[[gnu::target("avx2")]] inline size_t gf_sum_avx2(const GfTable *tables, const uint8_t *const *from, size_t count, uint8_t *out,
                                                  size_t n) noexcept {
  const __m256i nibble = _mm256_set1_epi8(0x0F);
  size_t i = 0;
  for (; i + 64 <= n; i += 64) {
    __m256i a = _mm256_setzero_si256();
    __m256i b = a;
    for (size_t c = 0; c < count; ++c) {
      const __m256i low = _mm256_broadcastsi128_si256(_mm_load_si128(reinterpret_cast<const __m128i *>(tables[c].low.data())));
      const __m256i high = _mm256_broadcastsi128_si256(_mm_load_si128(reinterpret_cast<const __m128i *>(tables[c].high.data())));
      const __m256i x = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(from[c] + i));
      const __m256i y = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(from[c] + i + 32));
      a = _mm256_xor_si256(a, _mm256_shuffle_epi8(low, _mm256_and_si256(x, nibble)));
      b = _mm256_xor_si256(b, _mm256_shuffle_epi8(low, _mm256_and_si256(y, nibble)));
      a = _mm256_xor_si256(a, _mm256_shuffle_epi8(high, _mm256_and_si256(_mm256_srli_epi16(x, 4), nibble)));
      b = _mm256_xor_si256(b, _mm256_shuffle_epi8(high, _mm256_and_si256(_mm256_srli_epi16(y, 4), nibble)));
    }
    _mm256_storeu_si256(reinterpret_cast<__m256i *>(out + i), a);
    _mm256_storeu_si256(reinterpret_cast<__m256i *>(out + i + 32), b);
  }
  return i;
}
#elif defined(__aarch64__)
inline size_t gf_sum_neon(const GfTable *tables, const uint8_t *const *from, size_t count, uint8_t *out, size_t n) noexcept {
  const uint8x16_t nibble = vdupq_n_u8(0x0F);
  size_t i = 0;
  for (; i + 64 <= n; i += 64) {
    uint8x16_t s0 = vdupq_n_u8(0);
    uint8x16_t s1 = s0;
    uint8x16_t s2 = s0;
    uint8x16_t s3 = s0;
    for (size_t c = 0; c < count; ++c) {
      const uint8x16_t low = vld1q_u8(tables[c].low.data());
      const uint8x16_t high = vld1q_u8(tables[c].high.data());
      const auto add = [&](uint8x16_t s, uint8x16_t x) {
        return veorq_u8(s, veorq_u8(vqtbl1q_u8(low, vandq_u8(x, nibble)), vqtbl1q_u8(high, vshrq_n_u8(x, 4))));
      };
      const uint8_t *in = from[c] + i;
      s0 = add(s0, vld1q_u8(in));
      s1 = add(s1, vld1q_u8(in + 16));
      s2 = add(s2, vld1q_u8(in + 32));
      s3 = add(s3, vld1q_u8(in + 48));
    }
    vst1q_u8(out + i, s0);
    vst1q_u8(out + i + 16, s1);
    vst1q_u8(out + i + 32, s2);
    vst1q_u8(out + i + 48, s3);
  }
  return i;
}
#endif

inline void gf_sum(const GfTable *tables, const uint8_t *const *from, size_t count, uint8_t *out, size_t n) noexcept {
  size_t i = 0;
#if defined(__x86_64__)
  static const bool avx2 = static_cast<bool>(__builtin_cpu_supports("avx2"));
  if (avx2) i = gf_sum_avx2(tables, from, count, out, n);
#elif defined(__aarch64__)
  i = gf_sum_neon(tables, from, count, out, n);
#endif
  for (; i < n; ++i) {
    uint8_t sum = 0;
    for (size_t c = 0; c < count; ++c) {
      const uint8_t x = from[c][i];
      sum = static_cast<uint8_t>(sum ^ tables[c].low[x & 15U] ^ tables[c].high[x >> 4U]);
    }
    out[i] = sum;
  }
}

} // namespace detail

/// Adds pieces to data so that any `k` of them are enough to get it back. See the top of this file.
class ErasureCoder {
public:
  /**
   * @param k Pieces of data, at least 1.
   * @param m Pieces to add. Together at most 256.
   * @throws std::invalid_argument
   */
  ErasureCoder(int k, int m) : k_(k), m_(m) {
    if (k < 1 || m < 0 || k > 256 || m > 256 - k) throw std::invalid_argument("ErasureCoder: k and m");
    parity_.reserve(at(m, 0));
    for (int row = 0; row < m; ++row)
      for (int col = 0; col < k; ++col) parity_.emplace_back(coefficient(k + row, col));
    for (int i = 0; i < n(); ++i) (i < k ? data_shards_ : parity_shards_).push_back(i);
  }

  /// Pieces of data.
  [[nodiscard]] int k() const noexcept { return k_; }
  /// Pieces that are added.
  [[nodiscard]] int m() const noexcept { return m_; }
  /// Both together.
  [[nodiscard]] int n() const noexcept { return k_ + m_; }

  /**
   * @brief Fill the last m of the shards from the first k.
   * @returns `errc::invalid_argument` unless there are k + m of them, equally long.
   */
  [[nodiscard]] Result<void> encode(std::span<const std::span<std::byte>> shards) const {
    if (!fits(shards)) return std::unexpected(std::make_error_code(std::errc::invalid_argument));
    combine(shards, data_shards_, parity_shards_, parity_);
    return {};
  }

  /**
   * @brief Compute the shards that are missing, of data and added ones alike.
   * @param shards All k + m, equally long. The missing ones are written to.
   * @param present Which of them have their content.
   * @returns `errc::io_error` if fewer than k are present, `errc::invalid_argument` as for `encode()`.
   */
  [[nodiscard]] Result<void> reconstruct(std::span<const std::span<std::byte>> shards, std::span<const bool> present) const {
    if (!fits(shards) || present.size() != shards.size())
      return std::unexpected(std::make_error_code(std::errc::invalid_argument));
    const auto k = static_cast<size_t>(k_);
    std::vector<int> from;
    std::vector<int> to;
    for (int i = 0; i < n(); ++i) {
      if (!present[static_cast<size_t>(i)]) to.push_back(i);
      else if (from.size() < k) from.push_back(i);
    }
    if (from.size() < k) return std::unexpected(std::make_error_code(std::errc::io_error));
    if (to.empty()) return {};

    // The rows of the matrix that belong to `from`, inverted, give the data from those shards.
    std::vector<uint8_t> a(k * k);
    std::vector<uint8_t> data(k * k);
    for (size_t r = 0; r < k; ++r) {
      data[r * k + r] = 1;
      for (size_t c = 0; c < k; ++c) a[r * k + c] = coefficient(from[r], static_cast<int>(c));
    }
    invert(a, data, k);

    std::vector<detail::GfTable> rows;
    rows.reserve(to.size() * k);
    for (const int shard : to)
      for (size_t c = 0; c < k; ++c) {
        uint8_t sum = 0;
        for (size_t j = 0; j < k; ++j) sum ^= gf256::fast_mul(coefficient(shard, static_cast<int>(j)), data[j * k + c]);
        rows.emplace_back(sum);
      }
    combine(shards, from, to, rows);
    return {};
  }

private:
  [[nodiscard]] size_t at(int row, int col) const noexcept {
    return static_cast<size_t>(row) * static_cast<size_t>(k_) + static_cast<size_t>(col);
  }

  /// Shard `row` is the sum of these times the data. For the added ones 1 / (row + col): every square
  /// part of such a matrix has an inverse, which is what makes any k shards enough.
  [[nodiscard]] uint8_t coefficient(int row, int col) const noexcept {
    if (row < k_) return row == col ? 1 : 0;
    return gf256::inv(static_cast<uint8_t>(row ^ col));
  }

  [[nodiscard]] bool fits(std::span<const std::span<std::byte>> shards) const noexcept {
    return shards.size() == static_cast<size_t>(n()) &&
           std::ranges::all_of(shards, [&](const auto &s) { return s.size() == shards[0].size(); });
  }

  /// In parts that stay in the first cache.
  static void combine(std::span<const std::span<std::byte>> shards, const std::vector<int> &from, const std::vector<int> &to,
                      const std::vector<detail::GfTable> &rows) noexcept {
    constexpr size_t kPart = 4096;
    const size_t size = shards[0].size();
    std::array<const uint8_t *, 256> in; // NOLINT(cppcoreguidelines-pro-type-member-init)
    for (size_t begin = 0; begin < size; begin += kPart) {
      for (size_t c = 0; c < from.size(); ++c)
        in[c] = reinterpret_cast<const uint8_t *>(shards[static_cast<size_t>(from[c])].data() + begin);
      for (size_t r = 0; r < to.size(); ++r)
        detail::gf_sum(rows.data() + r * from.size(), in.data(), from.size(),
                       reinterpret_cast<uint8_t *>(shards[static_cast<size_t>(to[r])].data() + begin), std::min(kPart, size - begin));
    }
  }

  /// Gauss-Jordan. `a` has an inverse, and `out` is the identity at first.
  static void invert(std::vector<uint8_t> &a, std::vector<uint8_t> &out, size_t n) noexcept {
    for (size_t col = 0; col < n; ++col) {
      size_t pivot = col;
      while (pivot + 1 < n && a[pivot * n + col] == 0) ++pivot;
      const uint8_t scale = gf256::inv(a[pivot * n + col]);
      for (size_t c = 0; c < n; ++c) {
        std::swap(a[col * n + c], a[pivot * n + c]);
        std::swap(out[col * n + c], out[pivot * n + c]);
        a[col * n + c] = gf256::fast_mul(a[col * n + c], scale);
        out[col * n + c] = gf256::fast_mul(out[col * n + c], scale);
      }
      for (size_t row = 0; row < n; ++row) {
        const uint8_t factor = a[row * n + col];
        if (row == col || factor == 0) continue;
        for (size_t c = 0; c < n; ++c) {
          a[row * n + c] ^= gf256::fast_mul(factor, a[col * n + c]);
          out[row * n + c] ^= gf256::fast_mul(factor, out[col * n + c]);
        }
      }
    }
  }

  int k_;
  int m_;
  std::vector<detail::GfTable> parity_;
  std::vector<int> data_shards_; ///< 0 to k - 1
  std::vector<int> parity_shards_;
};

} // namespace qbuem

/** @} */
