#include "syntax.hpp"

#include <qbuem/core/awaiters.hpp>
#include <qbuem/core/cancel.hpp>
#include <qbuem/http/fetch.hpp>
#include <qbuem/net/dns.hpp>

#include <algorithm>
#include <array>
#include <cerrno>
#include <sys/socket.h>
#include <sys/uio.h>

namespace qbuem {

using namespace syntax;

namespace {
std::error_code wrong() { return std::make_error_code(std::errc::protocol_error); }
std::error_code too_large() { return std::make_error_code(std::errc::message_size); }
} // namespace

// ── FetchResponse ────────────────────────────────────────────────────────────

std::string_view FetchResponse::header(std::string_view n) const noexcept {
  for (const Field &f : fields_)
    if (ascii_iequals(name(f), n)) return value(f);
  return {};
}

std::vector<std::pair<std::string_view, std::string_view>> FetchResponse::headers() const {
  std::vector<std::pair<std::string_view, std::string_view>> all;
  all.reserve(fields_.size());
  for (const Field &f : fields_) all.emplace_back(name(f), value(f));
  return all;
}

// ── ResponseParser ───────────────────────────────────────────────────────────

/// Collect the header until its end.
std::error_code ResponseParser::head(std::string_view &data) {
  std::string &h = out_->head_;
  const size_t before = h.size();
  const size_t take = std::min(data.size(), kMaxHead - head_bytes_);
  h.append(data.substr(0, take));
  constexpr std::string_view kStart = "HTTP/1.";
  const size_t known = std::min(h.size(), kStart.size());
  if (std::string_view(h).substr(0, known) != kStart.substr(0, known)) return wrong();
  const size_t end = h.find("\r\n\r\n", before > 3 ? before - 3 : 0);
  if (end == std::string::npos) {
    data.remove_prefix(take);
    head_bytes_ += take;
    return head_bytes_ == kMaxHead ? too_large() : std::error_code{};
  }
  data.remove_prefix(end + 4 - before);
  head_bytes_ += end + 4 - before;
  h.resize(end + 4);
  return read_head();
}

std::error_code ResponseParser::read_head() {
  const std::string_view h = out_->head_;
  size_t at = h.find('\n') + 1;
  const std::string_view status = h.substr(0, at - 2);
  // "HTTP/1.1 200 OK". Some servers leave out the text together with the space before it.
  if (h[at - 2] != '\r' || status.size() < 12 || (status[7] != '1' && status[7] != '0') || status[8] != ' ' ||
      (status.size() > 12 && status[12] != ' ') || !all(status, kText))
    return wrong();
  int code = 0;
  for (const char c : status.substr(9, 3)) {
    if (c < '0' || c > '9') return wrong();
    code = code * 10 + (c - '0');
  }
  if (code < 100) return wrong();
  if (code < 200) {
    if (code == 101) return wrong(); // nobody asked for that
    out_->head_.clear();
    return {};
  }

  bool close = false;
  bool keep = false;
  bool chunked = false;
  std::optional<std::string_view> length;
  while (true) {
    const size_t end = h.find('\n', at);
    if (end == at || h[end - 1] != '\r') return wrong();
    const std::string_view one = h.substr(at, end - 1 - at);
    if (one.empty()) break;
    const size_t colon = one.find(':');
    if (colon == std::string_view::npos) return wrong();
    const std::string_view name = one.substr(0, colon);
    const std::string_view value = trim_ows(one.substr(colon + 1));
    if (name.empty() || !all(name, kToken) || !all(value, kText)) return wrong();
    if (out_->fields_.empty()) out_->fields_.reserve(16);
    out_->fields_.push_back({static_cast<uint32_t>(at), static_cast<uint32_t>(name.size()),
                             static_cast<uint32_t>(value.data() - h.data()), static_cast<uint32_t>(value.size())});
    at = end + 1;
    if (ascii_iequals(name, "Content-Length")) {
      if (length && *length != value) return wrong();
      length = value;
    } else if (ascii_iequals(name, "Transfer-Encoding")) {
      if (chunked || !ascii_iequals(value, "chunked")) return wrong();
      chunked = true;
    } else if (ascii_iequals(name, "Connection")) {
      close = close || header_has_token(value, "close");
      keep = keep || header_has_token(value, "keep-alive");
    }
  }
  if (chunked && length) return wrong(); // RFC 9112 §6.3: this may be an attack
  out_->status_ = code;
  reusable_ = !close && (status[7] == '1' || keep);

  if (to_head_ || code == 204 || code == 304) {
    state_ = State::Complete;
  } else if (chunked) {
    state_ = State::ChunkSize;
  } else if (length) {
    if (length->empty()) return wrong();
    for (const char c : *length) {
      if (c < '0' || c > '9') return wrong();
      left_ = left_ * 10 + static_cast<size_t>(c - '0');
      if (left_ > max_body_) return too_large();
    }
    out_->body_.reserve(left_);
    state_ = left_ == 0 ? State::Complete : State::Body;
  } else {
    state_ = State::ToTheEnd;
    reusable_ = false;
    left_ = max_body_;
  }
  return {};
}

std::error_code ResponseParser::append(std::string_view &data) {
  const size_t n = std::min(left_, data.size());
  if (n == 0) return too_large(); // only when it has no length
  out_->body_.append(data.substr(0, n));
  data.remove_prefix(n);
  left_ -= n;
  return {};
}

/// A line between chunks: the size of the next, or a field after the last.
std::error_code ResponseParser::line(std::string_view &data) {
  const size_t end = data.find('\n');
  const std::string_view part = data.substr(0, end);
  if (line_.size() + part.size() > kMaxChunkLine) return wrong();
  line_ += part;
  if (end == std::string_view::npos) {
    data = {};
    return {};
  }
  data.remove_prefix(end + 1);
  if (!line_.ends_with('\r')) return wrong();
  line_.pop_back();
  if (!all(line_, kText)) return wrong();

  if (state_ == State::ChunkEnd) {
    if (!line_.empty()) return wrong();
    state_ = State::ChunkSize;
  } else if (state_ == State::Trailer) {
    if (line_.empty()) state_ = State::Complete;
    head_bytes_ += line_.size() + 2;
    if (head_bytes_ > kMaxHead) return too_large();
  } else {
    size_t size = 0;
    size_t digits = 0;
    for (; digits < line_.size() && hex_digit(line_[digits]) >= 0; ++digits) {
      size = size * 16 + static_cast<size_t>(hex_digit(line_[digits]));
      if (size > max_body_ - out_->body_.size()) return too_large();
    }
    const std::string_view extension = trim_ows(std::string_view(line_).substr(digits));
    if (digits == 0 || (!extension.empty() && extension.front() != ';')) return wrong();
    left_ = size;
    state_ = size == 0 ? State::Trailer : State::Chunk;
  }
  line_.clear();
  return {};
}

std::error_code ResponseParser::feed(std::string_view data) {
  started_ = started_ || !data.empty();
  while (!data.empty()) {
    std::error_code e;
    switch (state_) {
    case State::Head: e = head(data); break;
    case State::Body:
      e = append(data);
      if (left_ == 0) state_ = State::Complete;
      break;
    case State::ToTheEnd: e = append(data); break;
    case State::Chunk:
      e = append(data);
      if (left_ == 0) state_ = State::ChunkEnd;
      break;
    case State::ChunkSize:
    case State::ChunkEnd:
    case State::Trailer: e = line(data); break;
    case State::Complete: // more than the answer: nothing to rely on
      reusable_ = false;
      return {};
    }
    if (e) return e;
  }
  return {};
}

std::error_code ResponseParser::end() noexcept {
  reusable_ = false;
  if (state_ == State::ToTheEnd) state_ = State::Complete;
  return complete() ? std::error_code{} : std::make_error_code(std::errc::connection_reset);
}

// ── Connections ──────────────────────────────────────────────────────────────

namespace detail {

bool FetchStream::is_quiet() const noexcept {
  if (tls) return tls->is_quiet();
  char c = 0;
  // Closed by the server, or something arrived that nobody asked for?
  return ::recv(tcp.fd(), &c, 1, MSG_PEEK | MSG_DONTWAIT) < 0 && would_block(errno);
}

std::optional<FetchStream> FetchPool::take(const std::string &key) {
  const auto it = idle_.find(key);
  if (it == idle_.end()) return std::nullopt;
  auto &list = it->second;
  const auto now = Clock::now();
  std::optional<FetchStream> found;
  while (!found && !list.empty()) {
    Idle last = std::move(list.back()); // the one most likely to be alive
    list.pop_back();
    if (now - last.since < idle_timeout && last.stream.is_quiet()) found = std::move(last.stream);
  }
  return found; // drop_old() removes the list if it stays empty
}

void FetchPool::put(const std::string &key, FetchStream s) {
  const auto now = Clock::now();
  if (now >= next_cleaning_) drop_old(now);
  if (max_per_host == 0) return;
  auto &list = idle_[key];
  if (list.size() >= max_per_host) list.erase(list.begin());
  list.push_back({std::move(s), now});
}

void FetchPool::drop_old(Clock::time_point now) {
  next_cleaning_ = now + std::chrono::seconds(1);
  std::erase_if(idle_, [&](auto &host) {
    std::erase_if(host.second, [&](const Idle &i) { return now - i.since >= idle_timeout; });
    return host.second.empty();
  });
}

size_t FetchPool::size() const noexcept {
  size_t n = 0;
  for (const auto &[key, list] : idle_) n += list.size();
  return n;
}

namespace {

std::string_view name_of(Method m) noexcept {
  switch (m) {
  case Method::Get: return "GET";
  case Method::Post: return "POST";
  case Method::Put: return "PUT";
  case Method::Delete: return "DELETE";
  case Method::Patch: return "PATCH";
  case Method::Options: return "OPTIONS";
  case Method::Head: return "HEAD";
  case Method::Unknown: break;
  }
  return {};
}

/// The request at the moment, which redirects may change.
struct Target {
  ParsedUrl url;
  Method method;
  bool with_body;
  bool same_origin = true;
};

void head_of(std::string &out, const Target &step, const FetchData &data, bool keep_alive) {
  out.clear();
  out.reserve(256);
  out.append(name_of(step.method)).append(" ").append(step.url.path).append(" HTTP/1.1\r\n");
  bool has_host = false;
  for (const auto &[name, value] : data.headers) {
    const bool host = ascii_iequals(name, "Host");
    if (!step.same_origin && (host || ascii_iequals(name, "Authorization") || ascii_iequals(name, "Cookie"))) continue;
    if (!step.with_body && name.size() > 8 && ascii_iequals(std::string_view(name).substr(0, 8), "Content-")) continue;
    has_host = has_host || host;
    out.append(name).append(": ").append(value).append("\r\n");
  }
  if (!has_host) out.append("Host: ").append(step.url.authority()).append("\r\n");
  const bool expects_body = step.method == Method::Post || step.method == Method::Put || step.method == Method::Patch;
  if (step.with_body && (expects_body || !data.body.empty()))
    out.append("Content-Length: ").append(std::to_string(data.body.size())).append("\r\n");
  if (!keep_alive) out.append("Connection: close\r\n");
  out += "\r\n";
}

struct Exchange {
  FetchResponse response;
  std::error_code error;
  bool answered = false; // something came back
  bool reusable = false;
};

/// Sends both, header and body.
struct SendOp {
  std::array<std::string_view, 2> parts;
  ssize_t operator()(int fd) noexcept {
    while (!parts[0].empty() || !parts[1].empty()) {
      std::array<iovec, 2> v{};
      for (size_t i = 0; i < 2; ++i) v[i] = {const_cast<char *>(parts[i].data()), parts[i].size()}; // NOLINT(cppcoreguidelines-pro-type-const-cast)
      msghdr m{};
      m.msg_iov = v.data();
      m.msg_iovlen = 2;
      const ssize_t n = ::sendmsg(fd, &m, MSG_DONTWAIT | kNoSignal);
      if (n < 0) return -1;
      const size_t of_head = std::min(static_cast<size_t>(n), parts[0].size());
      parts[0].remove_prefix(of_head);
      parts[1].remove_prefix(static_cast<size_t>(n) - of_head);
    }
    return 0;
  }
};

Task<std::error_code> send(ITransport &stream, std::string_view head, std::string_view body) {
  std::string together; // in one record if it is small
  if (body.size() <= 16 * 1024) {
    together.append(head).append(body);
    head = together;
    body = {};
  }
  for (std::string_view part : {head, body})
    while (!part.empty()) {
      const auto n = co_await stream.write(std::as_bytes(std::span(part)));
      if (!n) co_return n.error();
      if (*n == 0) co_return std::make_error_code(std::errc::connection_reset);
      part.remove_prefix(*n);
    }
  co_return std::error_code{};
}

/// Read once, and pass it on.
struct ReceiveOp {
  ResponseParser *parser;
  std::error_code *error;
  ssize_t operator()(int fd) const {
    // Emptied before anybody else can use it, so waiting requests need no memory for it.
    static thread_local std::array<char, 64 * 1024> buffer;
    const ssize_t n = ::recv(fd, buffer.data(), buffer.size(), MSG_DONTWAIT);
    if (n > 0) *error = parser->feed({buffer.data(), static_cast<size_t>(n)});
    return n;
  }
};

Task<std::error_code> receive(ITransport &stream, ResponseParser &parser) {
  std::array<char, 16 * 1024> buffer; // NOLINT(cppcoreguidelines-pro-type-member-init): as much as a record has
  const auto n = co_await stream.read(std::as_writable_bytes(std::span(buffer)));
  if (!n) co_return n.error();
  co_return *n == 0 ? parser.end() : parser.feed({buffer.data(), *n});
}

Task<Result<FetchStream>> connect(const ParsedUrl &url, FetchPool *pool) {
  FetchStream stream;
  if (url.scheme == "https") {
    auto s = co_await pool->tls(url.host, url.port);
    if (!s) co_return std::unexpected(s.error());
    stream.tls = std::move(*s);
  } else {
    auto s = co_await connect_tcp(url.host, url.port);
    if (!s) co_return std::unexpected(s.error());
    s->set_nodelay(true);
    stream.tcp = std::move(*s);
  }
  co_return stream;
}

Task<Result<FetchResponse>> run(std::shared_ptr<const FetchData> data, std::shared_ptr<FetchPool> pool) {
  auto url = ParsedUrl::parse(data->url);
  if (!url) co_return std::unexpected(url.error());
  if (data->error || name_of(data->method).empty())
    co_return std::unexpected(data->error ? data->error : std::make_error_code(std::errc::invalid_argument));
  Target step{.url = std::move(*url), .method = data->method, .with_body = true};

  for (int redirects = 0;; ++redirects) {
    if (step.url.scheme != "http" && (step.url.scheme != "https" || !pool || !pool->tls))
      co_return std::unexpected(std::make_error_code(std::errc::protocol_not_supported));
    const std::string key = step.url.scheme + " " + step.url.host + " " + std::to_string(step.url.port);
    const bool repeatable = step.method != Method::Post && step.method != Method::Patch;
    const std::string_view body = step.with_body ? std::string_view(data->body) : std::string_view{};
    Exchange x;
    for (bool again = true; again;) {
      auto stream = pool ? pool->take(key) : std::nullopt;
      again = stream.has_value() && repeatable;
      if (!stream) {
        auto s = co_await connect(step.url, pool.get());
        if (!s) co_return std::unexpected(s.error());
        stream = std::move(*s);
      }
      x = Exchange{};
      head_of(stream->out, step, *data, pool != nullptr);
      // Send the request. A server may answer without reading everything, and close.
      std::error_code broken;
      if (stream->tls) {
        broken = co_await send(*stream->tls, stream->out, body);
      } else {
        const IoResult r = co_await async_try<EventType::Write>(stream->tcp.fd(), SendOp{{stream->out, body}});
        if (r.error != 0) broken = std::error_code(r.error, std::system_category());
      }
      // Read the response.
      ResponseParser parser(x.response, step.method == Method::Head, data->options.max_body);
      while (!parser.complete()) {
        std::error_code e;
        if (stream->tls) {
          e = co_await receive(*stream->tls, parser);
        } else {
          const IoResult r = co_await async_try<EventType::Read>(stream->tcp.fd(), ReceiveOp{&parser, &e});
          if (r.error != 0) e = std::error_code(r.error, std::system_category());
          else if (r.value == 0) e = parser.end();
        }
        if (e) {
          x.error = broken && !parser.started() ? broken : e;
          break;
        }
      }
      x.answered = parser.started();
      x.reusable = !broken && parser.reusable();
      again = again && x.error && !x.answered;
      if (x.reusable && pool) pool->put(key, std::move(*stream));
    }
    if (x.error) co_return std::unexpected(x.error);

    const int status = x.response.status();
    const std::string_view location = x.response.header("Location");
    const bool redirect = status == 301 || status == 302 || status == 303 || status == 307 || status == 308;
    if (!redirect || location.empty() || redirects >= data->options.max_redirects) co_return std::move(x.response);
    auto next = step.url.resolve(location);
    if (!next) co_return std::unexpected(wrong());
    if (!next->same_origin(step.url)) step.same_origin = false; // and stays so
    step.url = std::move(*next);
    if ((status == 303 && step.method != Method::Head) || (status <= 302 && step.method == Method::Post)) {
      step.method = Method::Get;
      step.with_body = false;
    }
  }
}

} // namespace
} // namespace detail

// ── FetchRequest ─────────────────────────────────────────────────────────────

FetchRequest &FetchRequest::header(std::string_view name, std::string_view value) {
  value = trim_ows(value);
  if (name.empty() || !all(name, kToken) || !all(value, kText) || ascii_iequals(name, "Content-Length") ||
      ascii_iequals(name, "Transfer-Encoding") || ascii_iequals(name, "Connection")) {
    data_->error = std::make_error_code(std::errc::invalid_argument);
    return *this;
  }
  for (auto &[n, v] : data_->headers)
    if (ascii_iequals(n, name)) return v = value, *this;
  data_->headers.emplace_back(name, value);
  return *this;
}

Task<Result<FetchResponse>> FetchRequest::send(std::stop_token stop) const {
  auto limit = data_->options.timeout;
  if (limit <= std::chrono::milliseconds(0)) limit = std::chrono::milliseconds::max();
  return detail::give_up(detail::run(data_, pool_), detail::in_nanoseconds(limit), std::move(stop));
}

} // namespace qbuem
