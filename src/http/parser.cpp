#include "syntax.hpp"

#include <qbuem/http/parser.hpp>

#include <algorithm>
#include <cstdint>

namespace qbuem {

using namespace syntax;

// Request line and header. Returns 0 if they are fine, -1 if the end is missing, else the status
// to answer with. RFC 9112 is applied to the letter where peers that read a message differently
// could be played off against each other.
int HttpParser::parse_head(std::string_view data, Request &req) {
  req.clear();
  size_t at = data.starts_with("\r\n") ? 2 : 0; // §2.2: an empty line before the request

  const char *const end = data.data() + data.size();
  const char *p = data.data() + at; // every byte is looked at once
  const char *line = p;
  // What is wrong with a line counts when all of it is there.
  const auto wrong = [&](int status) { return std::find(line, end, '\n') == end ? -1 : status; };
  // At the end of a line? Else it is wrong, or more has to come: a bare LF or CR does not end one.
  const auto at_crlf = [&] { return end - p >= 2 && p[0] == '\r' && p[1] == '\n'; };
  const auto text = [](const char *from, const char *to) { return std::string_view(from, static_cast<size_t>(to - from)); };

  p = skip<kToken>(p, end);
  const std::string_view method = text(line, p);
  if (method.empty() || p == end || *p != ' ') return wrong(400);
  const char *const target_at = ++p;
  p = skip<kTarget>(p, end);
  std::string_view target = text(target_at, p);
  if (target.empty() || p == end || *p != ' ') return wrong(400);
  const char *const version_at = ++p;
  p = skip<kText>(p, end);
  const std::string_view version = text(version_at, p);
  if (!at_crlf()) return wrong(400);
  if (version != "HTTP/1.1") {
    const auto is_digit = [&](size_t i) { return version[i] >= '0' && version[i] <= '9'; };
    if (version.size() != 8 || !version.starts_with("HTTP/") || !is_digit(5) || version[6] != '.' || !is_digit(7)) return 400;
    if (version != "HTTP/1.0") return 505;
  }
  p += 2;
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
    line = p;
    if (at_crlf()) break;
    p = skip<kToken>(p, end);
    const std::string_view name = text(line, p);
    // §5.1: no space in or after a name. That includes folded lines.
    if (name.empty() || p == end || *p != ':') return wrong(400);
    ++p;
    while (p != end && (*p == ' ' || *p == '\t')) ++p;
    const char *const value_at = p;
    p = skip<kText>(p, end);
    if (!at_crlf()) return wrong(400);
    const char *value_end = p;
    while (value_end != value_at && (value_end[-1] == ' ' || value_end[-1] == '\t')) --value_end;
    const std::string_view value = text(value_at, value_end);
    p += 2;
    switch (name.size()) {
    case 4:
      if (!ascii_iequals(name, "Host")) break;
      if (has_host) return 400;
      has_host = true;
      if (value.find_first_of("/?#@\\,\"<> \t") != std::string_view::npos) return 400; // nor one that is none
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
  at = static_cast<size_t>(p + 2 - data.data());
  if (at > MAX_HEADER_SIZE) return 431;
  if (chunked_ && (has_length || http_1_0_)) return 400;
  if (!has_host && !http_1_0_) return 400; // §3.2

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
  base_ = data.data();
  return 0;
}

HttpBodyReader HttpBodyReader::chunked() noexcept {
  HttpBodyReader r;
  r.chunked_ = true;
  r.complete_ = false;
  return r;
}

int HttpBodyReader::next(std::string_view &data, std::string_view &part) {
  part = {};
  while (!complete_) {
    if (left_ > 0) {
      part = data.substr(0, static_cast<size_t>(std::min<uint64_t>(left_, data.size())));
      data.remove_prefix(part.size());
      left_ -= part.size();
      if (left_ == 0) {
        complete_ = !chunked_;
        in_chunk_ = chunked_;
      }
      return 0;
    }
    if (in_chunk_) {
      if (!data.empty() && data[0] != '\r') return 400;
      if (data.size() < 2) return 0;
      if (data[1] != '\n') return 400;
      data.remove_prefix(2);
      in_chunk_ = false;
    }

    const size_t end = data.find('\n');
    if (end == std::string_view::npos) return data.size() > kMaxChunkLine ? 400 : 0;
    if (end == 0 || data[end - 1] != '\r' || end > kMaxChunkLine) return 400;
    const std::string_view line = data.substr(0, end - 1);
    if (!all(line, kText)) return 400;
    data.remove_prefix(end + 1);

    if (last_chunk_) { // the trailer section: skipped, but to its very end
      trailer_size_ += line.size() + 2;
      if (trailer_size_ > HttpParser::MAX_HEADER_SIZE) return 431;
      complete_ = line.empty();
      continue;
    }

    uint64_t size = 0;
    size_t digits = 0;
    for (; digits < line.size(); ++digits) {
      const int d = hex_digit(line[digits]);
      if (d < 0) break;
      if (size >> 56U != 0) return 413;
      size = size * 16 + static_cast<uint64_t>(d);
    }
    const std::string_view extension = trim_ows(line.substr(digits));
    if (digits == 0 || (!extension.empty() && extension.front() != ';')) return 400;
    // Tiny chunks with long extensions would have us read far more than the body.
    if (body_ > UINT64_MAX / 32 - size) return 413;
    body_ += size;
    around_ += end + 3;
    if (around_ > 16 * 1024 + 16 * body_) return 400;
    left_ = size;
    last_chunk_ = size == 0;
  }
  return 0;
}

// Take in what has arrived of a chunked body. Same results as parse_head().
int HttpParser::parse_chunks(std::string_view data) {
  data.remove_prefix(at_);
  for (;;) {
    const size_t before = data.size();
    std::string_view part;
    const int r = chunks_.next(data, part);
    at_ += before - data.size();
    if (r != 0) return r;
    // Refuse what is too large when it is announced.
    if (part.size() + chunks_.left() > max_body_ - chunk_body_.size()) return 413;
    chunk_body_ += part;
    if (chunks_.is_complete()) return 0;
    if (part.empty() && (chunks_.left() == 0 || data.empty())) return -1;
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
    if (body_length_ > max_body_) return fail(413);
    state_ = State::Body;
    at_ = head_size_;
    chunks_ = HttpBodyReader::chunked();
  }

  if (chunked_) {
    r = parse_chunks(data);
    if (r > 0) return fail(r);
    if (r < 0) return 0;
    total_ = at_;
  } else {
    if (data.size() - head_size_ < body_length_) return 0;
    total_ = head_size_ + static_cast<size_t>(body_length_);
  }

  // The buffer has grown and moved since the header was read: so must the views into it.
  if (data.data() != base_) (void)parse_head(data, req);
  req.set_body(chunked_ ? std::string_view(chunk_body_) : data.substr(head_size_, static_cast<size_t>(body_length_)));
  state_ = State::Complete;
  return total_;
}

void HttpParser::reset() noexcept {
  if (chunk_body_.capacity() > 64 * 1024) chunk_body_ = std::string();
  else chunk_body_.clear();
  state_ = State::Head;
  chunked_ = http_1_0_ = false;
  error_status_ = 0;
  seen_ = head_size_ = total_ = at_ = 0;
  body_length_ = 0;
  base_ = nullptr; // chunks_ is set when the next body begins
}

} // namespace qbuem
