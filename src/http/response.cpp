#include <qbuem/http/response.hpp>
#include <qbuem/core/awaiters.hpp>   // qbuem::WriteAll (mid-handler socket flush)
#include <qbuem/http/request.hpp>     // ascii_iequals
#include <algorithm>
#include <array>
#include <charconv>
#include <cstdio>
#include <functional>

namespace qbuem {

Response &Response::status(int code) {
  status_code_ = code;
  return *this;
}

namespace {

// tchar of RFC 9110 §5.6.2
constexpr bool is_token(std::string_view s) noexcept {
  for (const char c : s) {
    const bool ok = (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                    std::string_view("!#$%&'*+-.^_`|~").find(c) != std::string_view::npos;
    if (!ok) return false;
  }
  return !s.empty();
}

// Position of the line of `key` in a block of "Name: value\r\n" lines, or npos. `end` is where it ends.
size_t find_field(std::string_view fields, std::string_view key, size_t &end) noexcept {
  for (size_t at = 0; at < fields.size(); at = end) {
    end = fields.find('\n', at) + 1; // every line has one
    if (at + key.size() < end && fields[at + key.size()] == ':' &&
        ascii_iequals(fields.substr(at, key.size()), key))
      return at;
  }
  return std::string_view::npos;
}

// Append text as part of a field: nothing in it can end the line.
void append_text(std::string &out, std::string_view text) {
  const size_t at = out.size();
  out += text;
  for (size_t i = at; i < out.size(); ++i)
    if (out[i] == '\r' || out[i] == '\n' || out[i] == '\0') out[i] = ' ';
}

void append_number(std::string &out, uint64_t n) {
  std::array<char, 20> digits; // NOLINT(cppcoreguidelines-pro-type-member-init)
  const auto end = std::to_chars(digits.data(), digits.data() + digits.size(), n).ptr;
  out.append(digits.data(), end);
}

// The library derives these from the body. A second, different one is request smuggling.
bool is_framing(std::string_view key) noexcept {
  return ascii_iequals(key, "Content-Length") || ascii_iequals(key, "Transfer-Encoding");
}

} // namespace

void Response::append_field(std::string_view key, std::string_view value) {
  // Either may be a part of fields_: a value read with get_header().
  const auto inside = [this](std::string_view s) {
    return std::less_equal<>{}(fields_.data(), s.data()) && std::less<>{}(s.data(), fields_.data() + fields_.size());
  };
  if (inside(key) || inside(value)) {
    append_field(std::string(key), std::string(value));
    return;
  }
  fields_ += key;
  fields_ += ": ";
  append_text(fields_, value);
  fields_ += "\r\n";
}

Response &Response::header(std::string_view key, std::string_view value) {
  if (!is_token(key) || is_framing(key)) return *this;
  size_t end = 0;
  const size_t at = ascii_iequals(key, "Set-Cookie") ? std::string::npos : find_field(fields_, key, end);
  if (at == std::string::npos) {
    append_field(key, value);
    return *this;
  }
  append_field(key, value); // before the old line goes: `value` may point into it
  fields_.erase(at, end - at);
  return *this;
}

Response &Response::add_header(std::string_view key, std::string_view value) {
  if (is_token(key) && !is_framing(key)) append_field(key, value);
  return *this;
}

std::string_view Response::get_header(std::string_view key) const noexcept {
  size_t end = 0;
  const size_t at = find_field(fields_, key, end);
  if (at == std::string::npos) return {};
  const size_t value = at + key.size() + 2; // ": "
  return std::string_view(fields_).substr(value, end - 2 - value);
}

Response &Response::body(std::string_view b) {
  body_.assign(b);
  return *this;
}

void Response::clear() noexcept {
  // Buffers that one large response has blown up are not worth keeping.
  constexpr size_t kKeep = 64 * 1024;
  for (std::string *s : {&fields_, &body_, &sendfile_path_, &chunk_buf_, &trailers_}) {
    if (s->capacity() > kKeep) *s = std::string();
    else s->clear();
  }
  status_code_ = 200;
  sendfile_size_ = 0;
  chunked_ = ended_ = false;
  stream_fd_ = -1;
  header_sent_ = streamed_ = stream_ended_ = false;
  streamed_bytes_ = 0;
}

// ── Chunked transfer encoding ─────────────────────────────────────────────────

Response &Response::chunk(std::string_view data) {
  if (data.empty() || ended_) return *this;
  // Chunked framing: "<hex-size>\r\n<data>\r\n"
  std::array<char, 16> sz{};
  int  n = std::snprintf(sz.data(), sz.size(), "%zx\r\n", data.size());
  chunk_buf_.append(sz.data(), static_cast<size_t>(n));
  chunk_buf_.append(data);
  chunk_buf_ += "\r\n";
  return *this;
}

Response &Response::end_chunks() {
  chunked_ = true;
  if (ended_) return *this;
  ended_ = true;
  chunk_buf_ += "0\r\n"; // encode_trailers() has what comes after it
  return *this;
}

// ── Streaming (flush-on-suspend) ──────────────────────────────────────────────

Task<void> Response::flush() {
  if (stream_fd_ < 0) co_return; // buffered mode → unchanged behavior
  std::string out;
  if (!header_sent_) {
    chunked_ = true;                 // announce Transfer-Encoding: chunked
    out = serialize_header();        // status line + headers + chunked framing line
    header_sent_ = true;
    streamed_ = true;                // → App::listen skips the post-handler send
  }
  out += chunk_buf_;                 // accumulated "<hex>\r\n<data>\r\n" frames
  chunk_buf_.clear();
  if (out.empty()) co_return;
  bool ok = co_await WriteAll{stream_fd_, out.data(), out.size()};
  if (ok) streamed_bytes_ += out.size();
  else    stream_fd_ = -1;           // socket dead → further flushes become no-ops
  co_return;
}

Task<void> Response::flush_end() {
  if (stream_fd_ < 0) co_return;
  std::string out;
  if (!header_sent_) {               // close without ever flushing → still valid
    chunked_ = true;
    out = serialize_header();
    header_sent_ = true;
    streamed_ = true;
  }
  end_chunks();
  out += chunk_buf_;
  chunk_buf_.clear();
  out += encode_trailers();
  bool ok = co_await WriteAll{stream_fd_, out.data(), out.size()};
  if (ok) {
    streamed_bytes_ += out.size();
    stream_ended_ = true;
  }
  stream_fd_ = -1;
  co_return;
}

// ── HTTP Trailers (RFC 7230 §4.1.2) ──────────────────────────────────────────

Response &Response::trailer(std::string_view key, std::string_view value) {
  if (!chunked_) return *this; // trailers only meaningful with chunked encoding

  if (!is_token(key) || is_framing(key)) return *this;

  // Announce trailer names in the Trailer: header so clients can prepare.
  std::string names(get_header("Trailer"));
  if (!names.empty()) names += ", ";
  names += key;
  header("Trailer", names);

  trailers_ += key;
  trailers_ += ": ";
  append_text(trailers_, value);
  trailers_ += "\r\n";
  return *this;
}

std::string Response::encode_trailers() const { return trailers_ + "\r\n"; }

Response &Response::set_cookie(std::string_view name, std::string_view value,
                                const CookieOptions& opts) {
  fields_ += "Set-Cookie: ";
  append_text(fields_, name);
  fields_ += '=';
  append_text(fields_, value);
  const auto attribute = [this](std::string_view label, std::string_view v) {
    if (v.empty()) return;
    fields_ += label;
    append_text(fields_, v);
  };
  attribute("; Path=", opts.path);
  attribute("; Domain=", opts.domain);
  if (opts.max_age >= 0) {
    fields_ += "; Max-Age=";
    append_number(fields_, static_cast<uint64_t>(opts.max_age));
  }
  attribute("; SameSite=", opts.same_site);
  if (opts.secure) fields_ += "; Secure";
  if (opts.http_only) fields_ += "; HttpOnly";
  fields_ += "\r\n";
  return *this;
}

void Response::append_header(std::string &out, int64_t length, std::string_view extra) const {
  out.reserve(out.size() + 96 + fields_.size() + extra.size());
  if (status_code_ == 200) {
    out += "HTTP/1.1 200 OK\r\n";
  } else {
    out += "HTTP/1.1 ";
    append_number(out, static_cast<uint64_t>(std::clamp(status_code_, 100, 999)));
    out += ' ';
    out += reason_phrase(status_code_);
    out += "\r\n";
  }
  out += fields_;
  out += extra;
  if (chunked_ && may_have_body()) {
    out += "Transfer-Encoding: chunked\r\n";
  } else if (length >= 0 && may_have_body()) {
    out += "Content-Length: ";
    append_number(out, static_cast<uint64_t>(length));
    out += "\r\n";
  }
  out += "\r\n";
}

std::string Response::serialize_header() const {
  std::string out;
  append_header(out, static_cast<int64_t>(sendfile_path_.empty() ? body_.size() : sendfile_size_));
  return out;
}

std::string Response::serialize() const {
  std::string out = serialize_header();
  if (!may_have_body()) return out;
  if (!chunked_) return out += body_;
  out += chunk_buf_;
  if (ended_) out += encode_trailers();
  return out;
}

Response &Response::sendfile_path(std::string_view path, size_t size) {
  sendfile_path_ = std::string(path);
  sendfile_size_ = size;
  return *this;
}

std::string_view reason_phrase(int status) noexcept {
  switch (status) {
  case 100: return "Continue";
  case 101: return "Switching Protocols";
  case 103: return "Early Hints";
  case 200: return "OK";
  case 201: return "Created";
  case 202: return "Accepted";
  case 203: return "Non-Authoritative Information";
  case 204: return "No Content";
  case 205: return "Reset Content";
  case 206: return "Partial Content";
  case 300: return "Multiple Choices";
  case 301: return "Moved Permanently";
  case 302: return "Found";
  case 303: return "See Other";
  case 304: return "Not Modified";
  case 307: return "Temporary Redirect";
  case 308: return "Permanent Redirect";
  case 400: return "Bad Request";
  case 401: return "Unauthorized";
  case 402: return "Payment Required";
  case 403: return "Forbidden";
  case 404: return "Not Found";
  case 405: return "Method Not Allowed";
  case 406: return "Not Acceptable";
  case 407: return "Proxy Authentication Required";
  case 408: return "Request Timeout";
  case 409: return "Conflict";
  case 410: return "Gone";
  case 411: return "Length Required";
  case 412: return "Precondition Failed";
  case 413: return "Content Too Large";
  case 414: return "URI Too Long";
  case 415: return "Unsupported Media Type";
  case 416: return "Range Not Satisfiable";
  case 417: return "Expectation Failed";
  case 421: return "Misdirected Request";
  case 422: return "Unprocessable Content";
  case 425: return "Too Early";
  case 426: return "Upgrade Required";
  case 428: return "Precondition Required";
  case 429: return "Too Many Requests";
  case 431: return "Request Header Fields Too Large";
  case 451: return "Unavailable For Legal Reasons";
  case 500: return "Internal Server Error";
  case 501: return "Not Implemented";
  case 502: return "Bad Gateway";
  case 503: return "Service Unavailable";
  case 504: return "Gateway Timeout";
  case 505: return "HTTP Version Not Supported";
  case 507: return "Insufficient Storage";
  case 511: return "Network Authentication Required";
  default:  return "Unknown";
  }
}

} // namespace qbuem
