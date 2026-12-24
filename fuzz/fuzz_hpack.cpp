// HPACK: any bytes as header blocks, and what the encoder writes must come back unchanged.
#include <qbuem/http/hpack.hpp>

#include <cstdlib>
#include <string>

using namespace qbuem;

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
  HpackDecoder d;
  std::string_view name;
  std::string_view value;
  size_t total = 0;
  for (size_t at = 0; at < size;) { // blocks of up to 255 bytes, one table
    const size_t n = std::min<size_t>(data[at++], size - at);
    d.start({data + at, n});
    at += n;
    while (d.next(name, value) == HpackDecoder::Step::Field) {
      for (const char c : name) total += static_cast<uint8_t>(c);
      for (const char c : value) total += static_cast<uint8_t>(c);
    }
  }
  const std::string_view text(reinterpret_cast<const char *>(data), size);
  const size_t cut = size == 0 ? 0 : data[0] % (size + 1);
  std::string lower(text.substr(0, cut));
  for (char &c : lower) c = static_cast<char>(c >= 'A' && c <= 'Z' ? c + 32 : c);
  std::string block;
  HpackEncoder::no_table(block);
  HpackEncoder::field(block, text.substr(0, cut), text.substr(cut), (size & 1U) != 0);
  HpackDecoder e;
  e.start({reinterpret_cast<const uint8_t *>(block.data()), block.size()});
  if (lower.size() + size - cut < 16000) {
    if (e.next(name, value) != HpackDecoder::Step::Field || name != lower || value != text.substr(cut)) std::abort();
    if (e.next(name, value) != HpackDecoder::Step::End) std::abort();
  }
  return total == SIZE_MAX ? 1 : 0;
}
