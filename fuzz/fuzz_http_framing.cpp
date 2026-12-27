// libFuzzer harness: request framing invariants, the properties request smuggling
// breaks. Every accepted request must (a) consume the same bytes no matter what
// follows it, (b) not be accepted from a strict prefix, and (c) keep all views
// inside the input (or the parser's own chunk buffer).
// Build: clang++ -std=c++23 -fsanitize=fuzzer,address,undefined -Iinclude
//          fuzz/fuzz_http_framing.cpp src/http/parser.cpp -o /tmp/fz_framing
#include <qbuem/http/parser.hpp>

#include <cstdint>
#include <cstdlib>
#include <string>

static void require(bool ok) { if (!ok) std::abort(); }

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  const std::string in(reinterpret_cast<const char*>(data), size);
  qbuem::HttpParser parser;
  qbuem::Request req;
  const auto used = parser.parse(in, req);
  if (!used) { require(parser.error_status() >= 400); return 0; }
  require(*used <= in.size());
  if (!parser.is_complete()) return 0;

  const std::string body(req.body());
  if (!parser.is_chunked() && !body.empty())
    require(req.body().data() >= in.data() &&
            req.body().data() + body.size() == in.data() + *used);

  for (const char* tail : {"", "GET / HTTP/1.1\r\nHost: t\r\n\r\n", "\r\n", "0\r\n\r\n", "\0x"}) {
    const std::string again = in.substr(0, *used) + tail;
    qbuem::HttpParser p;
    qbuem::Request r;
    const auto n = p.parse(again, r);
    require(n && *n == *used && p.is_complete() && r.body() == body);
  }
  const std::string cut = in.substr(0, *used - 1);
  qbuem::HttpParser p;
  qbuem::Request r;
  (void)p.parse(cut, r);
  require(!p.is_complete());
  return 0;
}
