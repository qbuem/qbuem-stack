// Text and compressed pictures from elsewhere: profiles, and the header of a key.
#include <qbuem/video/live.hpp>

#include <cstdlib>

using namespace qbuem::video;

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
  if (size == 0) return 0;
  const std::span<const uint8_t> rest(data + 1, size - 1);
  if (data[0] >= 6) {
    const auto p = profile_of({reinterpret_cast<const char *>(rest.data()), rest.size()});
    if (p && (p->name.empty() || !(p->fps >= 0 && p->fps <= 1e6))) std::abort();
    return 0;
  }
  const auto text = codec_text(static_cast<Codec>(data[0]), rest);
  for (const char c : text)
    if (c <= ' ' || c > '~') std::abort(); // it goes into a line of words
  return 0;
}
