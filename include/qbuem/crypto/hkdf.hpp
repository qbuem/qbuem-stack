#pragma once

/**
 * @file qbuem/crypto/hkdf.hpp
 * @brief HKDF with SHA-256 and SHA-512 (RFC 5869): keys from other key material.
 * @ingroup qbuem_crypto
 *
 * For input with enough entropy, such as a shared secret. A password has not: use
 * PBKDF2 for that. The output is at most 255 digests long; more is an error.
 *
 * @code
 * auto enc = hkdf_sha256<32>(secret, salt, "encryption");
 * auto mac = hkdf_sha256<32>(secret, salt, "authentication");
 * @endcode
 */

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <span>
#include <string_view>

#include <qbuem/crypto/hmac.hpp>

namespace qbuem::crypto {

namespace detail::hkdf {

template <HashContext H>
[[nodiscard]] inline typename H::DigestType extract(std::span<const uint8_t> salt,
                                                    std::span<const uint8_t> ikm) noexcept {
  // No salt means as many zeros as the digest has, which HMAC adds by itself.
  HmacContext<H> mac{salt};
  mac.update(ikm);
  return mac.finalize();
}

template <HashContext H>
[[nodiscard]] inline Result<void> expand(std::span<const uint8_t> prk,
                                         std::span<const uint8_t> info,
                                         std::span<uint8_t> out) noexcept {
  if (out.size() > 255 * H::kDigestSize)
    return fail(std::errc::invalid_argument);
  HmacContext<H> mac{prk};
  typename H::DigestType t{};
  uint8_t counter = 1;
  for (size_t at = 0; at < out.size(); at += t.size(), ++counter) {
    mac.reset();
    if (at != 0)
      mac.update(t);
    mac.update(info);
    mac.update(std::span<const uint8_t>(&counter, 1));
    t = mac.finalize();
    std::memcpy(out.data() + at, t.data(), std::min(t.size(), out.size() - at));
  }
  secure_zero(t);
  mac.wipe();
  return {};
}

template <HashContext H>
[[nodiscard]] inline Result<void>
derive(std::span<const uint8_t> ikm, std::span<const uint8_t> salt, std::span<const uint8_t> info,
       std::span<uint8_t> out) noexcept {
  auto prk = extract<H>(salt, ikm);
  auto r = expand<H>(prk, info, out);
  secure_zero(prk);
  return r;
}

} // namespace detail::hkdf

/** @brief The first step: a pseudorandom key from @p ikm. */
[[nodiscard]] inline Sha256Digest hkdf_extract_sha256(std::span<const uint8_t> salt,
                                                      std::span<const uint8_t> ikm) noexcept {
  return detail::hkdf::extract<Sha256Context>(salt, ikm);
}
/// The same with SHA-512.
[[nodiscard]] inline Sha512Digest hkdf_extract_sha512(std::span<const uint8_t> salt,
                                                      std::span<const uint8_t> ikm) noexcept {
  return detail::hkdf::extract<Sha512Context>(salt, ikm);
}

/** @brief The second step: fills @p out. `errc::invalid_argument` if it is too long. */
[[nodiscard]] inline Result<void> hkdf_expand_sha256(const Sha256Digest &prk,
                                                     std::span<const uint8_t> info,
                                                     std::span<uint8_t> out) noexcept {
  return detail::hkdf::expand<Sha256Context>(prk, info, out);
}
/// The same with SHA-512.
[[nodiscard]] inline Result<void> hkdf_expand_sha512(const Sha512Digest &prk,
                                                     std::span<const uint8_t> info,
                                                     std::span<uint8_t> out) noexcept {
  return detail::hkdf::expand<Sha512Context>(prk, info, out);
}

/** @brief Both steps: fills @p out. `errc::invalid_argument` if it is too long. */
[[nodiscard]] inline Result<void> hkdf_sha256(std::span<const uint8_t> ikm,
                                              std::span<const uint8_t> salt,
                                              std::span<const uint8_t> info,
                                              std::span<uint8_t> out) noexcept {
  return detail::hkdf::derive<Sha256Context>(ikm, salt, info, out);
}
/// The same for texts.
[[nodiscard]] inline Result<void> hkdf_sha256(std::string_view ikm, std::string_view salt,
                                              std::string_view info,
                                              std::span<uint8_t> out) noexcept {
  return hkdf_sha256(detail::bytes(ikm), detail::bytes(salt), detail::bytes(info), out);
}
/// The same with SHA-512.
[[nodiscard]] inline Result<void> hkdf_sha512(std::span<const uint8_t> ikm,
                                              std::span<const uint8_t> salt,
                                              std::span<const uint8_t> info,
                                              std::span<uint8_t> out) noexcept {
  return detail::hkdf::derive<Sha512Context>(ikm, salt, info, out);
}

/** @brief Both steps, for a key of @p N bytes. */
template <size_t N>
  requires(N <= 255 * Sha256Context::kDigestSize)
[[nodiscard]] inline std::array<uint8_t, N> hkdf_sha256(std::span<const uint8_t> ikm,
                                                        std::span<const uint8_t> salt,
                                                        std::span<const uint8_t> info) noexcept {
  std::array<uint8_t, N> out{};
  (void)hkdf_sha256(ikm, salt, info, std::span<uint8_t>(out));
  return out;
}
/// The same for texts.
template <size_t N>
  requires(N <= 255 * Sha256Context::kDigestSize)
[[nodiscard]] inline std::array<uint8_t, N>
hkdf_sha256(std::string_view ikm, std::string_view salt, std::string_view info) noexcept {
  return hkdf_sha256<N>(detail::bytes(ikm), detail::bytes(salt), detail::bytes(info));
}
/// The same with SHA-512.
template <size_t N>
  requires(N <= 255 * Sha512Context::kDigestSize)
[[nodiscard]] inline std::array<uint8_t, N> hkdf_sha512(std::span<const uint8_t> ikm,
                                                        std::span<const uint8_t> salt,
                                                        std::span<const uint8_t> info) noexcept {
  std::array<uint8_t, N> out{};
  (void)hkdf_sha512(ikm, salt, info, std::span<uint8_t>(out));
  return out;
}

} // namespace qbuem::crypto
