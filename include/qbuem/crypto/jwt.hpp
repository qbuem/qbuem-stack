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
  std::string_view header;
  std::string_view payload;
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

/** @brief What the header of a token says. */
struct JwtHeader {
  std::string alg;
  std::string kid; ///< Empty if there is none.
};

/**
 * @brief Reads the header of a token.
 * @returns Nothing if it is not a JSON object with the name of an algorithm, has one of the
 *          names twice, or has `crit`, which names things that one must understand (none here).
 */
[[nodiscard]] inline std::optional<JwtHeader> read_jwt_header(std::string_view encoded) {
  const auto json = base64url_decode(encoded);
  if (!json)
    return std::nullopt;
  std::optional<std::string> alg;
  std::optional<std::string> kid;
  const bool ok = qbuem::detail::json_members(*json, [&](std::string_view n, std::string_view raw) {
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
[[nodiscard]] inline std::string encode_jwt_hs256(std::string_view payload_json,
                                                  std::string_view key) {
  return encode_jwt_hs256(payload_json, detail::bytes(key));
}

/**
 * @brief The payload of a token, if it was signed with this key and HS256.
 * @param mac A context made from the key; keep it if there are many tokens.
 * @returns `errc::bad_message` if anything is wrong with it.
 */
[[nodiscard]] inline Result<std::string> verify_jwt_hs256(std::string_view token, HmacSha256 mac) {
  const auto parts = split_jwt(token);
  std::array<uint8_t, 32> signature;
  if (!parts || parts->signature.size() != base64_encoded_size_nopad(signature.size()) ||
      !base64url_decode(parts->signature, signature))
    return detail::fail(std::errc::bad_message);
  const Sha256Digest right = mac.compute(parts->signing_input);
  if (!detail::same_bytes(right.data(), signature.data(), right.size()))
    return detail::fail(std::errc::bad_message);
  // Whoever has the key also wrote the header, but a key can be used for more than one thing.
  const auto header = read_jwt_header(parts->header);
  if (!header || header->alg != "HS256")
    return detail::fail(std::errc::bad_message);
  auto payload = base64url_decode(parts->payload);
  if (!payload)
    return detail::fail(std::errc::bad_message);
  return payload;
}
[[nodiscard]] inline Result<std::string> verify_jwt_hs256(std::string_view token,
                                                          std::span<const uint8_t> key) {
  return verify_jwt_hs256(token, HmacSha256(key));
}
[[nodiscard]] inline Result<std::string> verify_jwt_hs256(std::string_view token,
                                                          std::string_view key) {
  return verify_jwt_hs256(token, HmacSha256(key));
}

} // namespace qbuem::crypto
