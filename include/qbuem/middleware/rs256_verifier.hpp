#pragma once

/**
 * @file qbuem/middleware/rs256_verifier.hpp
 * @brief Checks JSON Web Tokens of an identity provider (Auth0, Cognito, Firebase, Okta, ...),
 *        signed with RS256.
 * @ingroup qbuem_middleware
 *
 * Needs the public keys of the provider, a JSON Web Key Set (RFC 7517), and does not fetch it: do that
 * with `FetchClient` and a `tls_connector()`, and again every now and then, because providers change
 * their keys. `IdTokens` of qbuem-auth does it by itself.
 *
 * @code
 * auto v = std::make_shared<Rs256JwtVerifier>(parse_jwks(jwks_json));
 * v->expect_issuer("https://idp.example.com/").expect_audience("my-api").require_expiry();
 * app.use(bearer_auth(std::make_shared<CachingTokenVerifier>(v)));
 *
 * v->set_keys(parse_jwks(newer_jwks_json));  // at any time, from any thread
 * @endcode
 *
 * A check takes some 22 µs, which is why there is a `CachingTokenVerifier`.
 */

#include <array>
#include <cstdint>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <qbuem/core/json_object.hpp>
#include <qbuem/crypto/base64.hpp>
#include <qbuem/crypto/jwt.hpp>
#include <qbuem/crypto/rsa.hpp>
#include <qbuem/middleware/jwt_verifier.hpp>
#include <qbuem/middleware/token_auth.hpp>

namespace qbuem::middleware {

/** @brief An RSA public key from a key set. */
struct JwkRsaKey {
  std::string kid;        ///< Its name; empty if it has none.
  std::vector<uint8_t> n; ///< The modulus, most significant byte first.
  std::vector<uint8_t> e; ///< The exponent, likewise.
};

/**
 * @brief The keys for RS256 in a JSON Web Key Set, or in a single key.
 *
 * Others are left out: of another type, for encryption (`use`), or for another algorithm
 * (`alg`). The result is empty if the text is not JSON.
 */
[[nodiscard]] inline std::vector<JwkRsaKey> parse_jwks(std::string_view json) {
  using namespace qbuem::detail;
  std::vector<JwkRsaKey> out;
  const auto add = [&out](std::string_view raw) {
    std::optional<std::string> kty;
    std::optional<std::string> use;
    std::optional<std::string> alg;
    std::optional<std::string> kid;
    std::optional<std::string> n;
    std::optional<std::string> e;
    const bool ok = json_members(raw, [&](std::string_view name, std::string_view value) {
      auto *to = name == "kty"   ? &kty
                 : name == "use" ? &use
                 : name == "alg" ? &alg
                 : name == "kid" ? &kid
                 : name == "n"   ? &n
                 : name == "e"   ? &e
                                 : nullptr;
      if (to != nullptr)
        *to = json_string(value);
      return true;
    });
    if (!ok || kty != "RSA" || !n || !e || use.value_or("sig") != "sig" ||
        alg.value_or("RS256") != "RS256")
      return true; // not one of ours; the next may be
    const auto nb = crypto::base64url_decode(*n);
    const auto eb = crypto::base64url_decode(*e);
    if (nb && eb && !nb->empty() && !eb->empty())
      out.push_back({kid.value_or(""), {nb->begin(), nb->end()}, {eb->begin(), eb->end()}});
    return true;
  };
  if (const auto keys = json_member(json, "keys"))
    (void)json_elements(*keys, add);
  else
    (void)add(json);
  return out;
}

/** @brief Checks tokens that were signed with RS256. Keys have at least 2048 bits (RFC 7518). */
class Rs256JwtVerifier final : public JwtVerifierBase<Rs256JwtVerifier> {
public:
  /// @param keys A token names the one it is for.
  /// @param leeway_seconds See leeway().
  explicit Rs256JwtVerifier(const std::vector<JwkRsaKey> &keys, int64_t leeway_seconds = 0)
      : JwtVerifierBase(leeway_seconds), keys_(prepare(keys)) {}

  /** @brief From one key, the most significant bytes first. */
  Rs256JwtVerifier(std::vector<uint8_t> modulus, std::vector<uint8_t> exponent,
                   int64_t leeway_seconds = 0)
      : Rs256JwtVerifier({JwkRsaKey{"", std::move(modulus), std::move(exponent)}}, leeway_seconds) {
  }

  Rs256JwtVerifier(Rs256JwtVerifier &&other) noexcept
      : JwtVerifierBase(std::move(other)), keys_(std::move(other.keys_)) {}
  Rs256JwtVerifier(const Rs256JwtVerifier &) = delete;
  Rs256JwtVerifier &operator=(const Rs256JwtVerifier &) = delete;
  Rs256JwtVerifier &operator=(Rs256JwtVerifier &&) = delete;
  ~Rs256JwtVerifier() override = default;

  /** @brief From the JSON of a key set. */
  [[nodiscard]] static Rs256JwtVerifier from_jwks(std::string_view jwks_json,
                                                  int64_t leeway_seconds = 0) {
    return Rs256JwtVerifier(parse_jwks(jwks_json), leeway_seconds);
  }

  /** @brief Replaces the keys. Requests that are being checked still use the old ones. */
  void set_keys(const std::vector<JwkRsaKey> &keys) {
    auto next = prepare(keys);
    const std::scoped_lock lock(mutex_);
    keys_.swap(next);
  }

  /** @brief How many keys there are that can be used. */
  [[nodiscard]] size_t key_count() const { return keys()->size(); }

  std::optional<TokenClaims> verify(std::string_view token) noexcept override {
    try {
      return check(token);
    } catch (const std::bad_alloc &) { // if in doubt, no
      return std::nullopt;
    }
  }

private:
  std::optional<TokenClaims> check(std::string_view token) {
    const auto parts = crypto::split_jwt(token);
    if (!parts)
      return std::nullopt;
    const auto header = crypto::read_jwt_header(parts->header);
    if (!header || header->alg != "RS256")
      return std::nullopt;
    std::array<uint8_t, crypto::RsaPublicKey::kMaxBits / 8> signature;
    const auto length = crypto::base64url_decode(parts->signature, signature);
    if (!length)
      return std::nullopt;

    const auto all = keys();
    for (const Key &k : *all) {
      // With a single key it does not matter what the token calls it: the signature decides.
      if (all->size() > 1 && k.kid != header->kid)
        continue;
      if (!k.key.verify_sha256(crypto::detail::bytes(parts->signing_input),
                               std::span(signature).first(*length)))
        continue;
      return crypto::detail::with_base64url(parts->payload, [this](std::string_view json) { return claims(json); });
    }
    return std::nullopt;
  }

  struct Key {
    std::string kid;
    crypto::RsaPublicKey key;
  };
  using Keys = std::shared_ptr<const std::vector<Key>>;

  [[nodiscard]] static Keys prepare(const std::vector<JwkRsaKey> &keys) {
    std::vector<Key> out;
    for (const JwkRsaKey &k : keys)
      if (auto key = crypto::RsaPublicKey::create(k.n, k.e); key && key->bits() >= 2048)
        out.push_back({k.kid, std::move(*key)});
    return std::make_shared<const std::vector<Key>>(std::move(out));
  }

  [[nodiscard]] Keys keys() const {
    const std::scoped_lock lock(mutex_);
    return keys_;
  }

  mutable std::mutex mutex_;
  Keys keys_;
};

} // namespace qbuem::middleware
