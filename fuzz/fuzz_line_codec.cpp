// libFuzzer harness: lines that arrive in pieces of any size.
#include <qbuem/codec/line_codec.hpp>

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <vector>

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
  using namespace qbuem;
  using namespace qbuem::codec;
  if (size == 0) return 0;
  const size_t piece = data[0] % 16 + 1;
  const bool crlf = (data[0] & 16) != 0;
  const BufferView all(data + 1, size - 1);

  std::vector<std::string> expected(1);
  for (const uint8_t c : all) {
    if (c != '\n') {
      expected.back() += static_cast<char>(c);
      continue;
    }
    if (crlf && expected.back().ends_with('\r')) expected.back().pop_back();
    expected.emplace_back();
  }
  expected.pop_back(); // has no end

  LineCodec codec(crlf);
  Line line;
  size_t n = 0;
  size_t begin = 0;
  for (size_t end = 0; end < all.size();) {
    end = std::min(end + piece, all.size());
    BufferView view = all.subspan(begin, end - begin);
    while (codec.decode(view, line) == DecodeStatus::Complete)
      if (n == expected.size() || line.data != expected[n++]) std::abort();
    begin = end - view.size();
  }
  if (n != expected.size()) std::abort();
  return 0;
}
