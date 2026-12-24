// What clients write into paths and header fields: whatever it is, the answer is right for it.
#include "../src/http/fields.hpp"

#include <qbuem/codec/http1_codec.hpp>
#include <qbuem/crypto/secretbox.hpp>
#include <qbuem/middleware/client_key.hpp>
#include <qbuem/middleware/header_list.hpp>
#include <qbuem/tracing/trace_context.hpp>
#include <qbuem/url.hpp>

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <ranges>
#include <span>
#include <string>
#include <string_view>

using namespace qbuem;
using namespace qbuem::crypto;

namespace {

void check(bool ok) {
  if (!ok) std::abort();
}

bool inside(std::string_view part, std::string_view all) {
  return part.empty() || (part.data() >= all.data() && part.data() + part.size() <= all.data() + all.size());
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
  const std::string_view s(reinterpret_cast<const char *>(data), size);

  // Paths: the same as decoding it first and then looking at each part.
  const std::string path = url_decode(s);
  bool climbs = false;
  for (const auto part : std::views::split(path, '/')) climbs |= std::string_view(part.begin(), part.end()) == "..";
  check(http_fields::climbs_out(s) == climbs);

  // Ranges lie in the file.
  uint64_t total = 0;
  std::memcpy(&total, data, std::min(size, sizeof(total)));
  for (const uint64_t n : {uint64_t{0}, uint64_t{1}, uint64_t{1000}, total, UINT64_MAX}) {
    for (const auto &r : {http_fields::parse_range(s, n), http_fields::parse_range("bytes=" + std::string(s), n)})
      if (r.kind == http_fields::ByteRange::Kind::Part) check(r.size > 0 && r.first < n && r.size <= n - r.first);
  }

  // Tags: a list with the tag matches, in front or behind.
  constexpr std::string_view kTag = "\"a-1\"";
  check(http_fields::etag_matches(std::string(s) + ", W/" + std::string(kTag), kTag));
  check(http_fields::etag_matches(std::string(kTag) + "," + std::string(s), kTag));
  if (s.find("a-1") == std::string_view::npos && s.find('*') == std::string_view::npos) check(!http_fields::etag_matches(s, kTag));

  // What is accepted as a trace is what we would send, but for the version, other flags and what follows.
  if (const auto t = tracing::TraceContext::from_traceparent(s)) {
    check(t->trace_id.is_valid() && t->parent_span_id.is_valid());
    check(t->to_traceparent().substr(2, 51) == s.substr(2, 51));
    check(tracing::TraceContext::from_traceparent(t->to_traceparent())->trace_id == t->trace_id);
  }

  (void)middleware::accepts_encoding(s, "gzip");
  check(middleware::accepts_encoding("gzip," + std::string(s), "gzip"));

  Request req;
  if (req.add_header("X-Forwarded-For", s)) {
    for (const unsigned proxies : {0U, 1U, 2U, 100U}) check(inside(middleware::client_address(req, proxies), s));
  }
  if (req.add_header("Cookie", s)) check(inside(req.cookie("a"), s) && inside(req.cookie(""), s));

  // A box that nobody closed does not open; one that was changed neither.
  const AeadKey key{};
  check(!open_easy(key, std::span(data, size)));
  auto box = *seal_easy(key, s);
  const auto back = open_easy(key, box);
  check(back && std::ranges::equal(*back, std::span(data, size)));
  if (size != 0) {
    box[data[0] % box.size()] ^= static_cast<uint8_t>(data[size - 1] | 1);
    check(!open_easy(key, box));
  }

  // One request after another from one buffer, always further.
  codec::Http1Codec codec;
  BufferView left(data, size);
  while (!left.empty()) {
    const size_t before = left.size();
    Request r;
    if (codec.decode(left, r) != codec::DecodeStatus::Complete) break;
    check(left.size() < before);
    codec.reset();
  }
  return 0;
}
