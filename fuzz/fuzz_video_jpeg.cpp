// JPEG from anybody, and pictures of any size through the encoder and back.
#include <qbuem/video/stream.hpp>
#include <qbuem/video/testing.hpp>

#include <cstdlib>

using namespace qbuem::video;

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
  if (size < 4) return 0;
  if (data[0] == 0xFF) {
    const std::span<const uint8_t> jpeg(data, size);
    const auto f = jpeg_format(jpeg);
    if (!f || size_t{f->width} * f->height > 1'000'000) return 0;
    Frame out = picture(*f);
    (void)decode_jpeg(jpeg, out);
    return 0;
  }
  const Format f{.width = data[0] % 70U + 1U, .height = data[1] % 70U + 1U, .pixels = static_cast<Pixels>(data[2] % 6U)};
  if (!f.valid()) return 0;
  Frame in = picture(f);
  size_t at = 4;
  for (int i = 0; i < f.planes(); ++i) {
    const Plane p = in.edit(static_cast<size_t>(i));
    for (uint32_t y = 0; y < p.rows; ++y)
      for (uint32_t x = 0; x < p.row_bytes; ++x) p.row(y)[x] = at < size ? data[at++] : static_cast<uint8_t>(x * y);
  }
  std::vector<uint8_t> jpeg;
  if (!encode_jpeg(in, data[3] % 100 + 1, jpeg)) std::abort();
  const auto g = jpeg_format(jpeg);
  if (!g || g->width != f.width || g->height != f.height) std::abort();
  Frame out = picture(*g);
  if (!decode_jpeg(jpeg, out)) std::abort();
  return 0;
}
