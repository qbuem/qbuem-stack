#include "syntax.hpp"

#include <qbuem/http/http2.hpp>

#include <algorithm>
#include <charconv>
#include <cstring>
#include <utility>

namespace qbuem {

namespace {

enum Type : uint8_t {
  kData = 0,
  kHeaders = 1,
  kPriority = 2,
  kReset = 3,
  kSettings = 4,
  kPush = 5,
  kPing = 6,
  kGoAway = 7,
  kWindowUpdate = 8,
  kContinuation = 9,
};
enum Flag : uint8_t { kAck = 0x1, kEndStream = 0x1, kEndHeaders = 0x4, kPadded = 0x8, kHasPriority = 0x20 };
enum Setting : uint16_t {
  kTableSize = 1,
  kEnablePush = 2,
  kMaxStreams = 3,
  kInitialWindow = 4,
  kMaxFrame = 5,
  kMaxHeaderList = 6,
};

constexpr int64_t kMaxWindow = 0x7FFFFFFF;
constexpr size_t kHeaderSize = 9;
constexpr uint32_t kNuisanceLimit = 1000;

uint32_t read32(const uint8_t *p) noexcept {
  return uint32_t{p[0]} << 24U | uint32_t{p[1]} << 16U | uint32_t{p[2]} << 8U | p[3];
}
uint32_t read31(const uint8_t *p) noexcept { return read32(p) & 0x7FFFFFFFU; }
void put32(std::string &out, uint32_t v) {
  const std::array<char, 4> b{static_cast<char>(v >> 24U), static_cast<char>(v >> 16U), static_cast<char>(v >> 8U),
                              static_cast<char>(v)};
  out.append(b.data(), b.size());
}
void put_setting(std::string &out, Setting id, uint32_t value) {
  out += static_cast<char>(id >> 8U);
  out += static_cast<char>(id);
  put32(out, value);
}

/// tchar of RFC 9110 §5.6.2 without capital letters.
constexpr std::array<bool, 256> kNameChars = [] {
  std::array<bool, 256> t{};
  for (const char c : std::string_view("!#$%&'*+-.^_`|~0123456789abcdefghijklmnopqrstuvwxyz")) t[static_cast<uint8_t>(c)] = true;
  return t;
}();
bool is_name(std::string_view s) noexcept {
  return !s.empty() && std::ranges::all_of(s, [](char c) { return kNameChars[static_cast<uint8_t>(c)]; });
}
/// RFC 9110 §5.5: no control characters but the tab, and no space around it.
bool is_value(std::string_view s) noexcept {
  if (s.empty()) return true;
  if (s.front() == ' ' || s.front() == '\t' || s.back() == ' ' || s.back() == '\t') return false;
  return std::ranges::all_of(s, [](char c) {
    const auto u = static_cast<uint8_t>(c);
    return (u >= 0x20 && u != 0x7F) || u == '\t';
  });
}
bool is_connection_specific(std::string_view n) noexcept {
  return n == "connection" || n == "keep-alive" || n == "proxy-connection" || n == "transfer-encoding" || n == "upgrade";
}

} // namespace

Http2Session::Http2Session(Http2Events &events, const Http2Limits &limits) : events_(events), limits_(limits) {
  frame_header(18, kSettings, 0, 0);
  put_setting(out_, kMaxStreams, limits_.max_streams);
  put_setting(out_, kInitialWindow, limits_.stream_window);
  put_setting(out_, kMaxHeaderList, limits_.max_header_bytes);
  if (limits_.connection_window > receive_window_) {
    window_update(0, static_cast<uint32_t>(limits_.connection_window - receive_window_));
    receive_window_ = limits_.connection_window;
  }
}

// ─── Receiving ───────────────────────────────────────────────────────────────

bool Http2Session::is_in_the_middle() const noexcept {
  if (in_block_) return true;
  if (in_.empty()) return false;
  if (!preface_done_) return true;
  return in_.size() < 4 ? streams_.empty() : static_cast<uint8_t>(in_[3]) != kData; // a body may come as slowly as its handler allows
}

bool Http2Session::receive(std::span<const uint8_t> bytes) {
  if (failed_) return false;
  if (!released_.empty()) recycle();
  // Frames that are complete are read where they are. Only the rest is copied.
  const auto need = [this](std::span<const uint8_t> b) -> size_t {
    if (!preface_done_) return kPreface.size();
    if (b.size() < kHeaderSize) return kHeaderSize;
    return kHeaderSize + (size_t{b[0]} << 16U | size_t{b[1]} << 8U | b[2]);
  };
  const auto take = [this](std::span<const uint8_t> b) {
    if (!preface_done_) {
      preface_done_ = true;
      return std::memcmp(b.data(), kPreface.data(), kPreface.size()) == 0 || fail(Http2Error::ProtocolError);
    }
    const auto size = static_cast<uint32_t>(b.size() - kHeaderSize);
    return frame({size, b[3], b[4], read31(b.data() + 5), b.subspan(kHeaderSize)});
  };
  const auto too_long = [this](size_t n) { return preface_done_ && n > kHeaderSize + kFrame; };

  while (!in_.empty() && !bytes.empty()) {
    const auto have = [this] { return std::span(reinterpret_cast<const uint8_t *>(in_.data()), in_.size()); };
    size_t n = need(have());
    if (too_long(n)) return fail(Http2Error::FrameSizeError);
    if (in_.size() < n) {
      const size_t more = std::min(n - in_.size(), bytes.size());
      in_.append(reinterpret_cast<const char *>(bytes.data()), more);
      bytes = bytes.subspan(more);
      n = need(have());
      if (too_long(n)) return fail(Http2Error::FrameSizeError);
      if (in_.size() < n) continue;
    }
    if (!take(have())) return false;
    if (!in_block_) ++complete_count_;
    in_.clear();
  }
  while (!bytes.empty()) {
    const size_t n = need(bytes);
    if (too_long(n)) return fail(Http2Error::FrameSizeError);
    if (bytes.size() < n) {
      in_.assign(reinterpret_cast<const char *>(bytes.data()), bytes.size());
      break;
    }
    if (!take(bytes.first(n))) return false;
    if (!in_block_) ++complete_count_;
    bytes = bytes.subspan(n);
  }
  if (nuisance_ > kNuisanceLimit) return fail(Http2Error::EnhanceYourCalm);
  return true;
}

bool Http2Session::frame(const Frame &f) {
  if (!settings_done_ && (f.type != kSettings || (f.flags & kAck) != 0)) return fail(Http2Error::ProtocolError);
  if (in_block_ && (f.type != kContinuation || f.stream != block_stream_)) return fail(Http2Error::ProtocolError);
  switch (f.type) {
  case kData: return on_data_frame(f);
  case kHeaders: return on_headers(f);
  case kContinuation: return on_continuation(f);
  case kSettings: return on_settings(f);
  case kWindowUpdate: return on_window_update(f);
  case kPush: return fail(Http2Error::ProtocolError);

  case kPriority: // has no effect since RFC 9113
    if (f.stream == 0) return fail(Http2Error::ProtocolError);
    if (f.size != 5) {
      if (Http2Stream *s = find(f.stream)) reset(*s, Http2Error::FrameSizeError);
      else return fail(Http2Error::FrameSizeError);
    } else if (read31(f.payload.data()) == f.stream) {
      if (Http2Stream *s = find(f.stream)) reset(*s, Http2Error::ProtocolError);
      else reset_id(f.stream, Http2Error::ProtocolError);
    }
    ++nuisance_;
    return true;

  case kReset: {
    if (f.stream == 0 || f.stream > last_id_) return fail(Http2Error::ProtocolError);
    if (f.size != 4) return fail(Http2Error::FrameSizeError);
    // Requests that are made only to be taken back cost the server much and the client nothing
    // (CVE-2023-44487).
    nuisance_ += 5;
    if (Http2Stream *s = find(f.stream)) close(*s);
    return true;
  }

  case kPing:
    if (f.stream != 0) return fail(Http2Error::ProtocolError);
    if (f.size != 8) return fail(Http2Error::FrameSizeError);
    if ((f.flags & kAck) != 0) return true;
    ++nuisance_;
    frame_header(8, kPing, kAck, 0);
    out_.append(reinterpret_cast<const char *>(f.payload.data()), 8);
    return true;

  case kGoAway: // it makes no new requests, and we never do
    if (f.stream != 0) return fail(Http2Error::ProtocolError);
    if (f.size < 8) return fail(Http2Error::FrameSizeError);
    going_away_ = true;
    return true;

  default: // to be ignored, §4.1
    ++nuisance_;
    return true;
  }
}

bool Http2Session::strip_padding(Frame &f) noexcept {
  if ((f.flags & kPadded) == 0) return true;
  if (f.payload.empty() || f.payload[0] >= f.payload.size()) return false;
  f.payload = f.payload.subspan(1, f.payload.size() - 1 - f.payload[0]);
  return true;
}

bool Http2Session::on_data_frame(Frame f) {
  if (f.stream == 0 || f.stream > last_id_) return fail(Http2Error::ProtocolError);
  // All of it counts for flow control, padding included, whatever becomes of the stream.
  receive_window_ -= f.size;
  if (receive_window_ < 0) return fail(Http2Error::FlowControlError);
  const uint32_t whole = f.size;
  if (!strip_padding(f)) return fail(Http2Error::ProtocolError);

  const auto give_back = [this](uint32_t n) {
    consumed_ += n;
    if (consumed_ < limits_.connection_window / 2) return;
    window_update(0, consumed_);
    receive_window_ += std::exchange(consumed_, 0);
  };

  Http2Stream *s = find(f.stream);
  if (s == nullptr || s->closed || s->complete) {
    give_back(whole);
    ++nuisance_;
    if (s != nullptr && s->closed) return true; // it does not know yet
    if (s != nullptr) reset(*s, Http2Error::StreamClosed);
    else if (std::ranges::find(reset_ids_, f.stream) == reset_ids_.end()) reset_id(f.stream, Http2Error::StreamClosed);
    return true;
  }
  s->receive_window -= whole;
  if (s->receive_window < 0) {
    give_back(whole);
    reset(*s, Http2Error::FlowControlError);
    return true;
  }
  const bool end = (f.flags & kEndStream) != 0;
  if (f.payload.empty() && !end) ++nuisance_;
  s->received += f.payload.size();
  if (s->content_length >= 0 && (s->received > static_cast<uint64_t>(s->content_length) ||
                                 (end && s->received != static_cast<uint64_t>(s->content_length)))) {
    give_back(whole);
    reset(*s, Http2Error::ProtocolError);
    return true;
  }
  give_back(whole); // how much may be buffered is up to the window of the stream
  const auto padding = static_cast<uint32_t>(whole - f.payload.size());
  if (end) { // known already when the data is given, so that nobody waits for more
    s->complete = true;
    --receiving_;
  }
  if (!f.payload.empty()) events_.on_data(*s, f.payload);
  if (end) {
    if (!s->closed) events_.on_complete(*s);
  } else if (padding > 0 && !s->closed) {
    consumed(*s, padding);
  }
  return true;
}

void Http2Session::consumed(Http2Stream &s, size_t n) {
  if (s.closed || s.complete) return;
  s.consumed += static_cast<uint32_t>(n);
  if (s.consumed < limits_.stream_window / 2) return;
  window_update(s.id, s.consumed);
  s.receive_window += std::exchange(s.consumed, 0U);
}

bool Http2Session::on_headers(Frame f) {
  if (f.stream == 0) return fail(Http2Error::ProtocolError);
  if (!strip_padding(f)) return fail(Http2Error::ProtocolError);
  if ((f.flags & kHasPriority) != 0) {
    if (f.payload.size() < 5) return fail(Http2Error::FrameSizeError);
    if (read31(f.payload.data()) == f.stream) return fail(Http2Error::ProtocolError);
    f.payload = f.payload.subspan(5);
  }
  block_stream_ = f.stream;
  block_end_stream_ = (f.flags & kEndStream) != 0;
  block_frames_ = 1;
  if ((f.flags & kEndHeaders) == 0) {
    in_block_ = true;
    block_.assign(reinterpret_cast<const char *>(f.payload.data()), f.payload.size());
    return true;
  }
  decoder_.start(f.payload);
  return end_of_block();
}

bool Http2Session::on_continuation(const Frame &f) {
  if (!in_block_) return fail(Http2Error::ProtocolError);
  // Without a limit a request could be made to never end (CVE-2024-27316).
  if (block_.size() + f.size > size_t{2} * limits_.max_header_bytes || ++block_frames_ > 64)
    return fail(Http2Error::EnhanceYourCalm);
  block_.append(reinterpret_cast<const char *>(f.payload.data()), f.payload.size());
  if ((f.flags & kEndHeaders) == 0) return true;
  in_block_ = false;
  decoder_.start({reinterpret_cast<const uint8_t *>(block_.data()), block_.size()});
  const bool ok = end_of_block();
  if (block_.capacity() > kFrame) block_ = {};
  else block_.clear();
  return ok;
}

/// The block has to be decoded whatever becomes of it: later ones refer to it.
bool Http2Session::end_of_block() {
  const uint32_t id = block_stream_;
  bool malformed = false;

  if (id <= last_id_) {
    if (!read_trailers(malformed)) return fail(Http2Error::CompressionError);
    Http2Stream *s = find(id);
    if (s == nullptr) {
      if (std::ranges::find(reset_ids_, id) != reset_ids_.end()) return true;
      return fail(Http2Error::StreamClosed);
    }
    if (s->closed) return true;
    if (s->complete) {
      reset(*s, Http2Error::StreamClosed);
      return true;
    }
    if (malformed || !block_end_stream_ ||
        (s->content_length >= 0 && s->received != static_cast<uint64_t>(s->content_length))) {
      reset(*s, Http2Error::ProtocolError);
      return true;
    }
    complete(*s);
    return true;
  }

  if (id % 2 == 0) return fail(Http2Error::ProtocolError);
  if (going_away_) { // said so already
    if (!read_trailers(malformed)) return fail(Http2Error::CompressionError);
    return true;
  }
  last_id_ = id;

  std::unique_ptr<Http2Stream> fresh;
  if (!spare_.empty()) {
    fresh = std::move(spare_.back());
    spare_.pop_back();
  } else {
    fresh = std::make_unique<Http2Stream>();
  }
  Http2Stream &s = *fresh;
  s.id = id;
  s.send_window = first_send_window_;
  s.receive_window = limits_.stream_window;
  if (!read_request(s, malformed)) return fail(Http2Error::CompressionError);

  if (streams_.size() >= limits_.max_streams) {
    nuisance_ += 5;
    reset_id(id, Http2Error::RefusedStream);
    return true;
  }
  s.complete = block_end_stream_;
  if (malformed || (s.complete && s.content_length > 0)) {
    ++nuisance_;
    reset_id(id, Http2Error::ProtocolError);
    return true;
  }
  nuisance_ -= std::min(nuisance_, 4U);
  if (!s.complete) ++receiving_;
  // Room for all of them, because release() must not fail.
  if (const size_t all = released_.size() + streams_.size() + 1; released_.capacity() < all) released_.reserve(2 * all);
  streams_.push_back(std::move(fresh));
  events_.on_header(s);
  return true;
}

/// False only if the block cannot be decoded.
bool Http2Session::read_request(Http2Stream &s, bool &malformed) {
  std::string_view name;
  std::string_view value;
  size_t bytes = 0;
  bool regular = false;
  bool scheme = false;
  size_t cookie = 0;
  bool has_cookie = false;
  std::string cookies;
  uint32_t host = UINT32_MAX;

  const auto keep = [&](std::string_view n, std::string_view v) {
    const Http2Stream::Field f{static_cast<uint32_t>(s.text.size()), static_cast<uint32_t>(n.size()),
                               static_cast<uint32_t>(v.size())};
    s.text += n;
    s.text += v;
    return f;
  };

  for (;;) {
    const auto step = decoder_.next(name, value);
    if (step == HpackDecoder::Step::Error) return false;
    if (step == HpackDecoder::Step::End) break;
    bytes += name.size() + value.size() + 32; // as SETTINGS_MAX_HEADER_LIST_SIZE counts
    if (bytes > limits_.max_header_bytes) s.too_large = true;
    if (malformed || s.too_large) continue;
    if (!is_value(value)) {
      malformed = true;
      continue;
    }
    if (name.starts_with(':')) {
      Http2Stream::Field *f = nullptr;
      if (name == ":method") f = &s.method;
      else if (name == ":path") f = &s.path;
      else if (name == ":authority") f = &s.authority;
      if (regular || (f == nullptr && (name != ":scheme" || std::exchange(scheme, true))) ||
          (f != nullptr && f->name != 0)) {
        malformed = true;
        continue;
      }
      if (f != nullptr) *f = keep(name, value);
      continue;
    }
    regular = true;
    if (!is_name(name) || is_connection_specific(name) || (name == "te" && value != "trailers")) {
      malformed = true;
      continue;
    }
    if (name == "cookie") { // may come in pieces, §8.2.3
      if (!std::exchange(has_cookie, true)) {
        cookie = s.fields.size();
        s.fields.push_back(keep(name, value));
        continue;
      }
      if (cookies.empty()) cookies = s.value(s.fields[cookie]);
      (cookies += "; ") += value;
      continue;
    }
    if (name == "content-length") {
      int64_t n = -1;
      const auto [end, ec] = std::from_chars(value.data(), value.data() + value.size(), n);
      if (ec != std::errc{} || end != value.data() + value.size() || n < 0 ||
          (s.content_length >= 0 && s.content_length != n)) {
        malformed = true;
        continue;
      }
      s.content_length = n;
    }
    if (name == "host" && std::exchange(host, static_cast<uint32_t>(s.fields.size())) != UINT32_MAX) malformed = true; // which one counts?
    s.fields.push_back(keep(name, value));
  }
  if (malformed || s.too_large) return true;
  if (!cookies.empty()) s.fields[cookie] = keep("cookie", cookies);

  const std::string_view method = s.value(s.method);
  if (method == "CONNECT") malformed = scheme || s.path.name != 0 || s.authority.value == 0;
  else malformed = method.empty() || !scheme || s.path.value == 0 ||
                   (s.value(s.path).front() != '/' && !(method == "OPTIONS" && s.value(s.path) == "*"));
  if (host != UINT32_MAX && !syntax::may_be_host(s.value(s.fields[host]))) malformed = true;
  if (malformed || s.authority.name == 0) return true;
  // Handlers look for "host", whatever the version of HTTP is.
  if (host != UINT32_MAX) {
    malformed = s.value(s.fields[host]) != s.value(s.authority);
  } else {
    const std::string authority(s.value(s.authority));
    malformed = !syntax::may_be_host(authority);
    s.fields.push_back(keep("host", authority));
  }
  return true;
}

/// Nobody asks for trailers of requests: they are checked and forgotten.
bool Http2Session::read_trailers(bool &malformed) {
  std::string_view name;
  std::string_view value;
  for (;;) {
    const auto step = decoder_.next(name, value);
    if (step == HpackDecoder::Step::Error) return false;
    if (step == HpackDecoder::Step::End) return true;
    if (!is_name(name) || !is_value(value) || is_connection_specific(name)) malformed = true;
  }
}

bool Http2Session::on_settings(const Frame &f) {
  if (f.stream != 0) return fail(Http2Error::ProtocolError);
  if ((f.flags & kAck) != 0) return f.size == 0 || fail(Http2Error::FrameSizeError);
  if (f.size % 6 != 0) return fail(Http2Error::FrameSizeError);
  for (size_t i = 0; i < f.size; i += 6) {
    const auto id = static_cast<uint16_t>(f.payload[i] << 8U | f.payload[i + 1]);
    const uint32_t value = read32(f.payload.data() + i + 2);
    switch (id) {
    case kEnablePush:
      if (value > 1) return fail(Http2Error::ProtocolError);
      break;
    case kMaxFrame:
      if (value < 16384 || value > 16777215) return fail(Http2Error::ProtocolError);
      break;
    case kInitialWindow: {
      if (value > kMaxWindow) return fail(Http2Error::FlowControlError);
      const int64_t change = int64_t{value} - first_send_window_;
      first_send_window_ = value;
      for (auto &s : streams_)
        if ((s->send_window += change) > kMaxWindow) return fail(Http2Error::FlowControlError);
      break;
    }
    default: break; // kTableSize: we use no table
    }
  }
  if (std::exchange(settings_done_, true)) ++nuisance_;
  frame_header(0, kSettings, kAck, 0);
  return true;
}

bool Http2Session::on_window_update(const Frame &f) {
  if (f.size != 4) return fail(Http2Error::FrameSizeError);
  const uint32_t n = read31(f.payload.data());
  if (f.stream == 0) {
    if (n == 0) return fail(Http2Error::ProtocolError);
    send_window_ += n;
    return send_window_ <= kMaxWindow || fail(Http2Error::FlowControlError);
  }
  if (f.stream > last_id_) return fail(Http2Error::ProtocolError);
  Http2Stream *s = find(f.stream);
  if (s == nullptr || s->closed) return true;
  if (n == 0) {
    reset(*s, Http2Error::ProtocolError);
  } else if ((s->send_window += n) > kMaxWindow) {
    reset(*s, Http2Error::FlowControlError);
  }
  return true;
}

// ─── Streams ─────────────────────────────────────────────────────────────────

Http2Stream *Http2Session::find(uint32_t id) noexcept {
  const auto it = std::ranges::find(streams_, id, [](const auto &s) { return s->id; });
  return it != streams_.end() ? it->get() : nullptr;
}

void Http2Session::complete(Http2Stream &s) {
  s.complete = true;
  --receiving_;
  events_.on_complete(s);
}

void Http2Session::close(Http2Stream &s) {
  if (std::exchange(s.closed, true)) return;
  if (!s.complete) --receiving_;
  s.sending = false;
  s.data = {};
  events_.on_closed(s);
}

void Http2Session::reset_id(uint32_t id, Http2Error why) {
  reset_ids_[reset_next_++ % reset_ids_.size()] = id;
  frame_header(4, kReset, 0, id);
  put32(out_, std::to_underlying(why));
}

void Http2Session::reset(Http2Stream &s, Http2Error why) {
  if (s.closed) return;
  reset_id(s.id, why);
  close(s);
}

void Http2Session::release(Http2Stream &s) {
  const auto it = std::ranges::find(streams_, &s, [](const auto &p) { return p.get(); });
  if (it == streams_.end()) return;
  released_.push_back(std::move(*it)); // whoever has called us may still look at it
  streams_.erase(it);
}

void Http2Session::recycle() {
  for (auto &p : released_) {
    if (spare_.size() >= 8) break;
    if (p->text.capacity() > 8192) continue;
    // Everything as new, but keep the memory.
    std::string text = std::move(p->text);
    auto fields = std::move(p->fields);
    *p = Http2Stream{};
    text.clear();
    fields.clear();
    p->text = std::move(text);
    p->fields = std::move(fields);
    spare_.push_back(std::move(p));
  }
  released_.clear();
}

// ─── Sending ─────────────────────────────────────────────────────────────────

void Http2Session::frame_header(size_t size, uint8_t type, uint8_t flags, uint32_t stream) {
  const std::array<char, kHeaderSize> h{
      static_cast<char>(size >> 16U),   static_cast<char>(size >> 8U),    static_cast<char>(size),
      static_cast<char>(type),          static_cast<char>(flags),         static_cast<char>(stream >> 24U),
      static_cast<char>(stream >> 16U), static_cast<char>(stream >> 8U),  static_cast<char>(stream)};
  out_.append(h.data(), h.size());
}

void Http2Session::window_update(uint32_t stream, uint32_t n) {
  frame_header(4, kWindowUpdate, 0, stream);
  put32(out_, n);
}

void Http2Session::header_block(uint32_t stream, std::string_view block, bool end) {
  uint8_t type = kHeaders;
  uint8_t flags = end ? kEndStream : 0;
  size_t extra = 0;
  if (!std::exchange(table_announced_, true)) extra = 1;
  do {
    const size_t n = std::min<size_t>(block.size(), kFrame - extra);
    const bool last = n == block.size();
    frame_header(n + extra, type, flags | (last ? kEndHeaders : 0), stream);
    if (extra != 0) HpackEncoder::no_table(out_);
    out_ += block.substr(0, n);
    block.remove_prefix(n);
    type = kContinuation;
    flags = 0;
    extra = 0;
  } while (!block.empty());
}

void Http2Session::send_header(Http2Stream &s, std::string_view block, bool end) {
  if (s.closed || s.header_sent) return;
  s.header_sent = true;
  header_block(s.id, block, end);
  s.ended = end;
  if (end) end_sent(s);
}

void Http2Session::send_continue(Http2Stream &s) {
  if (s.closed || s.header_sent) return;
  std::string block;
  HpackEncoder::status(block, 100);
  header_block(s.id, block, false);
}

void Http2Session::send(Http2Stream &s, std::string_view data, bool end, std::string trailers) {
  if (s.closed) return;
  s.data = data;
  s.end = end;
  s.trailers = std::move(trailers);
  s.sending = true;
}

void Http2Session::send_now(Http2Stream &s, size_t max) {
  const auto size = static_cast<int64_t>(s.data.size());
  if (!s.closed && s.data.size() <= kFrame && size <= send_window_ && size <= s.send_window && out_.size() < max)
    (void)put_data(s, kFrame);
}

void Http2Session::ping() {
  frame_header(8, kPing, 0, 0);
  out_.append(8, '\0');
}

void Http2Session::end_sent(Http2Stream &s) {
  // The rest of the request is of no interest any more, §8.1.
  if (!s.complete) reset(s, Http2Error::NoError);
  else close(s);
}

/// One frame. False if there is nothing to send, or it is not allowed.
bool Http2Session::put_data(Http2Stream &s, size_t max) {
  if (!s.sending) return false;
  const size_t n = std::min({s.data.size(), size_t{kFrame}, max, static_cast<size_t>(std::max<int64_t>(send_window_, 0)),
                             static_cast<size_t>(std::max<int64_t>(s.send_window, 0))});
  if (n == 0 && !s.data.empty()) return false;
  const bool last = n == s.data.size();
  const bool end_here = last && s.end && s.trailers.empty();
  if (n > 0 || end_here) {
    frame_header(n, kData, end_here ? kEndStream : 0, s.id);
    out_ += s.data.substr(0, n);
    s.data.remove_prefix(n);
    s.sent += n;
    s.send_window -= static_cast<int64_t>(n);
    send_window_ -= static_cast<int64_t>(n);
  }
  if (!last) return true;
  s.sending = false;
  const bool end = s.end;
  if (end && !s.trailers.empty()) header_block(s.id, s.trailers, true);
  s.ended = end;
  events_.on_sent(s); // may give more, if this was not the end
  if (end) end_sent(s);
  return true;
}

void Http2Session::fill(size_t max) {
  if (!released_.empty()) recycle();
  // In turns, a frame each, so that a large response does not hold up the others. A stream may
  // close and go meanwhile.
  for (size_t idle = 0; idle < streams_.size() && out_.size() < max;) {
    if (turn_ >= streams_.size()) turn_ = 0;
    const size_t before = streams_.size();
    Http2Stream &s = *streams_[turn_];
    if (put_data(s, max - out_.size())) idle = 0;
    else ++idle;
    if (streams_.size() == before) ++turn_;
  }
}

// ─── The end ─────────────────────────────────────────────────────────────────

bool Http2Session::fail(Http2Error why) {
  if (std::exchange(failed_, true)) return false;
  going_away_ = false; // say it again, with the reason
  go_away(why);
  return false;
}

void Http2Session::go_away(Http2Error why) {
  if (std::exchange(going_away_, true)) return;
  frame_header(8, kGoAway, 0, 0);
  put32(out_, last_id_);
  put32(out_, std::to_underlying(why));
}

void Http2Session::abort() {
  failed_ = true;
  for (size_t i = streams_.size(); i-- > 0;)
    if (i < streams_.size()) close(*streams_[i]);
}

} // namespace qbuem
