/**
 * @file auth_test.cpp
 * @brief Who a request is from: JSON in tokens, their claims, key sets, and what handlers see.
 */

#include <qbuem/core/json_object.hpp>
#include <qbuem/crypto/jwt.hpp>
#include <qbuem/crypto/secretbox.hpp>
#include <qbuem/crypto/siphash.hpp>
#include <qbuem/http/parser.hpp>
#include <qbuem/middleware/jwt_verifier.hpp>
#include <qbuem/middleware/quota.hpp>
#include <qbuem/middleware/rs256_verifier.hpp>
#include <qbuem/security/jwt_action.hpp>

#include <gtest/gtest.h>

#include <atomic>
#include <memory>
#include <string>
#include <thread>
#include <vector>

using namespace qbuem;
using namespace qbuem::middleware;
namespace json = qbuem::detail;

namespace {
constexpr std::string_view kSecret = "0123456789abcdef0123456789abcdef";

std::string token(std::string_view payload, std::string_view secret = kSecret) {
  return crypto::encode_jwt_hs256(payload, secret);
}

struct Asked {
  std::string raw; // the request points into it
  Request req;
  explicit Asked(std::string fields) : raw("GET / HTTP/1.1\r\nHost: x\r\n" + std::move(fields) + "\r\n") {
    HttpParser().parse(raw, req);
  }
};
std::unique_ptr<Asked> ask(std::string fields) { return std::make_unique<Asked>(std::move(fields)); }

bool well_formed(std::string_view s) {
  return json::json_members(s, [](std::string_view, std::string_view) { return true; });
}
} // namespace

// ─── JSON ────────────────────────────────────────────────────────────────────

TEST(JsonObject, AcceptsOnlyWellFormedObjects) {
  for (const char *good : {"{}", " {\t\r\n} ", R"({"a":1})", R"({"a":[1,{"b":[]},"x"],"c":{}})",
                           R"({"a":-0.5e+3,"b":true,"c":false,"d":null})", R"({"":"\u00e9\n\/"})",
                           "{\"\xED\x95\x9C\":\"\xF0\x9F\x98\x80\"}"})
    EXPECT_TRUE(well_formed(good)) << good;
  for (const char *bad : {"", " ", "[]", "1", "\"a\"", "{", "}", "{}}", "{} {}", "{,}", R"({"a"})", R"({"a":})",
                          R"({"a":1,})", R"({"a":1 "b":2})", R"({a:1})", R"({'a':1})", R"({"a":01})",
                          R"({"a":1.})", R"({"a":.5})", R"({"a":+1})", R"({"a":-})", R"({"a":1e})",
                          R"({"a":[1,]})", R"({"a":[1})", R"({"a":{]})", R"({"a":tru})", R"({"a":nullx})",
                          R"({"a":"\x"})", R"({"a":"\u12g4"})", R"({"a":"\)", "{\"a\":\"\n\"}",
                          "{\"a\":\"\xFF\"}", "{\"a\":\"\xC0\x80\"}", "{\"a\":1}\x01"})
    EXPECT_FALSE(well_formed(bad)) << bad;
  EXPECT_FALSE(well_formed(std::string_view("{}\0", 3)));
  const std::string deep(100'000, '[');
  EXPECT_FALSE(well_formed("{\"a\":" + deep));
  EXPECT_FALSE(well_formed("{\"a\":" + deep + std::string(100'000, ']') + "}"));
}

TEST(JsonObject, FindsMembersOfTheObjectItself) {
  EXPECT_EQ(json::json_member(R"({"x":{"a":1},"y":"\"a\":2","a" : 3 })", "a"), "3");
  EXPECT_EQ(json::json_member(R"({"x":{"a":1}})", "a"), std::nullopt);
  EXPECT_EQ(json::json_member(R"({"a":1,"a":1})", "a"), std::nullopt);
  EXPECT_EQ(json::json_member(R"({"\u0061":1})", "a"), "1");
  EXPECT_EQ(json::json_member(R"({"a":1,"\u0061":2})", "a"), std::nullopt); // the same name
  EXPECT_EQ(json::json_member(R"({"a":1)", "a"), std::nullopt);
}

TEST(JsonObject, StringsAndNumbers) {
  EXPECT_EQ(json::json_string(R"("a\"\\\/\b\f\n\r\t\u0041\u00e9\ud55c\uD83D\uDE00")"),
            "a\"\\/\b\f\n\r\tA\xC3\xA9\xED\x95\x9C\xF0\x9F\x98\x80");
  EXPECT_EQ(json::json_string(R"("\u0000")"), std::string(1, '\0'));
  for (const char *bad : {R"("\ud800")", R"("\ud800x")", R"("\udc00")", R"("\ud800\u0041")", "1", "\"", ""})
    EXPECT_EQ(json::json_string(bad), std::nullopt) << bad;

  const std::pair<const char *, int64_t> numbers[] = {
      {"0", 0}, {"-0", 0}, {"17", 17}, {"-17", -17}, {"1.9", 1}, {"-1.9", -1}, {"1.7e9", 1'700'000'000},
      {"1700000000.123456789012345678901234567890", 1'700'000'000}, {"17e-1", 1}, {"0.0017e6", 1700},
      {"9223372036854775807", INT64_MAX}, {"9223372036854775808", INT64_MAX}, {"1e400", INT64_MAX},
      {"-1e400", -INT64_MAX}, {"1e-400", 0}, {"0e999999999999999999999", 0},
      {"123456789012345678", 123456789012345678}, {"1234567890123456789", 1234567890123456789},
      {"99999999999999999999999999999999", INT64_MAX}, {"1000000000000000000000e-12", 1'000'000'000}};
  for (const auto &[text, value] : numbers) EXPECT_EQ(json::json_integer(text), value) << text;
  EXPECT_EQ(json::json_integer("\"1\""), std::nullopt);
}

// ─── Claims ──────────────────────────────────────────────────────────────────

TEST(JwtClaims, Times) {
  const auto at = [](const char *payload, int64_t now, int64_t leeway = 0, bool require = false) {
    JwtRules rules;
    rules.leeway_seconds = leeway;
    rules.require_expiry = require;
    return read_jwt_claims(payload, rules, now).has_value();
  };
  EXPECT_TRUE(at(R"({"exp":100})", 99));
  EXPECT_FALSE(at(R"({"exp":100})", 100)); // "on or after" is too late, RFC 7519 §4.1.4
  EXPECT_TRUE(at(R"({"exp":100})", 104, 5));
  EXPECT_FALSE(at(R"({"exp":100})", 105, 5));
  EXPECT_TRUE(at(R"({"nbf":100})", 100));
  EXPECT_FALSE(at(R"({"nbf":100})", 99));
  EXPECT_TRUE(at(R"({"nbf":100})", 95, 5));
  EXPECT_TRUE(at("{}", 100));
  EXPECT_FALSE(at("{}", 100, 0, true));
  EXPECT_FALSE(at(R"({"x":{"exp":200}})", 100, 0, true)); // not the exp of the token
  EXPECT_TRUE(at(R"({"exp" : 1e3})", 100));
  EXPECT_TRUE(at(R"({"exp":1e99})", 100, 5)); // no overflow
  // What cannot be read as a time is no reason to ignore it.
  for (const char *bad : {R"({"exp":"200"})", R"({"exp":null})", R"({"exp":[200]})", R"({"exp":-1})",
                          R"({"exp":50,"exp":200})", R"({"exp":200,"\u0065xp":50})", R"({"nbf":"1"})"})
    EXPECT_FALSE(at(bad, 100)) << bad;
}

TEST(JwtClaims, IssuerAudienceAndOthers) {
  JwtRules rules;
  rules.issuer = "https://idp";
  rules.audience = "api";
  const auto ok = [&](const char *payload) { return read_jwt_claims(payload, rules, 0).has_value(); };
  EXPECT_TRUE(ok(R"({"iss":"https:\/\/idp","aud":"api"})"));
  EXPECT_TRUE(ok(R"({"iss":"https://idp","aud":["web","api"]})"));
  for (const char *bad : {R"({"iss":"https://idp"})", R"({"aud":"api"})", R"({"iss":"https://idp","aud":"api2"})",
                          R"({"iss":"https://idp/","aud":"api"})", R"({"iss":"https://idp","aud":[]})",
                          R"({"iss":"https://idp","aud":["web",["api"]]})", R"({"iss":"https://idp","aud":{"api":1}})",
                          R"({"iss":"https://idp","x":{"aud":"api"}})", R"({"iss":"evil","aud":"api","iss":"https://idp"})"})
    EXPECT_FALSE(ok(bad)) << bad;

  rules = {};
  rules.pass_on = {"scope", "roles", "n"};
  const auto c = read_jwt_claims(R"({"sub":"a\u0062","aud":["x","y"],"scope":"r w","roles":["a","b"],"n":1,"z":2})", rules, 0);
  ASSERT_TRUE(c);
  EXPECT_EQ(c->subject, "ab");
  EXPECT_EQ(c->audience, "x");
  EXPECT_EQ(c->custom.at("scope"), "r w");
  EXPECT_EQ(c->custom.at("roles"), R"(["a","b"])");
  EXPECT_EQ(c->custom.at("n"), "1");
  EXPECT_EQ(c->custom.size(), 3U);
  EXPECT_FALSE(read_jwt_claims(R"({"scope":"r","scope":"w"})", rules, 0));
  EXPECT_FALSE(read_jwt_claims("not json", rules, 0));
}

// Short payloads are decoded on the stack, long ones are not: the same at and around the limit.
TEST(Hs256JwtVerifier, PayloadsOfAnySize) {
  HmacJwtVerifier v("a secret of thirty-two characters");
  v.pass_on({"x"});
  for (const size_t n : {size_t{0}, size_t{1}, size_t{1000}, size_t{1010}, size_t{1011}, size_t{1012}, size_t{1013}, size_t{1014}, size_t{1015},
                         size_t{1016}, size_t{1017}, size_t{1018}, size_t{1019}, size_t{1020}, size_t{5000}}) {
    const std::string x(n, 'x');
    const std::string token = qbuem::crypto::encode_jwt_hs256(R"({"sub":"u","x":")" + x + "\"}", "a secret of thirty-two characters");
    const auto c = v.verify(token);
    ASSERT_TRUE(c) << n;
    EXPECT_EQ(c->subject, "u");
    EXPECT_EQ(c->custom.at("x"), x);
    EXPECT_FALSE(v.verify(token.substr(0, token.size() - 1))) << n;
  }
}

TEST(Hs256JwtVerifier, SecretsCanBeChanged) {
  Hs256JwtVerifier v(kSecret);
  EXPECT_EQ(v.verify(token(R"({"sub":"a"})"))->subject, "a");
  EXPECT_FALSE(v.verify(token(R"({"sub":"a"})", "the old secret")));
  v.accept_also("the old secret");
  EXPECT_TRUE(v.verify(token(R"({"sub":"a"})", "the old secret")));
  EXPECT_TRUE(v.verify(token(R"({"sub":"a"})")));
  v.require_expiry();
  EXPECT_FALSE(v.verify(token(R"({"sub":"a"})")));
}

// ─── Key sets ────────────────────────────────────────────────────────────────

TEST(Jwks, TakesOnlyKeysForRs256) {
  const auto keys = parse_jwks(R"({"x":{"keys":[{"kty":"RSA","kid":"no","n":"AQAB","e":"AQAB"}]}, "keys" : [
      {"kty":"EC","kid":"ec","crv":"P-256","x":"AQ","y":"AQ"},
      {"kty":"RSA","kid":"enc","use":"enc","n":"AQAB","e":"AQAB"},
      {"kty":"RSA","kid":"ps","alg":"PS256","n":"AQAB","e":"AQAB"},
      {"kty":"RSA","kid":"bad","n":"A?AB","e":"AQAB"}, 5,
      {"x5c":["]}"],"e":"AQAB","n":"AQID","kid":"a\"b","kty":"RSA"}]})");
  ASSERT_EQ(keys.size(), 1U);
  EXPECT_EQ(keys[0].kid, "a\"b");
  EXPECT_EQ(keys[0].n, (std::vector<uint8_t>{1, 2, 3}));
  EXPECT_EQ(parse_jwks(R"({"kty":"RSA","n":"AQID","e":"AQAB"})").size(), 1U); // a key by itself
  EXPECT_TRUE(parse_jwks("").empty());
  EXPECT_TRUE(parse_jwks(R"({"keys":[{"kty":"RSA","n":"AQID","e":"AQAB"}])").empty()); // cut off
}

TEST(Jwks, WeakKeysAreNotUsed) {
  std::vector<uint8_t> n(128, 0xFF); // 1024 bits
  EXPECT_EQ(Rs256JwtVerifier(n, {1, 0, 1}).key_count(), 0U);
  n.resize(256, 0xFF);
  Rs256JwtVerifier v(n, {1, 0, 1});
  EXPECT_EQ(v.key_count(), 1U);
  v.set_keys({});
  EXPECT_EQ(v.key_count(), 0U);
}

// ─── The middleware ──────────────────────────────────────────────────────────

TEST(BearerAuth, AHeaderFromTheClientIsNoIdentity) {
  const auto auth = bearer_auth(std::make_shared<Hs256JwtVerifier>(kSecret));
  const auto a = ask("X-Auth-Sub: admin\r\nAuthorization: bearer " + token(R"({"sub":"mallory"})") + "\r\n");
  Response res;
  EXPECT_TRUE(auth(a->req, res));
  EXPECT_EQ(a->req.attribute("X-Auth-Sub"), "mallory");
  EXPECT_EQ(a->req.attribute("x-auth-sub"), "mallory");
  EXPECT_EQ(a->req.attribute("X-Auth-Iss"), "");
  EXPECT_EQ(res.serialize_header().find("mallory"), std::string::npos);

  const auto b = ask("X-Auth-Sub: admin\r\n");
  EXPECT_EQ(b->req.attribute("X-Auth-Sub"), "");
  a->req.clear(); // the connection uses it again
  EXPECT_EQ(a->req.attribute("X-Auth-Sub"), "");
}

TEST(BearerAuth, TokenOfTheHeader) {
  EXPECT_EQ(bearer_token("Bearer abc"), "abc");
  EXPECT_EQ(bearer_token("bEARER   abc "), "abc");
  for (const char *bad : {"", "Bearer", "Bearer ", "Basic abc", "Bearerabc", "abc"}) EXPECT_EQ(bearer_token(bad), "") << bad;
}

namespace {
struct Counting final : ITokenVerifier {
  std::atomic<int> calls = 0;
  std::optional<TokenClaims> verify(std::string_view t) noexcept override {
    ++calls;
    if (t.starts_with("bad")) return std::nullopt;
    TokenClaims c;
    c.subject = t;
    if (t.starts_with("old")) c.exp = 1;
    return c;
  }
};
} // namespace

TEST(CachingTokenVerifier, RemembersOnlyGoodTokensForAWhile) {
  const auto inner = std::make_shared<Counting>();
  CachingTokenVerifier v(inner, 16);
  for (int i = 0; i < 5; ++i) EXPECT_EQ(v.verify("a")->subject, "a");
  EXPECT_EQ(inner->calls, 1);
  for (int i = 0; i < 5; ++i) EXPECT_FALSE(v.verify("bad"));
  EXPECT_EQ(inner->calls, 6);
  for (int i = 0; i < 5; ++i) (void)v.verify("old"); // expired since: ask again
  EXPECT_EQ(inner->calls, 11);
  CachingTokenVerifier short_lived(inner, 16, std::chrono::seconds{0});
  inner->calls = 0;
  for (int i = 0; i < 5; ++i) (void)short_lived.verify("a");
  EXPECT_EQ(inner->calls, 5);
}

TEST(CachingTokenVerifier, NeverMixesTokensUp) {
  CachingTokenVerifier v(std::make_shared<Counting>(), 32); // much fewer than there are tokens
  std::vector<std::thread> threads;
  std::atomic<int> wrong = 0;
  for (int t = 0; t < 4; ++t)
    threads.emplace_back([&, t] {
      for (int i = 0; i < 20'000; ++i) {
        const std::string name = (i % 7 == 0 ? "bad" : "t") + std::to_string((i * 31 + t) % 200);
        const auto c = v.verify(name);
        if (name[0] == 'b' ? c.has_value() : (!c || c->subject != name)) ++wrong;
      }
    });
  for (auto &t : threads) t.join();
  EXPECT_EQ(wrong, 0);
}

TEST(RequireToken, InAPipeline) {
  struct Order {
    std::string token;
    int amount;
  };
  const auto action = security::require_token<Order>(std::make_shared<Hs256JwtVerifier>(kSecret), &Order::token);
  const auto run = [&](Order o) {
    std::optional<Result<security::Authenticated<Order>>> out;
    auto outer = [](const auto &act, Order order, auto &result) -> Task<void> {
      result.emplace(co_await act(std::move(order), ActionEnv{}));
    }(action, std::move(o), out);
    outer.handle.resume();
    return std::move(*out);
  };
  const auto good = run({"Bearer " + token(R"({"sub":"a"})"), 5});
  ASSERT_TRUE(good);
  EXPECT_EQ(good->claims.subject, "a");
  EXPECT_EQ(good->message.amount, 5);
  EXPECT_TRUE(run({token("{}"), 5}));
  EXPECT_EQ(run({"", 5}).error(), std::errc::permission_denied);
}

// ─── Passwords and SipHash ───────────────────────────────────────────────────

TEST(Passwords, RoundsHaveLimits) {
  using namespace crypto;
  EXPECT_FALSE(password_hash("x", 0));
  EXPECT_FALSE(password_hash("x", kMaxPasswordHashIterations + 1));
  const auto h = password_hash("x", 2);
  ASSERT_TRUE(h);
  EXPECT_TRUE(verify_password("x", *h));
  EXPECT_FALSE(verify_password("y", *h));
  EXPECT_FALSE(verify_password("", *h));
  const std::string rest = h->substr(h->find('$', 14));
  EXPECT_TRUE(verify_password("x", "pbkdf2_sha256$2" + rest));
  for (const char *n : {"0", "3", "4294967295", "10000001", "99999999999999", "-2", " 2", "2 ", ""})
    EXPECT_FALSE(verify_password("x", "pbkdf2_sha256$" + (n + rest))) << n; // and at once
}

TEST(SipHash, ReferenceVectors) { // from the paper and its reference code
  const crypto::SipKey key{0x0706050403020100, 0x0f0e0d0c0b0a0908};
  std::vector<uint8_t> in;
  EXPECT_EQ(crypto::siphash(key, in), 0x726fdb47dd0e0e31U);
  for (uint8_t i = 0; i < 15; ++i) in.push_back(i);
  EXPECT_EQ(crypto::siphash(key, in), 0xa129ca6149be45e5U);
}
