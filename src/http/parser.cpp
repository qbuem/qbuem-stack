#include <qbuem/http/parser.hpp>

#include <algorithm>
#include <array>
#include <cstdint>

namespace qbuem {

namespace {

enum : uint8_t {
  kToken = 1, // tchar, RFC 9110 §5.6.2
  kText = 2,  // allowed in a field value: HTAB, SP, visible, obs-text
  kTarget = 4 // allowed in a request target: visible or obs-text
};

constexpr std::array<uint8_t, 256> kClass = [] {
  std::array<uint8_t, 256> t{};
  for (unsigned c = 0; c < 256; ++c) {
    const bool visible = c > 0x20 && c != 0x7f;
    if (visible) t[c] = kText | kTarget;
    if (c == ' ' || c == '\t') t[c] = kText;
    if ((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
        (c < 0x80 && std::string_view("!#$%&'*+-.^_`|~").find(static_cast<char>(c)) != std::string_view::npos))
      t[c] |= kToken;
  }
  return t;
}();

bool all(std::string_view s, uint8_t what) noexcept {
  uint8_t common = what;
  for (const char c : s) common &= kClass[static_cast<uint8_t>(c)];
  return common != 0;
}

int hex_digit(char c) noexcept {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

constexpr size_t kMaxChunkLine = 1024;

} // namespace

// Request line and header. Returns 0 if they are fine, -1 if the end is missing, else the status
// to answer with. RFC 9112 is applied to the letter where peers that read a message differently
// could be played off against each other.
int HttpParser::parse_head(std::string_view data, Request &req) {
  req.clear();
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
    if (version.size() != 8 || !version.starts_with("HTTP/")) return 400;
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
  req.set_method(string_to_method(method));
  req.set_path(target);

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
    const std::string_view value = trim_ows(line.substr(colon + 1));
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
    if (!req.add_header(name, value)) return 431;
  }
  if (at > MAX_HEADER_SIZE) return 431;
  if (chunked_ && (has_length || http_1_0_)) return 400;

  body_length_ = 0;
  if (has_length) {
    if (length.empty()) return 400;
    for (const char c : length) {
      if (c < '0' || c > '9') return 400;
      body_length_ = body_length_ * 10 + static_cast<size_t>(c - '0');
      if (body_length_ > max_body_) return 413;
    }
  }
  head_size_ = at;
  base_ = data.data();
  return 0;
}

// Take in what has arrived of a chunked body. Same results as parse_head().
int HttpParser::parse_chunks(std::string_view data) {
  for (;;) {
    if (chunk_left_ > 0) {
      const size_t n = std::min(chunk_left_, data.size() - at_);
      chunk_body_.append(data, at_, n);
      at_ += n;
      chunk_left_ -= n;
      if (chunk_left_ > 0) return -1;
      in_chunk_ = true;
    }
    if (in_chunk_) {
      if (data.size() - at_ < 2) return -1;
      if (data[at_] != '\r' || data[at_ + 1] != '\n') return 400;
      at_ += 2;
      in_chunk_ = false;
    }

    const size_t end = data.find('\n', at_);
    if (end == std::string_view::npos) return data.size() - at_ > kMaxChunkLine ? 400 : -1;
    if (end == at_ || data[end - 1] != '\r' || end - at_ > kMaxChunkLine) return 400;
    const std::string_view line = data.substr(at_, end - 1 - at_);
    if (!all(line, kText)) return 400;

    if (last_chunk_) { // the trailer section: skipped, but to its very end
      trailer_size_ += line.size() + 2;
      if (trailer_size_ > MAX_HEADER_SIZE) return 431;
      at_ = end + 1;
      if (line.empty()) return 0;
      continue;
    }

    size_t size = 0;
    size_t digits = 0;
    for (; digits < line.size(); ++digits) {
      const int d = hex_digit(line[digits]);
      if (d < 0) break;
      size = size * 16 + static_cast<size_t>(d);
      if (size > max_body_) return 413;
    }
    const std::string_view extension = trim_ows(line.substr(digits));
    if (digits == 0 || (!extension.empty() && extension.front() != ';')) return 400;
    at_ = end + 1;
    if (chunk_body_.size() + size > max_body_) return 413;
    // Tiny chunks with long extensions would have us buffer far more than the body.
    if (at_ - head_size_ > 16 * 1024 + 16 * (chunk_body_.size() + size)) return 400;
    chunk_left_ = size;
    last_chunk_ = size == 0;
  }
}

std::optional<size_t> HttpParser::parse(std::string_view data, Request &req) {
  if (state_ == State::Complete) return total_;
  if (state_ == State::Error) return std::nullopt;

  int r = 0;
  if (state_ == State::Head) {
    // Read a header that came in pieces again only when its end is there.
    const bool worth_it =
        seen_ == 0 || data.find("\r\n\r\n", seen_ > 3 ? seen_ - 3 : 0) != std::string_view::npos;
    seen_ = data.size();
    r = worth_it ? parse_head(data, req) : -1;
    if (r < 0) return data.size() > MAX_HEADER_SIZE ? fail(431) : std::optional<size_t>(0);
    if (r > 0) return fail(r);
    state_ = State::Body;
    at_ = head_size_;
  }

  if (chunked_) {
    r = parse_chunks(data);
    if (r > 0) return fail(r);
    if (r < 0) return 0;
    total_ = at_;
  } else {
    if (data.size() - head_size_ < body_length_) return 0;
    total_ = head_size_ + body_length_;
  }

  // The buffer has grown and moved since the header was read: so must the views into it.
  if (data.data() != base_) (void)parse_head(data, req);
  req.set_body(chunked_ ? std::string_view(chunk_body_) : data.substr(head_size_, body_length_));
  state_ = State::Complete;
  return total_;
}

void HttpParser::reset() noexcept {
  std::string body = std::move(chunk_body_);
  body.clear();
  if (body.capacity() > 64 * 1024) body = std::string();
  *this = HttpParser(max_body_);
  chunk_body_ = std::move(body);
}

} // namespace qbuem
