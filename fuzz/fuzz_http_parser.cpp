// The request parser must come to the same result however the bytes arrive, wherever the buffer
// is: compares parsing all at once with parsing pieces of random sizes in a buffer that moves.
#include <qbuem/http/parser.hpp>
#include <qbuem/http/request.hpp>

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <string>
#include <string_view>

namespace {
void require(bool ok) {
  if (!ok) std::abort();
}

std::string describe(const qbuem::Request &r) {
  std::string s = std::to_string(static_cast<int>(r.method()));
  s.append("|").append(r.path()).append("|").append(r.query_string()).append("|").append(r.body());
  for (const std::string_view h : {"Host", "Content-Length", "Transfer-Encoding", "Connection", "Cookie", "X"})
    s.append("|").append(r.header(h));
  return s;
}
} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
  if (size < 2) return 0;
  uint32_t seed = data[0] | static_cast<uint32_t>(data[1]) << 8;
  const std::string_view in(reinterpret_cast<const char *>(data) + 2, size - 2);

  qbuem::HttpParser whole(4096);
  qbuem::Request a;
  const auto ra = whole.parse(in, a);
  const std::string da = whole.is_complete() ? describe(a) : std::string();

  qbuem::HttpParser pieces(4096);
  qbuem::Request b;
  size_t at = 0;
  std::optional<size_t> rb = size_t{0};
  std::unique_ptr<char[]> buffer; // exactly as large as the data, so ASan sees reads behind it
  while (at < in.size() && rb && !pieces.is_complete()) {
    seed = seed * 1103515245U + 12345U;
    at = std::min(in.size(), at + 1 + (seed >> 16) % ((seed & 0x100) != 0 ? 3 : 200));
    auto next = std::make_unique<char[]>(at);
    std::copy_n(in.data(), at, next.get());
    buffer = std::move(next);
    rb = pieces.parse({buffer.get(), at}, b);
  }
  if (whole.is_complete()) {
    require(rb.has_value() && pieces.is_complete() && *ra == *rb);
    require(describe(b) == da);
    require(a.body().size() <= 4096);
  } else if (!ra) {
    // Seen earlier or later, but never accepted.
    require(!pieces.is_complete());
    require(whole.error_status() >= 400 && whole.error_status() < 600);
  } else {
    require(rb.has_value() && !pieces.is_complete());
  }
  return 0;
}
