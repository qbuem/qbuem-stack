// Anything instead of what an encoder gives: the file must still have a sound structure.
#include <qbuem/video/record.hpp>

#include <cstdlib>
#include <string>
#include <unistd.h>

using namespace qbuem::video;

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
  if (size < 2) return 0;
  static const std::string path = "/tmp/qbuem-fuzz-" + std::to_string(::getpid()) + ".mp4";
  ::unlink(path.c_str());
  auto file = Mp4File::create(path, static_cast<Codec>(data[0] % 6), 64, 48);
  if (!file) std::abort();
  // Pictures: a byte with what it is, one with the size, and so many bytes.
  std::chrono::microseconds t{0};
  uint64_t taken = 0;
  for (size_t at = 1; at + 2 <= size;) {
    const bool key = (data[at] & 1U) != 0;
    t += std::chrono::milliseconds(data[at] >> 1U) * 5 - std::chrono::milliseconds(20);
    const size_t n = std::min<size_t>(data[at + 1], size - at - 2);
    // Memory of its own, so that a look beyond its end is noticed.
    const auto picture = std::make_shared<const std::vector<uint8_t>>(data + at + 2, data + at + 2 + n);
    if ((*file)->write(*picture, t, key, picture)) ++taken;
    at += 2 + n;
  }
  if (!(*file)->finish() || (*file)->pictures() != taken) std::abort();
  ::unlink(path.c_str());
  return 0;
}
