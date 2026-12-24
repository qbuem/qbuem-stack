// libFuzzer harness: Base64. What can be decoded has exactly one spelling, but for the '=' at the
// end, which may be left out; and all bytes come back.
#include <qbuem/crypto/base64.hpp>

#include <cstdint>
#include <cstdlib>
#include <string_view>

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
  using namespace qbuem::crypto;
  const std::string_view s(reinterpret_cast<const char *>(data), size);
  const std::string_view bare = s.substr(0, s.find('='));
  if (const auto d = base64_decode(s)) {
    const std::string again = base64_encode(*d);
    if (again != s && again.substr(0, again.find('=')) != bare) std::abort();
  }
  if (const auto d = base64url_decode(s); d && base64url_encode(*d) != bare) std::abort();
  if (base64_decode(base64_encode(s)) != s) std::abort();
  if (base64url_decode(base64url_encode(s)) != s) std::abort();
  return 0;
}
