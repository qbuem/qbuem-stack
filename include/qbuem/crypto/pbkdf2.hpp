#pragma once

/**
 * @file qbuem/crypto/pbkdf2.hpp
 * @brief PBKDF2 with HMAC-SHA-256 and HMAC-SHA-512 (RFC 8018): keys from passwords.
 * @ingroup qbuem_crypto
 *
 * Slow on purpose, so that guessing is slow too. It keeps a thread busy for as long
 * as it takes: on a reactor thread, run it on an `OffloadPool`. To store passwords,
 * `password_hash()` in secretbox.hpp does the rest as well.
 *
 * Every iteration takes two blocks of the hash, not four: the states after the key
 * are computed once. An attacker does the same, so a slower version here would only
 * mean fewer iterations for the same time.
 */

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <span>
#include <string_view>
#include <type_traits>
#include <utility>

#include <qbuem/crypto/hmac.hpp>

namespace qbuem::crypto {

namespace detail::pbkdf2 {

inline void compress(sha256::State &st, const uint8_t *p) noexcept { sha256::compress(st, p, 1); }
inline void compress(sha512::State &st, const uint8_t *p) noexcept { sha512::compress(st, p, 1); }

template <HashContext H>
inline void derive(std::span<const uint8_t> password, std::span<const uint8_t> salt,
                   uint32_t iterations, std::span<uint8_t> out) noexcept {
  constexpr size_t dlen = H::kDigestSize;
  using Word = typename std::remove_cvref_t<decltype(std::declval<H>().state())>::value_type;
  HmacContext<H> mac{password};
  const auto inner = mac.inner_key().state();
  const auto outer = mac.outer_key().state();

  // The second block of both hashes: a digest, a one bit, zeros and the length.
  std::array<uint8_t, H::kBlockSize> block{};
  block[dlen] = 0x80;
  store<std::endian::big>(block.data() + block.size() - 8,
                          static_cast<uint64_t>((H::kBlockSize + dlen) * 8));

  uint32_t counter = 1;
  for (size_t at = 0; at < out.size(); at += dlen, ++counter) {
    mac.reset();
    mac.update(salt);
    std::array<uint8_t, 4> be;
    store<std::endian::big>(be.data(), counter);
    mac.update(be);
    typename H::DigestType u = mac.finalize();
    std::array<uint64_t, dlen / 8> sum;
    std::memcpy(sum.data(), u.data(), dlen);
    std::memcpy(block.data(), u.data(), dlen);
    for (uint32_t i = 1; i < iterations; ++i) {
      for (const auto *key : {&inner, &outer}) {
        auto st = *key;
        compress(st, block.data());
        for (size_t w = 0; w < st.size(); ++w)
          store<std::endian::big>(block.data() + w * sizeof(Word), st[w]);
      }
      std::array<uint64_t, dlen / 8> x;
      std::memcpy(x.data(), block.data(), dlen);
      for (size_t w = 0; w < x.size(); ++w)
        sum[w] ^= x[w];
    }
    std::memcpy(out.data() + at, sum.data(), std::min(dlen, out.size() - at));
    secure_zero(sum);
    secure_zero(u);
  }
  secure_zero(block);
  mac.wipe();
}

} // namespace detail::pbkdf2

/**
 * @brief Fills @p out from a password with HMAC-SHA-256.
 * @param iterations At least 1 (0 counts as 1); see `kPasswordHashIterations`.
 */
inline void pbkdf2_hmac_sha256(std::span<const uint8_t> password, std::span<const uint8_t> salt,
                               uint32_t iterations, std::span<uint8_t> out) noexcept {
  detail::pbkdf2::derive<Sha256Context>(password, salt, iterations, out);
}
/// The same for texts.
inline void pbkdf2_hmac_sha256(std::string_view password, std::string_view salt,
                               uint32_t iterations, std::span<uint8_t> out) noexcept {
  pbkdf2_hmac_sha256(detail::bytes(password), detail::bytes(salt), iterations, out);
}

/** @brief A key of @p N bytes. */
template <size_t N>
[[nodiscard]] inline std::array<uint8_t, N> pbkdf2_hmac_sha256(std::span<const uint8_t> password,
                                                               std::span<const uint8_t> salt,
                                                               uint32_t iterations) noexcept {
  std::array<uint8_t, N> out{};
  pbkdf2_hmac_sha256(password, salt, iterations, std::span<uint8_t>(out));
  return out;
}
/// The same for texts.
template <size_t N>
[[nodiscard]] inline std::array<uint8_t, N>
pbkdf2_hmac_sha256(std::string_view password, std::string_view salt, uint32_t iterations) noexcept {
  return pbkdf2_hmac_sha256<N>(detail::bytes(password), detail::bytes(salt), iterations);
}

/** @brief Fills @p out from a password with HMAC-SHA-512. */
inline void pbkdf2_hmac_sha512(std::span<const uint8_t> password, std::span<const uint8_t> salt,
                               uint32_t iterations, std::span<uint8_t> out) noexcept {
  detail::pbkdf2::derive<Sha512Context>(password, salt, iterations, out);
}
/// The same for texts.
inline void pbkdf2_hmac_sha512(std::string_view password, std::string_view salt,
                               uint32_t iterations, std::span<uint8_t> out) noexcept {
  pbkdf2_hmac_sha512(detail::bytes(password), detail::bytes(salt), iterations, out);
}
/// A key of @p N bytes, with HMAC-SHA-512.
template <size_t N>
[[nodiscard]] inline std::array<uint8_t, N> pbkdf2_hmac_sha512(std::span<const uint8_t> password,
                                                               std::span<const uint8_t> salt,
                                                               uint32_t iterations) noexcept {
  std::array<uint8_t, N> out{};
  pbkdf2_hmac_sha512(password, salt, iterations, std::span<uint8_t>(out));
  return out;
}
/// The same for texts.
template <size_t N>
[[nodiscard]] inline std::array<uint8_t, N>
pbkdf2_hmac_sha512(std::string_view password, std::string_view salt, uint32_t iterations) noexcept {
  return pbkdf2_hmac_sha512<N>(detail::bytes(password), detail::bytes(salt), iterations);
}

} // namespace qbuem::crypto
