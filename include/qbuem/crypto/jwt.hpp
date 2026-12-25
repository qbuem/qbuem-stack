#pragma once

/**
 * @file qbuem/crypto/jwt.hpp
 * @brief Signs and checks JSON Web Tokens with HS256 (RFC 7515, RFC 7519).
 * @ingroup qbuem_crypto
 *
 * This checks who wrote a token, not whether it is still valid: `exp`, `aud` and the
 * rest are in the payload. `Hs256JwtVerifier` in qbuem/middleware/jwt_verifier.hpp
 * checks those as well.
 *
 * @code
 * std::string token = encode_jwt_hs256(R"({"sub":"u1","exp":1999999999})", key);
 * Result<std::string> payload = verify_jwt_hs256(token, key);
 * @endcode
 *
 * The key should have at least 32 random bytes (RFC 7518 §3.2): whoever has a token can
 * try out short ones.
 */

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>

#include <qbuem/core/json_object.hpp>
#include <qbuem/crypto/base64.hpp>
#include <qbuem/crypto/hmac.hpp>

namespace qbuem::crypto {

/** @brief The parts of a token, still in Base64url. They point into it. */
struct JwtParts {
  /// The first part, still in Base64url.
  std::string_view header;
  /// The second part, still in Base64url.
  std::string_view payload;
  /// The third part, still in Base64url.
  std::string_view signature;
  std::string_view signing_input; ///< `header.payload`, what the signature is for
};

/** @brief Splits a token at its dots. Nothing if there are not exactly two. */
[[nodiscard]] inline std::optional<JwtParts> split_jwt(std::string_view token) noexcept {
  const size_t a = token.find('.');
  if (a == std::string_view::npos)
    return std::nullopt;
  const size_t b = token.find('.', a + 1);
  if (b == std::string_view::npos || token.find('.', b + 1) != std::string_view::npos)
    return std::nullopt;
  return JwtParts{token.substr(0, a), token.substr(a + 1, b - a - 1), token.substr(b + 1),
                  token.substr(0, b)};
}

namespace detail {
/// What the text decodes to as a string_view for @p use, or nullopt. Memory is taken only for long ones.
template <typename Use>
auto with_base64url(std::string_view text, Use use) -> decltype(use(std::string_view{})) {
  std::array<uint8_t, 1024> small; // NOLINT(cppcoreguidelines-pro-type-member-init)
  if (text.size() <= base64_encoded_size_nopad(small.size())) {
    const auto n = base64url_decode(text, small);
    if (!n) return std::nullopt;
    return use(std::string_view(reinterpret_cast<const char *>(small.data()), *n));
  }
  const auto large = base64url_decode(text);
  if (!large) return std::nullopt;
  return use(std::string_view(*large));
}
} // namespace detail

/** @brief What the header of a token says. */
struct JwtHeader {
  /// How it was signed, such as "HS256".
  std::string alg;
  std::string kid; ///< Empty if there is none.
};

/**
 * @brief Reads the header of a token.
 * @returns Nothing if it is not a JSON object with the name of an algorithm, has one of the
 *          names twice, or has `crit`, which names things that one must understand (none here).
 */
[[nodiscard]] inline std::optional<JwtHeader> read_jwt_header(std::string_view encoded) {
  return detail::with_base64url(encoded, [](std::string_view json) -> std::optional<JwtHeader> {
    std::optional<std::string> alg;
    std::optional<std::string> kid;
    const bool ok = qbuem::detail::json_members(json, [&](std::string_view n, std::string_view raw) {
      auto *want = n == "alg" ? &alg : n == "kid" ? &kid : nullptr;
      if (want == nullptr)
        return n != "crit";
      if (want->has_value())
        return false;
      *want = qbuem::detail::json_string(raw);
      return want->has_value();
    });
    if (!ok || !alg)
      return std::nullopt;
    return JwtHeader{std::move(*alg), kid ? std::move(*kid) : std::string{}};
  });
}

/** @brief A signed token with @p payload_json, a JSON object. */
[[nodiscard]] inline std::string encode_jwt_hs256(std::string_view payload_json,
                                                  std::span<const uint8_t> key) {
  // {"alg":"HS256","typ":"JWT"}
  static constexpr std::string_view kHeader = "eyJhbGciOiJIUzI1NiIsInR5cCI6IkpXVCJ9.";
  std::string out;
  out.reserve(kHeader.size() + base64_encoded_size_nopad(payload_json.size()) + 1 +
              base64_encoded_size_nopad(Sha256Digest{}.size()));
  out += kHeader;
  detail::b64::append(out, detail::bytes(payload_json), detail::b64::kUrl, false);
  const Sha256Digest mac = hmac_sha256(key, detail::bytes(out));
  out += '.';
  detail::b64::append(out, mac, detail::b64::kUrl, false);
  return out;
}
/// The same with a text as the key.
[[nodiscard]] inline std::string encode_jwt_hs256(std::string_view payload_json,
                                                  std::string_view key) {
  return encode_jwt_hs256(payload_json, detail::bytes(key));
}

/** @brief Whether the token was signed with this key and HS256. Its payload may still be anything. */
[[nodiscard]] inline bool is_signed_hs256(const JwtParts &parts, HmacSha256 mac) {
  std::array<uint8_t, 32> signature; // NOLINT(cppcoreguidelines-pro-type-member-init)
  if (parts.signature.size() != base64_encoded_size_nopad(signature.size()) || !base64url_decode(parts.signature, signature))
    return false;
  const Sha256Digest right = mac.compute(parts.signing_input);
  if (!detail::same_bytes(right.data(), signature.data(), right.size()))
    return false;
  // Whoever has the key also wrote the header, but a key can be used for more than one thing.
  if (parts.header == "eyJhbGciOiJIUzI1NiIsInR5cCI6IkpXVCJ9" || // {"alg":"HS256","typ":"JWT"}, as nearly all have it
      parts.header == "eyJhbGciOiJIUzI1NiJ9")                    // {"alg":"HS256"}
    return true;
  const auto header = read_jwt_header(parts.header);
  return header && header->alg == "HS256";
}

/**
 * @brief The payload of a token, if it was signed with this key and HS256.
 * @param mac A context made from the key; keep it if there are many tokens.
 * @returns `errc::bad_message` if anything is wrong with it.
 */
[[nodiscard]] inline Result<std::string> verify_jwt_hs256(std::string_view token, const HmacSha256 &mac) {
  const auto parts = split_jwt(token);
  if (!parts || !is_signed_hs256(*parts, mac))
    return detail::fail(std::errc::bad_message);
  auto payload = base64url_decode(parts->payload);
  if (!payload)
    return detail::fail(std::errc::bad_message);
  return payload;
}
/// The same with the key itself.
[[nodiscard]] inline Result<std::string> verify_jwt_hs256(std::string_view token,
                                                          std::span<const uint8_t> key) {
  return verify_jwt_hs256(token, HmacSha256(key));
}
/// The same with a text as the key.
[[nodiscard]] inline Result<std::string> verify_jwt_hs256(std::string_view token,
                                                          std::string_view key) {
  return verify_jwt_hs256(token, HmacSha256(key));
}

} // namespace qbuem::crypto
