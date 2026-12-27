#pragma once

/**
 * @file qbuem/middleware/token_auth.hpp
 * @brief Lets requests through that have a valid Bearer token (RFC 6750).
 * @ingroup qbuem_middleware
 *
 * What a valid token is, an ITokenVerifier decides: `Hs256JwtVerifier` and
 * `Rs256JwtVerifier` come with qbuem-stack; others, such as a look-up of API keys, are
 * a class with one function.
 *
 * @code
 * auto verifier = std::make_shared<Hs256JwtVerifier>(secret);
 * app.use(bearer_auth(verifier));
 *
 * app.get("/me", [](const Request &req, Response &res) {
 *   res.body(req.attribute("X-Auth-Sub"));  // who it is, from the token
 * });
 * @endcode
 *
 * @warning Read the claims with `req.attribute()`, never with `req.header()`: a header of
 *          that name comes from the client, who can write anything into it.
 */

#include <array>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <new>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include <qbuem/http/request.hpp>
#include <qbuem/http/response.hpp>
#include <qbuem/http/router.hpp>

namespace qbuem::middleware {

/** @brief What a token says about its owner, after it has been checked. */
struct TokenClaims {
  std::string subject;  ///< `sub`: who it is
  std::string issuer;   ///< `iss`: who says so
  std::string audience; ///< `aud`: for whom; the expected one if there are several
  int64_t exp = -1;     ///< Seconds since 1970; -1 if there is none
  int64_t nbf = -1;     ///< Seconds since 1970; -1 if there is none

  /// Other claims that the verifier passes on.
  std::unordered_map<std::string, std::string> custom{};
};

/** @brief Decides about tokens. Is called from several threads at the same time. */
class ITokenVerifier {
public:
  ITokenVerifier() = default;
  ITokenVerifier(const ITokenVerifier &) = default;
  ITokenVerifier(ITokenVerifier &&) = default;
  ITokenVerifier &operator=(const ITokenVerifier &) = default;
  ITokenVerifier &operator=(ITokenVerifier &&) = default;
  virtual ~ITokenVerifier() = default;

  /**
   * @param token What came after "Bearer ".
   * @returns The claims, or nothing if the token is not valid.
   */
  virtual std::optional<TokenClaims> verify(std::string_view token) noexcept = 0;
};

/**
 * @brief Remembers tokens that another verifier has accepted.
 *
 * Checking an RS256 signature takes some 25 µs, looking a token up well under one. That pays
 * if clients come back with the same token; HS256 is about as fast as the cache itself.
 *
 * A token is forgotten when it expires, and after `max_age` at the latest: for that long, a
 * token still works after its key has been withdrawn. Tokens that were refused are not kept.
 */
class CachingTokenVerifier final : public ITokenVerifier {
public:
  /** @param capacity How many tokens to keep, at least. */
  explicit CachingTokenVerifier(std::shared_ptr<ITokenVerifier> inner, size_t capacity = 1024,
                                std::chrono::seconds max_age = std::chrono::seconds{60})
      : inner_(std::move(inner)), max_age_(max_age), sets_(capacity / kWays + 1) {}

  std::optional<TokenClaims> verify(std::string_view token) noexcept override {
    try {
      return look_up(token);
    } catch (const std::bad_alloc &) { // if in doubt, no
      return std::nullopt;
    }
  }

private:
  std::optional<TokenClaims> look_up(std::string_view token) {
    Set &set = sets_[std::hash<std::string_view>{}(token) % sets_.size()];
    const auto now = std::chrono::steady_clock::now();
    const int64_t today = unix_time();
    std::shared_ptr<const TokenClaims> claims;
    {
      const std::scoped_lock lock(set.mutex);
      for (const Entry &e : set.entries)
        if (e.claims && e.token == token && now < e.until && (e.claims->exp < 0 || today < e.claims->exp))
          claims = e.claims;
    }
    if (claims)
      return *claims;
    auto fresh = inner_->verify(token);
    if (fresh) {
      claims = std::make_shared<const TokenClaims>(*fresh);
      const std::scoped_lock lock(set.mutex);
      Entry *oldest = set.entries.data();
      for (Entry &e : set.entries) {
        if (e.token == token) {
          oldest = &e;
          break;
        }
        if (e.until < oldest->until)
          oldest = &e;
      }
      oldest->token.assign(token);
      oldest->claims = std::move(claims);
      oldest->until = now + max_age_;
    }
    return fresh;
  }

  static constexpr size_t kWays = 4;
  struct Entry {
    std::string token;
    std::shared_ptr<const TokenClaims> claims;
    std::chrono::steady_clock::time_point until{};
  };
  struct Set {
    std::mutex mutex;
    std::array<Entry, kWays> entries;
  };

  [[nodiscard]] static int64_t unix_time() noexcept {
    return std::chrono::duration_cast<std::chrono::seconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
  }

  std::shared_ptr<ITokenVerifier> inner_;
  std::chrono::seconds max_age_;
  std::vector<Set> sets_;
};

/** @brief The token of an `Authorization: Bearer ...` field, or nothing. */
[[nodiscard]] inline std::string_view bearer_token(std::string_view authorization) noexcept {
  constexpr std::string_view kScheme = "Bearer ";
  if (authorization.size() <= kScheme.size() ||
      !ascii_iequals(authorization.substr(0, kScheme.size()), kScheme))
    return {};
  return trim_ows(authorization.substr(kScheme.size()));
}

/** @brief Settings of `bearer_auth()`. */
struct BearerAuthOptions {
  /// Writes the answer when there is no valid token. By default 401 with `WWW-Authenticate`.
  std::function<void(const Request &, Response &, std::string_view reason)> on_error;

  /// The names of the attributes start with this: `X-Auth-Sub`, `X-Auth-Iss`, `X-Auth-Aud`, and
  /// `X-Auth-` with the name for every custom claim.
  std::string claims_prefix = "X-Auth-";
};

/**
 * @brief Middleware that stops requests without a valid Bearer token.
 *
 * The claims of the token become attributes of the request, see `Request::attribute()`. They
 * are not sent to anybody.
 */
[[nodiscard]] inline Middleware bearer_auth(std::shared_ptr<ITokenVerifier> verifier,
                                            BearerAuthOptions opts = {}) {
  const auto refuse = [on_error = std::move(opts.on_error)](
                          const Request &req, Response &res, std::string_view reason, bool invalid) {
    if (on_error) {
      on_error(req, res, reason);
      return;
    }
    res.status(401)
        .header("WWW-Authenticate", invalid ? R"(Bearer realm="qbuem-stack", error="invalid_token")"
                                            : R"(Bearer realm="qbuem-stack")")
        .body("Unauthorized");
  };
  return [verifier = std::move(verifier), refuse, prefix = opts.claims_prefix,
          sub = opts.claims_prefix + "Sub", iss = opts.claims_prefix + "Iss",
          aud = opts.claims_prefix + "Aud"](const Request &req, Response &res) -> bool {
    const std::string_view token = bearer_token(req.header("Authorization"));
    if (token.empty()) {
      refuse(req, res, "missing Bearer token", false);
      return false;
    }
    const auto claims = verifier->verify(token);
    if (!claims) {
      refuse(req, res, "token verification failed", true);
      return false;
    }
    if (!claims->subject.empty())
      req.set_attribute(sub, claims->subject);
    if (!claims->issuer.empty())
      req.set_attribute(iss, claims->issuer);
    if (!claims->audience.empty())
      req.set_attribute(aud, claims->audience);
    for (const auto &[name, value] : claims->custom)
      req.set_attribute(prefix + name, value);
    return true;
  };
}

/** @brief The same with a verifier that must live longer than the App. */
[[nodiscard]] inline Middleware bearer_auth(ITokenVerifier &verifier, BearerAuthOptions opts = {}) {
  return bearer_auth(std::shared_ptr<ITokenVerifier>(std::shared_ptr<void>{}, &verifier),
                     std::move(opts));
}

} // namespace qbuem::middleware
