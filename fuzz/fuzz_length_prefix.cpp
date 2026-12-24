// libFuzzer harness: frames with a length in front, in pieces of any size.
#include <qbuem/codec/length_prefix_codec.hpp>

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <vector>

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
  using namespace qbuem;
  using namespace qbuem::codec;
  if (size == 0) return 0;
  const size_t piece = data[0] % 16 + 1;
  const BufferView all(data + 1, size - 1);
  constexpr size_t kMax = 300;

  // All at once, without copies.
  LengthPrefixedViewCodec views(kMax);
  std::vector<std::vector<std::byte>> expected;
  BufferView rest = all;
  LengthPrefixedView view;
  DecodeStatus last;
  while ((last = views.decode(rest, view)) == DecodeStatus::Complete)
    expected.emplace_back(view.payload.begin(), view.payload.end());

  // In pieces: the same frames and the same end.
  LengthPrefixedCodec codec(kMax);
  LengthPrefixedFrame frame;
  size_t n = 0;
  DecodeStatus status = DecodeStatus::Incomplete;
  for (size_t at = 0; at < all.size() && status != DecodeStatus::Error; at += piece) {
    BufferView part = all.subspan(at, std::min(piece, all.size() - at));
    while ((status = codec.decode(part, frame)) == DecodeStatus::Complete)
      if (n == expected.size() || frame.payload != expected[n++] || frame.length != frame.payload.size()) std::abort();
  }
  if (n != expected.size() || status != last) std::abort();
  return 0;
}
