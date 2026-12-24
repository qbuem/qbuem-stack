#pragma once

/**
 * @file qbuem/crypto/rsa.hpp
 * @brief Checks RSA signatures: RSASSA-PKCS1-v1.5 with SHA-256 (RFC 8017), the
 *        RS256 of JSON Web Tokens.
 * @ingroup qbuem_crypto
 *
 * Only with public keys: there is no signing here and nothing to keep secret, so the
 * time may depend on the numbers. Keep an `RsaPublicKey` when there are several
 * signatures of the same key; it holds what would be computed again for each.
 *
 * @code
 * auto key = RsaPublicKey::create(modulus, exponent);
 * if (!key) return key.error();
 * bool ok = key->verify_sha256(message, signature);
 * @endcode
 */

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <cstring>
#include <span>
#include <vector>

#include <qbuem/crypto/detail.hpp>
#include <qbuem/crypto/sha256.hpp>

namespace qbuem::crypto {

/** @brief An RSA public key. Immutable: many threads may use it at once. */
class RsaPublicKey {
public:
  static constexpr size_t kMinBits = 1024; ///< Less has been factored, or could be.
  static constexpr size_t kMaxBits = 8192; ///< More only costs time.

  /**
   * @param modulus  The number n, most significant byte first.
   * @param exponent The number e, likewise; nearly always 65537.
   * @returns `errc::invalid_argument` if this cannot be a key: n is even or has fewer
   *          than 1024 or more than 8192 bits, or e is even, 1, or 2^32 or more.
   */
  [[nodiscard]] static Result<RsaPublicKey> create(std::span<const uint8_t> modulus,
                                                   std::span<const uint8_t> exponent) {
    const auto strip = [](std::span<const uint8_t> s) {
      while (!s.empty() && s.front() == 0)
        s = s.subspan(1);
      return s;
    };
    modulus = strip(modulus);
    exponent = strip(exponent);
    if (modulus.empty() || exponent.empty() || exponent.size() > 4)
      return detail::fail(std::errc::invalid_argument);
    RsaPublicKey k;
    k.bytes_ = modulus.size();
    k.bits_ = modulus.size() * 8 - static_cast<size_t>(std::countl_zero(modulus.front()));
    for (uint8_t b : exponent)
      k.e_ = k.e_ << 8 | b;
    if (k.bits_ < kMinBits || k.bits_ > kMaxBits || (modulus.back() & 1) == 0 || (k.e_ & 1) == 0 ||
        k.e_ == 1)
      return detail::fail(std::errc::invalid_argument);
    k.n_.resize((k.bytes_ + 7) / 8);
    read(modulus, k.n_.data(), k.n_.size());
    k.prepare();
    return k;
  }

  /** @brief The length of the key in bits. */
  [[nodiscard]] size_t bits() const noexcept { return bits_; }

  /** @brief Whether @p signature is one of this key over @p message. */
  [[nodiscard]] bool verify_sha256(std::span<const uint8_t> message,
                                   std::span<const uint8_t> signature) const noexcept {
    if (signature.size() != bytes_)
      return false;
    const size_t k = n_.size();
    Words s{};
    read(signature, s.data(), k);
    if (!less(s.data(), n_.data(), k))
      return false;

    // s^e mod n, with every number times R = 2^(64k).
    Words x;
    Words base;
    mul(base.data(), s.data(), rr_.data());
    std::copy_n(base.data(), k, x.data());
    for (int bit = static_cast<int>(std::bit_width(e_)) - 2; bit > 0; --bit) {
      mul(x.data(), x.data(), x.data());
      if ((e_ >> bit & 1) != 0)
        mul(x.data(), x.data(), base.data());
    }
    // The last factor without R takes R out of the result. e is odd.
    mul(x.data(), x.data(), x.data());
    mul(x.data(), x.data(), s.data());

    // What has to come out: 00 01 FF ... FF 00, the name of the hash, and the hash.
    static constexpr std::array<uint8_t, 20> kPrefix = {0x00, 0x30, 0x31, 0x30, 0x0d, 0x06, 0x09,
                                                        0x60, 0x86, 0x48, 0x01, 0x65, 0x03, 0x04,
                                                        0x02, 0x01, 0x05, 0x00, 0x04, 0x20};
    std::array<uint8_t, kMaxBits / 8> want;
    std::array<uint8_t, kMaxBits / 8> got;
    const Sha256Digest h = sha256(message);
    const size_t tail = kPrefix.size() + h.size();
    want[0] = 0;
    want[1] = 1;
    std::memset(want.data() + 2, 0xFF, bytes_ - 2 - tail);
    std::memcpy(want.data() + bytes_ - tail, kPrefix.data(), kPrefix.size());
    std::memcpy(want.data() + bytes_ - h.size(), h.data(), h.size());
    for (size_t i = 0; i < bytes_; ++i)
      got[bytes_ - 1 - i] = static_cast<uint8_t>(x[i / 8] >> (i % 8 * 8));
    return std::memcmp(want.data(), got.data(), bytes_) == 0;
  }

private:
  using Words = std::array<uint64_t, kMaxBits / 64>;
  __extension__ using u128 = unsigned __int128;

  RsaPublicKey() = default;

  /** Numbers are kept with the least significant word first. */
  static void read(std::span<const uint8_t> be, uint64_t *out, size_t words) noexcept {
    std::fill_n(out, words, uint64_t{0});
    for (size_t i = 0; i < be.size(); ++i)
      out[i / 8] |= static_cast<uint64_t>(be[be.size() - 1 - i]) << (i % 8 * 8);
  }

  [[nodiscard]] static bool less(const uint64_t *a, const uint64_t *b, size_t k) noexcept {
    while (k-- != 0)
      if (a[k] != b[k])
        return a[k] < b[k];
    return false;
  }

  static void subtract(uint64_t *a, const uint64_t *b, size_t k) noexcept {
    uint64_t borrow = 0;
    for (size_t i = 0; i < k; ++i) {
      const u128 d = static_cast<u128>(a[i]) - b[i] - borrow;
      a[i] = static_cast<uint64_t>(d);
      borrow = static_cast<uint64_t>(d >> 64) & 1;
    }
  }

  /** Montgomery multiplication: out = a * b / R mod n. @p out may be @p a or @p b. */
  void mul(uint64_t *out, const uint64_t *a, const uint64_t *b) const noexcept {
    const size_t k = n_.size();
    const uint64_t *n = n_.data();
    std::array<uint64_t, kMaxBits / 64 + 1> t;
    std::fill_n(t.data(), k + 1, uint64_t{0});
    for (size_t i = 0; i < k; ++i) {
      const uint64_t ai = a[i];
      u128 x = static_cast<u128>(ai) * b[0] + t[0];
      const uint64_t m = static_cast<uint64_t>(x) * inverse_;
      u128 y = static_cast<u128>(m) * n[0] + static_cast<uint64_t>(x);
      for (size_t j = 1; j < k; ++j) {
        x = static_cast<u128>(ai) * b[j] + t[j] + static_cast<uint64_t>(x >> 64);
        y = static_cast<u128>(m) * n[j] + static_cast<uint64_t>(x) + static_cast<uint64_t>(y >> 64);
        t[j - 1] = static_cast<uint64_t>(y);
      }
      const u128 top = static_cast<u128>(t[k]) + static_cast<uint64_t>(x >> 64) +
                       static_cast<uint64_t>(y >> 64);
      t[k - 1] = static_cast<uint64_t>(top);
      t[k] = static_cast<uint64_t>(top >> 64);
    }
    if (t[k] != 0 || !less(t.data(), n, k))
      subtract(t.data(), n, k);
    std::copy_n(t.data(), k, out);
  }

  void twice(uint64_t *a) const noexcept {
    const size_t k = n_.size();
    uint64_t carry = 0;
    for (size_t i = 0; i < k; ++i) {
      const uint64_t next = a[i] >> 63;
      a[i] = a[i] << 1 | carry;
      carry = next;
    }
    if (carry != 0 || !less(a, n_.data(), k))
      subtract(a, n_.data(), k);
  }

  void prepare() {
    // -1 / n mod 2^64; each step doubles the number of right bits.
    uint64_t inv = n_[0];
    for (int i = 0; i < 5; ++i)
      inv *= 2 - n_[0] * inv;
    inverse_ = uint64_t{0} - inv;

    // From the highest power of 2 below n to 2R mod n, which stands for 2.
    const size_t r_bits = n_.size() * 64;
    rr_.assign(n_.size(), 0);
    rr_[(bits_ - 1) / 64] = uint64_t{1} << ((bits_ - 1) % 64);
    for (size_t i = bits_ - 1; i < r_bits + 1; ++i)
      twice(rr_.data());
    // Then 2^(64k) by squaring, which stands for R: that is R * R.
    for (int bit = static_cast<int>(std::bit_width(r_bits)) - 2; bit >= 0; --bit) {
      mul(rr_.data(), rr_.data(), rr_.data());
      if ((r_bits >> bit & 1) != 0)
        twice(rr_.data());
    }
  }

  std::vector<uint64_t> n_;
  std::vector<uint64_t> rr_; // R * R mod n
  uint64_t inverse_ = 0;
  uint64_t e_ = 0;
  size_t bits_ = 0;
  size_t bytes_ = 0;
};

/**
 * @brief Whether @p signature is one of the key (@p modulus, @p exponent) over
 *        @p message. False as well if the key cannot be one, see `RsaPublicKey`.
 */
[[nodiscard]] inline bool rsa_pkcs1_v15_sha256_verify(std::span<const uint8_t> modulus,
                                                      std::span<const uint8_t> exponent,
                                                      std::span<const uint8_t> message,
                                                      std::span<const uint8_t> signature) {
  const auto key = RsaPublicKey::create(modulus, exponent);
  return key && key->verify_sha256(message, signature);
}

} // namespace qbuem::crypto
