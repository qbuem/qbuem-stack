// Responses as the client reads them: the result must not depend on how the bytes are split.
#include <qbuem/http/response_parser.hpp>

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <string_view>

namespace {
constexpr size_t kMaxBody = 300;

struct Result {
  qbuem::FetchResponse r;
  std::error_code error;
  bool complete = false;
  bool reusable = false;
};

Result read(std::string_view s, unsigned seed, bool head, bool eof) {
  Result x;
  qbuem::ResponseParser p(x.r, head, kMaxBody);
  while (!s.empty() && !x.error) {
    seed = seed * 1103515245 + 12345;
    const size_t n = seed == 0 ? s.size() : std::min<size_t>(s.size(), 1 + (seed >> 16) % 23);
    x.error = p.feed(std::string(s.substr(0, n)));
    s.remove_prefix(n);
  }
  if (eof && !x.error) x.error = p.end();
  x.complete = p.complete();
  x.reusable = p.reusable();
  return x;
}
} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
  if (size < 2) return 0;
  const bool head = (data[0] & 1) != 0;
  const bool eof = (data[0] & 2) != 0;
  // Headers that are hard to guess, to get to what comes after them.
  constexpr std::string_view kStarts[] = {"", "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n", "HTTP/1.1 200 OK\r\nContent-Length: ",
                                          "HTTP/1.1 100 Continue\r\n\r\nHTTP/1.1 "};
  const std::string all = std::string(kStarts[data[0] >> 2 & 3]) + std::string(reinterpret_cast<const char *>(data) + 2, size - 2);
  const std::string_view s = all;
  Result whole;
  {
    qbuem::ResponseParser p(whole.r, head, kMaxBody);
    whole.error = p.feed(s);
    if (eof && !whole.error) whole.error = p.end();
    whole.complete = p.complete();
    whole.reusable = p.reusable();
  }
  const Result parts = read(s, data[1] + 1U, head, eof);
  if (parts.error != whole.error) std::abort();
  if (whole.error) return 0;
  if (parts.complete != whole.complete || parts.reusable != whole.reusable) std::abort();
  if (whole.r.body().size() > kMaxBody || parts.r.body() != whole.r.body() || parts.r.headers() != whole.r.headers()) std::abort();
  for (const auto &[name, value] : whole.r.headers())
    if (name.empty() || value.find_first_of("\r\n") != value.npos) std::abort();
  return 0;
}
