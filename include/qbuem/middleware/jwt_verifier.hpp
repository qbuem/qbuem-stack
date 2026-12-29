#pragma once

/**
 * @file qbuem/middleware/jwt_verifier.hpp
 * @brief Checks JSON Web Tokens that were signed with a shared secret (HS256).
 * @ingroup qbuem_middleware
 *
 * @code
 * auto v = std::make_shared<Hs256JwtVerifier>(secret);
 * v->expect_issuer("https://login.example.com").expect_audience("orders").require_expiry();
 * app.use(bearer_auth(v));
 * @endcode
 *
 * By itself a verifier checks the signature, the algorithm and the times that a token has
 * (`exp`, `nbf`). Say as well what you expect: without `expect_audience()`, tokens that were
 * made for another service with the same secret or issuer are good here too (RFC 8725 §3.8),
 * and without `require_expiry()` a token without `exp` is good for ever.
 */

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <qbuem/core/json_object.hpp>
#include <qbuem/crypto/jwt.hpp>
#include <qbuem/middleware/token_auth.hpp>

namespace qbuem::middleware {

/** @brief What the claims of a token have to be like. */
struct JwtRules {
  int64_t leeway_seconds = 0;        ///< How much clocks may differ, for `exp` and `nbf`.
  bool require_expiry = false;       ///< Refuse tokens without `exp`.
  std::string issuer;                ///< Refuse tokens with another `iss`, unless empty.
  std::string audience;              ///< Refuse tokens that do not have it in `aud`, unless empty.
  std::vector<std::string> pass_on;  ///< Other claims to put into `TokenClaims::custom`.
};

/**
 * @brief Reads the payload of a token whose signature is right, and applies the rules.
 *
 * A claim of a wrong type or one that is there twice makes a token invalid; it is not taken
 * for a missing one. Claims to pass on that are not strings are passed on as JSON.
 *
 * @param now Seconds since 1970.
 */
[[nodiscard]] inline std::optional<TokenClaims> read_jwt_claims(std::string_view json,
                                                                const JwtRules &rules,
                                                                int64_t now) {
  using namespace qbuem::detail;
  TokenClaims c;
  enum : unsigned { kSub = 1, kIss = 2, kAud = 4, kExp = 8, kNbf = 16 };
  unsigned seen = 0;
  bool audience_ok = rules.audience.empty();

  const auto once = [&seen](unsigned claim) {
    const bool first = (seen & claim) == 0;
    seen |= claim;
    return first;
  };
  const auto text = [](std::string_view raw, std::string &to) {
    auto s = json_string(raw);
    if (s)
      to = std::move(*s);
    return s.has_value();
  };
  const auto time = [](std::string_view raw, int64_t &to) {
    const auto v = json_integer(raw);
    to = v.value_or(0);
    return v.has_value();
  };
  const bool ok = json_members(json, [&](std::string_view n, std::string_view raw) {
    if (n == "sub")
      return once(kSub) && text(raw, c.subject);
    if (n == "iss")
      return once(kIss) && text(raw, c.issuer);
    if (n == "exp")
      return once(kExp) && time(raw, c.exp);
    if (n == "nbf")
      return once(kNbf) && time(raw, c.nbf);
    if (n == "aud") {
      const auto one = [&](std::string_view r) {
        auto s = json_string(r);
        if (!s)
          return false;
        if (!rules.audience.empty() && *s == rules.audience)
          audience_ok = true;
        if (c.audience.empty() || *s == rules.audience)
          c.audience = std::move(*s);
        return true;
      };
      return once(kAud) && (raw.starts_with('[') ? json_elements(raw, one) : one(raw));
    }
    if (std::ranges::find(rules.pass_on, n) != rules.pass_on.end()) {
      auto s = raw.starts_with('"') ? json_string(raw) : std::string(raw);
      return s && c.custom.emplace(n, std::move(*s)).second;
    }
    return true;
  });
  if (!ok || !audience_ok || (rules.require_expiry && (seen & kExp) == 0) ||
      (!rules.issuer.empty() && c.issuer != rules.issuer))
    return std::nullopt;

  const auto add = [](int64_t a, int64_t b) {
    int64_t r = 0;
    if (__builtin_add_overflow(a, b, &r))
      r = b > 0 ? INT64_MAX : INT64_MIN;
    return r;
  };
  // "exp" is the first second at which it must not be accepted any more (RFC 7519 §4.1.4).
  if ((seen & kExp) != 0 && now >= add(c.exp, rules.leeway_seconds))
    return std::nullopt;
  if ((seen & kNbf) != 0 && add(now, rules.leeway_seconds) < c.nbf)
    return std::nullopt;
  if ((seen & kExp) == 0)
    c.exp = -1;
  return c;
}

/** @brief The settings that all JWT verifiers have. Set them before the first request. */
template <typename Self>
class JwtVerifierBase : public ITokenVerifier {
public:
  /** @brief Only tokens from this issuer (RFC 8725 §3.8). */
  Self &expect_issuer(std::string issuer) {
    rules_.issuer = std::move(issuer);
    return self();
  }
  /** @brief Only tokens for this audience, alone or among others (RFC 8725 §3.9). */
  Self &expect_audience(std::string audience) {
    rules_.audience = std::move(audience);
    return self();
  }
  /** @brief Only tokens that expire. */
  Self &require_expiry(bool on = true) {
    rules_.require_expiry = on;
    return self();
  }
  /** @brief Clocks may differ by this much. */
  Self &leeway(std::chrono::seconds s) {
    rules_.leeway_seconds = s.count();
    return self();
  }
  /** @brief Claims for `TokenClaims::custom`, such as `scope`. */
  Self &pass_on(std::vector<std::string> names) {
    rules_.pass_on = std::move(names);
    return self();
  }

protected:
  /// @param leeway_seconds See leeway().
  explicit JwtVerifierBase(int64_t leeway_seconds) { rules_.leeway_seconds = leeway_seconds; }

  /// The claims of a payload whose signature is right, or nothing if the rules do not allow them now.
  [[nodiscard]] std::optional<TokenClaims> claims(std::string_view payload) const {
    return read_jwt_claims(payload, rules_,
                           std::chrono::duration_cast<std::chrono::seconds>(
                               std::chrono::system_clock::now().time_since_epoch())
                               .count());
  }

private:
  Self &self() noexcept { return static_cast<Self &>(*this); }

  JwtRules rules_;
};

/** @brief Checks tokens that were signed with HS256. */
class HmacJwtVerifier final : public JwtVerifierBase<HmacJwtVerifier> {
public:
  /** @param secret At least 32 random bytes; whoever has it can make tokens. */
  explicit HmacJwtVerifier(std::string_view secret, int64_t leeway_seconds = 0)
      : JwtVerifierBase(leeway_seconds), keys_{crypto::HmacSha256(secret)} {}

  /**
   * @brief Accepts tokens of another secret as well, to change secrets without logging
   *        everybody out. Set it before the first request.
   */
  HmacJwtVerifier &accept_also(std::string_view secret) {
    keys_.emplace_back(secret);
    return *this;
  }

  std::optional<TokenClaims> verify(std::string_view token) noexcept override {
    try {
      const auto parts = crypto::split_jwt(token);
      if (parts)
        for (const crypto::HmacSha256 &key : keys_)
          if (crypto::is_signed_hs256(*parts, key))
            return crypto::detail::with_base64url(parts->payload, [this](std::string_view json) { return claims(json); });
    } catch (const std::bad_alloc &) {} // NOLINT(bugprone-empty-catch): if in doubt, no
    return std::nullopt;
  }

private:
  std::vector<crypto::HmacSha256> keys_;
};

/** @brief The same class by the name of its algorithm, as `Rs256JwtVerifier`. */
using Hs256JwtVerifier = HmacJwtVerifier;

} // namespace qbuem::middleware
