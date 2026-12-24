// libFuzzer harness: tokens, the JSON in them and key sets, all from strangers.
#include <qbuem/crypto/jwt.hpp>
#include <qbuem/middleware/jwt_verifier.hpp>
#include <qbuem/middleware/rs256_verifier.hpp>

#include <cstdint>
#include <cstdlib>
#include <string_view>

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
  using namespace qbuem;
  const std::string_view s(reinterpret_cast<const char *>(data), size);
  static middleware::Hs256JwtVerifier hs("key");
  static middleware::Rs256JwtVerifier rs(std::vector<uint8_t>(256, 0xFF), {1, 0, 1});

  // Nobody can sign without the key, and all that is signed comes back as it was.
  if (hs.verify(s) || rs.verify(s)) std::abort();
  const auto back = crypto::verify_jwt_hs256(crypto::encode_jwt_hs256(s, "key"), "key");
  if (!back || *back != s) std::abort();

  middleware::JwtRules rules;
  rules.pass_on = {"a"};
  const auto claims = middleware::read_jwt_claims(s, rules, 1000);
  if (claims && claims->exp >= 0 && claims->exp <= 1000) std::abort();
  (void)middleware::parse_jwks(s);

  // Every member lies inside the text and can be read again by itself.
  (void)detail::json_members(s, [&](std::string_view, std::string_view raw) {
    if (raw.data() < s.data() || raw.data() + raw.size() > s.data() + s.size()) std::abort();
    (void)detail::json_string(raw);
    (void)detail::json_integer(raw);
    detail::JsonScanner again(raw);
    if (!again.value() || !again.at_end()) std::abort();
    return true;
  });
  return 0;
}
