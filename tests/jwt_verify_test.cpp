/**
 * @file jwt_verify_test.cpp
 * @brief HMAC-SHA-256 and HS256 tokens: whatever has been changed must be refused.
 */

#include <qbuem/crypto/hmac.hpp>
#include <qbuem/crypto/jwt.hpp>

#include <gtest/gtest.h>

#include <string>
#include <string_view>

using namespace qbuem::crypto;

namespace {
constexpr std::string_view kSecret = "super-secret-hmac-key";

std::string sign(std::string_view header, std::string_view payload) {
  const std::string input = base64url_encode(header) + "." + base64url_encode(payload);
  return input + "." + base64url_encode(std::span<const uint8_t>(hmac_sha256(kSecret, input)));
}
} // namespace

TEST(HmacVerify, RefusesOtherMessageTagAndKey) {
  const std::string msg = "eyJhbGciOiJIUzI1NiJ9.eyJzdWIiOiJhbGljZSJ9";
  const auto tag = hmac_sha256(kSecret, msg);
  const auto ok = [](std::string_view key, std::string_view m, const Sha256Digest &t) {
    return verify_hmac_sha256(detail::bytes(key), detail::bytes(m), t);
  };
  EXPECT_TRUE(ok(kSecret, msg, tag));
  EXPECT_FALSE(ok("another key", msg, tag));
  std::string other = msg;
  other[5] ^= 1;
  EXPECT_FALSE(ok(kSecret, other, tag));
  for (size_t i = 0; i < tag.size(); ++i) {
    auto bad = tag;
    bad[i] ^= 0x80;
    EXPECT_FALSE(ok(kSecret, msg, bad)) << i;
  }
}

// RFC 7515, appendix A.1.
TEST(Jwt, ExampleOfTheRfc) {
  const auto key = base64url_decode("AyM1SysPpbyDfgZld3umj1qzKObwVMkoqQ-EstJQLr_T-1qS0gZH75"
                                    "aKtMN3Yj0iPS4hcgUuTwjAzZr1Z9CAow");
  ASSERT_TRUE(key);
  const auto payload = verify_jwt_hs256(
      "eyJ0eXAiOiJKV1QiLA0KICJhbGciOiJIUzI1NiJ9"
      ".eyJpc3MiOiJqb2UiLA0KICJleHAiOjEzMDA4MTkzODAsDQogImh0dHA6Ly9leGFtcGxlLmNvbS9pc19yb290Ijp0"
      "cnVlfQ"
      ".dBjftJeZ4CVP-mB92K27uhbUJU1p1r_wW1gFWFOEjXk",
      *key);
  ASSERT_TRUE(payload);
  EXPECT_EQ(*payload, "{\"iss\":\"joe\",\r\n \"exp\":1300819380,\r\n \"http://example.com/is_root\":true}");
}

TEST(Jwt, EveryChangedCharacterIsRefused) {
  const std::string token = encode_jwt_hs256(R"({"sub":"alice"})", kSecret);
  ASSERT_EQ(verify_jwt_hs256(token, kSecret).value(), R"({"sub":"alice"})");
  EXPECT_FALSE(verify_jwt_hs256(token, "another secret"));
  for (size_t i = 0; i < token.size(); ++i)
    for (const char c : {'A', 'B', '.', '=', '+', '\0', '\xFF'}) {
      std::string bad = token;
      if (bad[i] == c) continue;
      bad[i] = c;
      EXPECT_FALSE(verify_jwt_hs256(bad, kSecret)) << i << " " << c;
    }
  for (size_t n = 0; n < token.size(); ++n) EXPECT_FALSE(verify_jwt_hs256(token.substr(0, n), kSecret));
  EXPECT_FALSE(verify_jwt_hs256(token + ".", kSecret));
  EXPECT_FALSE(verify_jwt_hs256(token + "=", kSecret));
  EXPECT_FALSE(verify_jwt_hs256("." + token, kSecret));
}

TEST(Jwt, TheHeaderMustSayHs256AndNothingUnknown) {
  EXPECT_TRUE(verify_jwt_hs256(sign(R"({"alg":"HS256"})", "{}"), kSecret));
  EXPECT_TRUE(verify_jwt_hs256(sign(R"( { "typ" : "JWT" , "alg" : "HS256" } )", "{}"), kSecret));
  for (const char *header : {
           R"({"alg":"none"})", R"({"alg":"HS512"})", R"({"alg":"hs256"})", R"({})", "", "HS256",
           R"({"alg":"RS256","x":"HS256"})",         // the word is there, but it is not the algorithm
           R"({"x":{"alg":"HS256"}})",               // one level too deep
           R"({"alg":"none","alg":"HS256"})",        // twice
           R"({"alg":["HS256"]})", R"({"alg":"HS256"}x)",
           R"({"alg":"HS256","crit":["exp"],"exp":1})", // RFC 7515 §4.1.11
       })
    EXPECT_FALSE(verify_jwt_hs256(sign(header, "{}"), kSecret)) << header;
}
