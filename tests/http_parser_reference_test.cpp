// The parser of the header looks at each byte once. Here is one that takes it apart line by line, the
// way the RFC is written: both must say the same about everything.

#include <gtest/gtest.h>
#include <qbuem/http/parser.hpp>

#include <algorithm>
#include <random>
#include <string>
#include <string_view>
#include <vector>

using namespace qbuem;

namespace {

enum : uint8_t { kToken = 1, kText = 2, kTarget = 4 };
bool all(std::string_view s, uint8_t what) {
  return std::ranges::all_of(s, [what](char ch) {
    const auto c = static_cast<unsigned char>(ch);
    if (what == kText) return c == '\t' || (c >= 0x20 && c != 0x7f);
    if (what == kTarget) return c > 0x20 && c != 0x7f;
    return c < 0x80 && (std::isalnum(c) != 0 || (c != 0 && std::string_view("!#$%&'*+-.^_`|~").contains(ch)));
  });
}
std::string_view trimmed(std::string_view s) {
  while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
  while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) s.remove_suffix(1);
  return s;
}

struct Reference {
  std::string_view method_;
  std::string_view target_;
  std::vector<std::pair<std::string_view, std::string_view>> fields;
  bool http_1_0_ = false;
  bool chunked_ = false;
  uint64_t body_length_ = 0;
  size_t head_size_ = 0;
  int parse_head(std::string_view data);
};

int Reference::parse_head(std::string_view data) {
  size_t at = data.starts_with("\r\n") ? 2 : 0; // §2.2: an empty line before the request

  // Sets `line` to the next line without its CRLF.
  std::string_view line;
  const auto next_line = [&]() -> int {
    const size_t end = data.find('\n', at);
    if (end == std::string_view::npos) return -1;
    if (end == at || data[end - 1] != '\r') return 400; // a bare LF does not end a line
    line = data.substr(at, end - 1 - at);
    at = end + 1;
    return 0;
  };

  if (const int r = next_line(); r != 0) return r;
  const size_t sp1 = line.find(' ');
  const size_t sp2 = line.rfind(' ');
  if (sp1 == std::string_view::npos || sp1 == sp2) return 400;
  const std::string_view method = line.substr(0, sp1);
  std::string_view target = line.substr(sp1 + 1, sp2 - sp1 - 1);
  const std::string_view version = line.substr(sp2 + 1);
  if (!all(method, kToken) || method.empty() || !all(target, kTarget) || target.empty()) return 400;
  if (version != "HTTP/1.1") {
    const auto is_digit = [&](size_t i) { return version[i] >= '0' && version[i] <= '9'; };
    if (version.size() != 8 || !version.starts_with("HTTP/") || !is_digit(5) || version[6] != '.' || !is_digit(7)) return 400;
    if (version != "HTTP/1.0") return 505;
  }
  http_1_0_ = version == "HTTP/1.0";
  if (target.front() != '/') { // §3.2.2: a server must take the absolute form too
    const size_t scheme = target.find("://");
    if (scheme == 4 || scheme == 5) {
      if (!ascii_iequals(target.substr(0, scheme), scheme == 4 ? "http" : "https")) return 400;
      target.remove_prefix(std::min(target.find_first_of("/?", scheme + 3), target.size()));
      if (target.empty()) target = "/";
    }
  }
  method_ = method;
  target_ = target;

  std::string_view length;
  bool has_length = false;
  bool has_host = false;
  chunked_ = false;
  for (;;) {
    if (const int r = next_line(); r != 0) return r;
    if (line.empty()) break;
    const size_t colon = line.find(':');
    if (colon == std::string_view::npos) return 400;
    const std::string_view name = line.substr(0, colon);
    const std::string_view value = trimmed(line.substr(colon + 1));
    // §5.1: no space in or after a name. That includes folded lines.
    if (name.empty() || !all(name, kToken) || !all(value, kText)) return 400;
    switch (name.size()) {
    case 4:
      if (!ascii_iequals(name, "Host")) break;
      if (has_host) return 400;
      has_host = true;
      break;
    case 14: // §6.3: two lengths are two opinions about where the request ends
      if (!ascii_iequals(name, "Content-Length")) break;
      if (has_length) return 400;
      has_length = true;
      length = value;
      break;
    case 17:
      if (!ascii_iequals(name, "Transfer-Encoding")) break;
      if (chunked_) return 400;
      if (!ascii_iequals(value, "chunked")) return 501; // a body we cannot delimit
      chunked_ = true;
      break;
    default: break;
    }
    if (fields.size() == 64) return 431;
    fields.emplace_back(name, value);
  }
  if (at > HttpParser::MAX_HEADER_SIZE) return 431;
  if (chunked_ && (has_length || http_1_0_)) return 400;

  body_length_ = 0;
  if (has_length) {
    if (length.empty()) return 400;
    for (const char c : length) {
      if (c < '0' || c > '9') return 400;
      if (body_length_ > UINT64_MAX / 100) return 400;
      body_length_ = body_length_ * 10 + static_cast<uint64_t>(c - '0');
    }
  }
  head_size_ = at;
  return 0;
}


void compare(const std::string &text) {
  Reference expected;
  const int status = expected.parse_head(text);
  // In memory of exactly this size, so that ASan sees a read behind it.
  const std::vector<char> exact(text.begin(), text.end());
  HttpParser parser(1 << 20);
  Request req;
  const auto r = parser.parse({exact.data(), exact.size()}, req);
  SCOPED_TRACE(testing::PrintToString(text));
  if (status > 0) {
    ASSERT_FALSE(r.has_value());
    ASSERT_EQ(parser.error_status(), status);
    return;
  }
  if (status < 0) {
    if (text.size() > HttpParser::MAX_HEADER_SIZE) return;
    ASSERT_TRUE(r.has_value());
    ASSERT_EQ(*r, 0U);
    ASSERT_FALSE(parser.headers_complete());
    return;
  }
  if (expected.body_length_ > (1U << 20)) {
    ASSERT_EQ(parser.error_status(), 413);
    return;
  }
  if (parser.error_status() != 0) { // of the body
    ASSERT_TRUE(expected.chunked_);
    return;
  }
  ASSERT_TRUE(parser.headers_complete());
  ASSERT_EQ(parser.head_size(), expected.head_size_);
  ASSERT_EQ(parser.is_http_1_0(), expected.http_1_0_);
  ASSERT_EQ(parser.is_chunked(), expected.chunked_);
  ASSERT_EQ(req.method(), string_to_method(expected.method_));
  ASSERT_EQ(req.path(), expected.target_.substr(0, expected.target_.find('?')));
  for (const auto &[name, value] : expected.fields) {
    const auto first = std::ranges::find_if(expected.fields, [&](const auto &f) { return ascii_iequals(f.first, name); });
    ASSERT_EQ(req.header(name), first->second);
  }
}

const std::vector<std::string> &seeds() {
  static const std::vector<std::string> all{
      "GET / HTTP/1.1\r\nHost: a\r\n\r\n",
      "\r\nGET /path/that/is/longer/than/sixteen?q=1&r=%20 HTTP/1.1\r\nHost: example.com:8080\r\nAccept: text/html, "
      "application/xhtml+xml;q=0.9\t, */*;q=0.8  \r\nX-Empty:\r\nX-Blank: \t \r\nCookie: a=b; c=\xc3\xa9\r\n\r\n",
      "POST http://host/x HTTP/1.0\r\nContent-Length: 5\r\n\r\nhello",
      "POST /c HTTP/1.1\r\nhost: b\r\ntransfer-encoding: Chunked\r\n\r\n3\r\nabc\r\n0\r\n\r\n",
      "OPTIONS * HTTP/1.1\r\nHost: x\r\n\r\n",
      "PUT https://h HTTP/1.1\r\nHost: x\r\nContent-Length: 0\r\nTransfer-Encoding: gzip\r\n\r\n",
      "GET / HTTP/2.0\r\n\r\n",
  };
  return all;
}

TEST(HttpParserReference, EveryPrefix) {
  for (const auto &seed : seeds())
    for (size_t n = 0; n <= seed.size(); ++n) compare(seed.substr(0, n));
}

// Each byte value at each place: replaced and put in.
TEST(HttpParserReference, EveryByteEverywhere) {
  for (const auto &seed : seeds()) {
    for (size_t at = 0; at < seed.size(); ++at) {
      for (int c = 0; c < 256; ++c) {
        std::string text = seed;
        text[at] = static_cast<char>(c);
        compare(text);
        text = seed;
        text.insert(at, 1, static_cast<char>(c));
        compare(text);
        if (HasFatalFailure()) return;
      }
    }
  }
}

TEST(HttpParserReference, Random) {
  std::mt19937 rng(2026);
  const std::vector<std::string> pieces{"\r\n", "\r", "\n", " ", "\t", ":", "Host: x\r\n", "Content-Length: 3\r\n", "Content-Length: 99999999999999999999\r\n",
                                        "Transfer-Encoding: chunked\r\n", "\r\n\r\n", "HTTP/1.1", "HTTP/1.0", std::string(17, 'a'), std::string(1, '\0'), "\x7f", "http://"};
  for (int i = 0; i < 60'000; ++i) {
    std::string text = seeds()[rng() % seeds().size()];
    for (unsigned k = 0; k <= rng() % 3; ++k) {
      const size_t at = rng() % (text.size() + 1);
      const auto &piece = pieces[rng() % pieces.size()];
      if (rng() % 3 == 0) text.erase(at, rng() % 12);
      else text.insert(at, piece);
    }
    compare(text);
    if (HasFatalFailure()) return;
  }
}

} // namespace
