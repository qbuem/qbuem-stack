// Files with pictures: the first byte tells which kind.
#include <qbuem/video/source.hpp>

#include <cstdio>
#include <cstdlib>
#include <unistd.h>

using namespace qbuem::video;

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
  if (size < 1) return 0;
  std::FILE *file = std::tmpfile();
  if (file == nullptr) return 0;
  const int fd = ::dup(::fileno(file));
  (void)std::fclose(file);
  if (::write(fd, data + 1, size - 1) != static_cast<ssize_t>(size - 1)) std::abort();
  (void)::lseek(fd, 0, SEEK_SET);
  // Large pictures need memory, but no other code.
  const auto r = data[0] % 2 == 0 ? read_y4m(fd, 2) : read_mjpeg(fd, 30, 2);
  if (!r) return 0;
  int first = 0;
  for (int round = 0; round < 2; ++round) {
    int n = 0;
    while (true) {
      const auto f = (*r)->read();
      if (!f || !*f) break;
      if (f->format() != (*r)->format()) std::abort();
      ++n;
    }
    if (round == 1 && n != first) std::abort(); // the same again
    first = n;
    if (!(*r)->rewind()) std::abort();
  }
  return 0;
}
