// URLs. What parse() accepts must be safe to put into a request, and must mean the same when it
// is written down and read again.
#include <qbuem/http/url.hpp>

#include <cstdint>
#include <cstdlib>
#include <string_view>

static void check(const qbuem::Result<qbuem::ParsedUrl> &u) {
  if (!u) return;
  if (u->host.empty() || u->port == 0 || u->path.empty() || u->path[0] != '/') std::abort();
  for (const char c : u->host + u->path)
    if (c <= ' ' || c == 0x7f) std::abort();
  const auto again = qbuem::ParsedUrl::parse(u->scheme + "://" + u->authority() + u->path);
  if (!again || !again->same_origin(*u) || again->path != u->path) std::abort();
}

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
  const std::string_view s(reinterpret_cast<const char *>(data), size);
  check(qbuem::ParsedUrl::parse(s));
  const size_t half = s.find('\n');
  static const auto base = *qbuem::ParsedUrl::parse("http://a:81/b/c/d;p?q");
  if (const auto u = qbuem::ParsedUrl::parse(s.substr(0, half)); u && half != s.npos) check(u->resolve(s.substr(half + 1)));
  const auto r = base.resolve(s);
  check(r);
  if (r && (r->path + "/").find("/../") < r->path.find('?')) std::abort();
  return 0;
}
