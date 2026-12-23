/**
 * @file tests/http2_test.cpp
 * @brief HTTP/2: the protocol without sockets, and a real App spoken to in frames.
 *
 * What a client may do wrong is covered by h2spec and by the fuzz target as well.
 */

#include <qbuem/http/http2.hpp>
#include <qbuem/qbuem_stack.hpp>

#include <arpa/inet.h>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <gtest/gtest.h>
#include <map>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <random>
#include <string>
#include <sys/socket.h>
#include <sys/time.h>
#include <thread>
#include <unistd.h>
#include <vector>

using namespace qbuem;
using namespace std::chrono_literals;

namespace {

enum : uint8_t { kData = 0, kHeaders = 1, kPriority = 2, kReset = 3, kSettings = 4, kPing = 6, kGoAway = 7, kWindow = 8, kContinuation = 9 };
enum : uint8_t { kAck = 1, kEnd = 1, kEndHeaders = 4, kPadded = 8 };

std::string u32(uint32_t v) {
  return {static_cast<char>(v >> 24U), static_cast<char>(v >> 16U), static_cast<char>(v >> 8U), static_cast<char>(v)};
}
std::string frame(uint8_t type, uint8_t flags, uint32_t stream, std::string_view payload = {}) {
  std::string f = u32(static_cast<uint32_t>(payload.size())).substr(1);
  f += static_cast<char>(type);
  f += static_cast<char>(flags);
  f += u32(stream);
  return f += payload;
}
std::string setting(uint16_t id, uint32_t value) {
  return std::string{static_cast<char>(id >> 8U), static_cast<char>(id)} + u32(value);
}
using Fields = std::vector<std::pair<std::string, std::string>>;
std::string block(const Fields &fields) {
  std::string b;
  for (const auto &[n, v] : fields) {
    // By hand: HpackEncoder would make the names lower-case.
    b += '\0';
    b += static_cast<char>(n.size());
    b += n;
    if (v.size() < 127) {
      b += static_cast<char>(v.size());
    } else {
      size_t rest = v.size() - 127;
      b += '\x7f';
      for (; rest >= 128; rest >>= 7U) b += static_cast<char>(0x80U | (rest & 0x7FU));
      b += static_cast<char>(rest);
    }
    b += v;
  }
  return b;
}
Fields get(const std::string &path, const std::string &method = "GET") {
  return {{":method", method}, {":scheme", "http"}, {":path", path}, {":authority", "test"}};
}
Fields with(Fields f, const Fields &more) {
  f.insert(f.end(), more.begin(), more.end());
  return f;
}
const std::string kHello = std::string(Http2Session::kPreface) + frame(kSettings, 0, 0);

struct Frame {
  uint8_t type;
  uint8_t flags;
  uint32_t stream;
  std::string payload;
};
/// Take a frame off the front of `in`.
bool take(std::string &in, Frame &f) {
  const auto at = [&](size_t i) { return static_cast<uint32_t>(static_cast<uint8_t>(in[i])); };
  if (in.size() < 9) return false;
  const size_t n = at(0) << 16U | at(1) << 8U | at(2);
  if (in.size() < 9 + n) return false;
  f = {static_cast<uint8_t>(at(3)), static_cast<uint8_t>(at(4)), at(5) << 24U | at(6) << 16U | at(7) << 8U | at(8), in.substr(9, n)};
  in.erase(0, 9 + n);
  return true;
}
std::vector<Frame> frames(std::string bytes) {
  std::vector<Frame> all;
  for (Frame f; take(bytes, f);) all.push_back(f);
  EXPECT_TRUE(bytes.empty());
  return all;
}
uint32_t code_of(const Frame &f) {
  const size_t at = f.type == kGoAway ? 4 : 0;
  uint32_t v = 0;
  for (size_t i = 0; i < 4; ++i) v = v << 8U | static_cast<uint8_t>(f.payload[at + i]);
  return v;
}

struct Recorder : Http2Events {
  Http2Session *session = nullptr;
  std::string log;
  std::map<uint32_t, std::string> bodies;
  bool answer = true;
  bool consume = true;
  std::string text = "ok";

  void on_header(Http2Stream &s) override {
    log += "H" + std::to_string(s.id) + (s.too_large ? "!" : "") + " ";
    if (s.complete) on_complete(s);
  }
  void on_data(Http2Stream &s, std::span<const uint8_t> d) override {
    bodies[s.id].append(reinterpret_cast<const char *>(d.data()), d.size());
    if (consume) session->consumed(s, d.size());
  }
  void on_complete(Http2Stream &s) override {
    log += "C" + std::to_string(s.id) + " ";
    if (!answer) return;
    std::string b;
    HpackEncoder::status(b, 200);
    session->send_header(s, b, false);
    session->send(s, text, true);
  }
  void on_sent(Http2Stream &) override {}
  void on_closed(Http2Stream &s) override {
    log += "X" + std::to_string(s.id) + " ";
    session->release(s);
  }
};

struct Core {
  Recorder events;
  Http2Session session;
  explicit Core(const Http2Limits &limits = {}) : session(events, limits) {
    events.session = &session;
    EXPECT_TRUE(put(kHello));
    session.output().clear();
  }
  bool put(std::string_view s) { return session.receive({reinterpret_cast<const uint8_t *>(s.data()), s.size()}); }
  std::vector<Frame> out() {
    session.fill();
    return frames(std::exchange(session.output(), {}));
  }
  /// The error the connection ends with, or -1.
  int64_t error_after(std::string_view s) {
    if (put(s)) return -1;
    const auto all = out();
    return all.empty() || all.back().type != kGoAway ? -2 : int64_t{code_of(all.back())};
  }
  /// The error the last stream was reset with, or -1. The connection must live on.
  int64_t reset_after(std::string_view s) {
    EXPECT_TRUE(put(s));
    int64_t code = -1;
    for (const Frame &f : out())
      if (f.type == kReset) code = code_of(f);
    return code;
  }
};
int64_t code(Http2Error e) { return static_cast<int64_t>(e); }

} // namespace

// ─── The protocol ────────────────────────────────────────────────────────────

TEST(Http2Core, AnyFragmentationIsTheSame) {
  const std::string wire = frame(kHeaders, kEndHeaders, 1, block(get("/a", "POST"))) + frame(kData, 0, 1, "hello ") +
                           frame(kPing, 0, 0, "12345678") + frame(kData, kEnd, 1, "world") +
                           frame(kHeaders, kEnd, 3, block(get("/b")).substr(0, 7)) +
                           frame(kContinuation, kEndHeaders, 3, block(get("/b")).substr(7));
  std::mt19937 g(3);
  for (int round = 0; round < 300; ++round) {
    Core c;
    std::string_view rest = wire;
    while (!rest.empty()) {
      const size_t n = round == 0 ? 1 : std::min<size_t>(rest.size(), 1 + g() % 40);
      ASSERT_TRUE(c.put(rest.substr(0, n)));
      rest.remove_prefix(n);
    }
    (void)c.out();
    EXPECT_EQ(c.events.log, "H1 C1 H3 C3 X1 X3 ") << round;
    EXPECT_EQ(c.events.bodies[1], "hello world");
    EXPECT_EQ(c.session.stream_count(), 0U);
  }
}

TEST(Http2Core, MalformedRequestsEndOnlyTheirStream) {
  const std::vector<Fields> bad{
      {{":method", "GET"}, {":scheme", "http"}},                              // no path
      {{":method", "GET"}, {":path", "/"}},                                   // no scheme
      {{":scheme", "http"}, {":path", "/"}},                                  // no method
      {{":method", "GET"}, {":scheme", "http"}, {":path", ""}},
      {{":method", "GET"}, {":scheme", "http"}, {":path", "relative"}},
      with(get("/"), {{":path", "/twice"}}),
      with(get("/"), {{":status", "200"}}),
      with(get("/"), {{"a", "b"}, {":authority", "late"}}),
      with(get("/"), {{"Upper", "case"}}),
      with(get("/"), {{"", "empty"}}),
      with(get("/"), {{"a b", "c"}}),
      with(get("/"), {{"a", "b\r\nc: d"}}),
      with(get("/"), {{"a", std::string("b\0c", 3)}}),
      with(get("/"), {{"a", " b"}}),
      with(get("/"), {{"connection", "close"}}),
      with(get("/"), {{"transfer-encoding", "chunked"}}),
      with(get("/"), {{"te", "gzip"}}),
      with(get("/"), {{"host", "other"}}),
      with(get("/"), {{"content-length", "5"}}), // and no body
      with(get("/"), {{"content-length", "0"}, {"content-length", "1"}}),
      with(get("/"), {{"content-length", "-1"}}),
  };
  Core c;
  uint32_t id = 1;
  for (size_t i = 0; i < bad.size(); ++i, id += 2)
    EXPECT_EQ(c.reset_after(frame(kHeaders, kEnd | kEndHeaders, id, block(bad[i]))), code(Http2Error::ProtocolError)) << i;
  EXPECT_EQ(c.events.log, "");
  EXPECT_EQ(c.reset_after(frame(kHeaders, kEnd | kEndHeaders, id, block(with(get("/"), {{"te", "trailers"}, {"host", "test"}})))), -1);
  EXPECT_EQ(c.session.stream_count(), 0U);
}

TEST(Http2Core, CookiesAreJoined) {
  struct Look : Recorder {
    std::string seen;
    void on_header(Http2Stream &s) override {
      for (const auto &f : s.fields) seen += std::string(s.name(f)) + "=" + std::string(s.value(f)) + "|";
      session->reset(s, Http2Error::NoError);
    }
  } events;
  Http2Session session(events);
  events.session = &session;
  const std::string wire = kHello + frame(kHeaders, kEnd | kEndHeaders, 1, block(with(get("/"), {{"cookie", "a=1"}, {"x", "y"}, {"cookie", "b=2"}, {"cookie", "c=3"}})));
  ASSERT_TRUE(session.receive({reinterpret_cast<const uint8_t *>(wire.data()), wire.size()}));
  EXPECT_EQ(events.seen, "cookie=a=1; b=2; c=3|x=y|host=test|");
}

TEST(Http2Core, ErrorsOfTheConnection) {
  const auto on_fresh = [](std::string_view wire) { return Core().error_after(wire); };
  EXPECT_EQ(on_fresh(frame(kData, 0, 1, "x")), code(Http2Error::ProtocolError)); // no such stream
  EXPECT_EQ(on_fresh(frame(kHeaders, kEndHeaders, 2, block(get("/")))), code(Http2Error::ProtocolError));
  EXPECT_EQ(on_fresh(frame(kHeaders, kEndHeaders, 1, "\xff\xff\xff\xff\xff\xff")), code(Http2Error::CompressionError));
  EXPECT_EQ(on_fresh(frame(kHeaders, 0, 1, block(get("/"))) + frame(kPing, 0, 0, "12345678")), code(Http2Error::ProtocolError));
  EXPECT_EQ(on_fresh(frame(kContinuation, kEndHeaders, 1)), code(Http2Error::ProtocolError));
  EXPECT_EQ(on_fresh(frame(kWindow, 0, 0, u32(0))), code(Http2Error::ProtocolError));
  EXPECT_EQ(on_fresh(frame(kWindow, 0, 0, u32(0x7FFFFFFF))), code(Http2Error::FlowControlError));
  EXPECT_EQ(on_fresh(frame(kSettings, 0, 0, "12345")), code(Http2Error::FrameSizeError));
  EXPECT_EQ(on_fresh(frame(kPing, 0, 0, "1")), code(Http2Error::FrameSizeError));
  EXPECT_EQ(on_fresh(frame(5, kEndHeaders, 1, "1234")), code(Http2Error::ProtocolError)); // PUSH_PROMISE
  EXPECT_EQ(on_fresh(frame(kData, 0, 1, std::string(16385, 'x'))), code(Http2Error::FrameSizeError));
  Recorder r;
  Http2Session s(r);
  r.session = &s;
  const std::string http1 = "GET / HTTP/1.1\r\nHost: x\r\n\r\n";
  EXPECT_FALSE(s.receive({reinterpret_cast<const uint8_t *>(http1.data()), http1.size()}));
  EXPECT_FALSE(s.receive({reinterpret_cast<const uint8_t *>(kHello.data()), kHello.size()})); // and stays so
}

TEST(Http2Core, FlowControlOfResponses) {
  Core c;
  c.events.text = std::string(200'000, 'r');
  // 10 bytes per stream at first.
  ASSERT_TRUE(c.put(frame(kSettings, 0, 0, setting(4, 10)) + frame(kHeaders, kEnd | kEndHeaders, 1, block(get("/")))));
  const auto data = [&c] {
    size_t n = 0;
    for (const Frame &f : c.out())
      if (f.type == kData) n += f.payload.size();
    return n;
  };
  EXPECT_EQ(data(), 10U);
  EXPECT_EQ(data(), 0U);
  ASSERT_TRUE(c.put(frame(kSettings, 0, 0, setting(4, 5)))); // the window is now -5
  EXPECT_EQ(data(), 0U);
  ASSERT_TRUE(c.put(frame(kWindow, 0, 1, u32(6))));
  EXPECT_EQ(data(), 1U);
  ASSERT_TRUE(c.put(frame(kWindow, 0, 1, u32(1'000'000))));
  EXPECT_EQ(data(), 65535U - 11U); // the window of the connection
  ASSERT_TRUE(c.put(frame(kWindow, 0, 0, u32(1'000'000))));
  EXPECT_EQ(data(), 200'000U - 65535U);
  EXPECT_EQ(c.events.log, "H1 C1 X1 ");
}

TEST(Http2Core, LargeResponsesTakeTurns) {
  Core c;
  c.events.text = std::string(100'000, 'r');
  std::string wire = frame(kSettings, 0, 0, setting(4, 1 << 20)) + frame(kWindow, 0, 0, u32(1 << 20));
  for (uint32_t id = 1; id <= 7; id += 2) wire += frame(kHeaders, kEnd | kEndHeaders, id, block(get("/")));
  ASSERT_TRUE(c.put(wire));
  std::string order;
  for (const Frame &f : c.out())
    if (f.type == kData && order.size() < 8) order += std::to_string(f.stream);
  EXPECT_EQ(order, "13571357");
}

TEST(Http2Core, ClientMustRespectTheWindows) {
  Core c({.stream_window = 1000, .connection_window = 100'000});
  c.events.consume = false;
  ASSERT_TRUE(c.put(frame(kHeaders, kEndHeaders, 1, block(get("/", "POST"))) + frame(kData, 0, 1, std::string(1000, 'x'))));
  EXPECT_EQ(c.reset_after(frame(kData, 0, 1, "x")), code(Http2Error::FlowControlError));

  // What is consumed may be sent again, for ever.
  Core d({.stream_window = 1000, .connection_window = 70'000});
  ASSERT_TRUE(d.put(frame(kHeaders, kEndHeaders, 1, block(get("/", "POST")))));
  int64_t stream = 1000;
  int64_t connection = 70'000;
  size_t sent = 0;
  while (sent < 500'000) {
    const size_t n = std::min<size_t>({400, static_cast<size_t>(stream), static_cast<size_t>(connection)});
    ASSERT_GT(n, 0U) << sent;
    const bool padded = sent % 3 == 0 && n > 10;
    ASSERT_TRUE(d.put(padded ? frame(kData, kPadded, 1, '\x05' + std::string(n - 1, 'x')) : frame(kData, 0, 1, std::string(n, 'x'))));
    stream -= static_cast<int64_t>(n);
    connection -= static_cast<int64_t>(n);
    sent += n;
    for (const Frame &f : d.out()) {
      ASSERT_EQ(f.type, kWindow);
      (f.stream == 0 ? connection : stream) += code_of(f);
    }
  }
}

TEST(Http2Core, FloodsAreCutOff) {
  const auto flood = [](const std::function<std::string(uint32_t)> &make) {
    Core c;
    for (uint32_t i = 0; i < 20'000; ++i) {
      if (c.put(make(i))) {
        c.session.fill();
        c.session.output().clear();
        continue;
      }
      return static_cast<int64_t>(code_of(frames(c.session.output()).back()));
    }
    return int64_t{-1};
  };
  const auto calm = code(Http2Error::EnhanceYourCalm);
  // CVE-2023-44487: requests that are taken back at once
  EXPECT_EQ(flood([](uint32_t i) {
    return frame(kHeaders, kEndHeaders, 2 * i + 1, block(get("/", "POST"))) + frame(kReset, 0, 2 * i + 1, u32(8));
  }), calm);
  EXPECT_EQ(flood([](uint32_t) { return frame(kPing, 0, 0, "12345678"); }), calm);
  EXPECT_EQ(flood([](uint32_t) { return frame(kSettings, 0, 0); }), calm);
  EXPECT_EQ(flood([](uint32_t) { return frame(kPriority, 0, 1, u32(3) + "x"); }), calm);
  EXPECT_EQ(flood([](uint32_t i) { return i == 0 ? frame(kHeaders, kEndHeaders, 1, block(get("/", "POST"))) : frame(kData, 0, 1); }), calm);
  // CVE-2024-27316: a header that never ends
  EXPECT_EQ(flood([](uint32_t i) { return i == 0 ? frame(kHeaders, 0, 1) : frame(kContinuation, 0, 1, std::string(100, 'x')); }), calm);
  // Ordinary requests are no flood.
  EXPECT_EQ(flood([](uint32_t i) { return frame(kHeaders, kEnd | kEndHeaders, 2 * i + 1, block(get("/"))); }), -1);
}

TEST(Http2Core, TooManyStreamsAreRefused) {
  Core c({.max_streams = 3});
  c.events.answer = false;
  for (uint32_t id = 1; id <= 5; id += 2) EXPECT_EQ(c.reset_after(frame(kHeaders, kEnd | kEndHeaders, id, block(get("/")))), -1);
  EXPECT_EQ(c.reset_after(frame(kHeaders, kEnd | kEndHeaders, 7, block(get("/")))), code(Http2Error::RefusedStream));
  ASSERT_TRUE(c.put(frame(kReset, 0, 1, u32(8))));
  EXPECT_EQ(c.reset_after(frame(kHeaders, kEnd | kEndHeaders, 9, block(get("/")))), -1);
  c.session.abort();
  EXPECT_EQ(c.session.stream_count(), 0U);
}

TEST(Http2Core, HeaderLargerThanTheLimitIsReportedAndDecodingGoesOn) {
  Core c({.max_header_bytes = 1000});
  ASSERT_TRUE(c.put(frame(kHeaders, kEnd | kEndHeaders, 1, block(with(get("/"), {{"big", std::string(1500, 'x')}})))));
  ASSERT_TRUE(c.put(frame(kHeaders, kEnd | kEndHeaders, 3, block(get("/")))));
  EXPECT_EQ(c.events.log, "H1! C1 H3 C3 ");
}

// ─── A real server ───────────────────────────────────────────────────────────

namespace {

struct Answer {
  Fields fields;
  Fields trailers;
  std::string body;
  int64_t reset = -1;
  bool ended = false;
  [[nodiscard]] std::string operator[](std::string_view name) const {
    for (const auto &[n, v] : fields)
      if (n == name) return v;
    return {};
  }
};

class Client {
public:
  explicit Client(uint16_t port, uint32_t window = 65535, int receive_buffer = 0) {
    fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
    if (receive_buffer > 0) setsockopt(fd_, SOL_SOCKET, SO_RCVBUF, &receive_buffer, sizeof(receive_buffer));
    const int one = 1;
    setsockopt(fd_, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
#ifdef SO_NOSIGPIPE
    setsockopt(fd_, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
    const timeval tv{10, 0};
    setsockopt(fd_, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = htons(port);
    EXPECT_EQ(::connect(fd_, reinterpret_cast<sockaddr *>(&a), sizeof(a)), 0);
    put(std::string(Http2Session::kPreface) + frame(kSettings, 0, 0, setting(4, window)));
  }
  ~Client() { close(); }
  Client(const Client &) = delete;
  Client &operator=(const Client &) = delete;
  void close() { if (fd_ >= 0) ::close(std::exchange(fd_, -1)); }

  void put(std::string_view s) {
    while (!s.empty()) {
      const ssize_t n = ::write(fd_, s.data(), s.size());
      if (n < 0 && errno == EINTR) continue;
      if (n <= 0) return;
      s.remove_prefix(static_cast<size_t>(n));
    }
  }
  uint32_t send(const Fields &f, bool end = true) {
    const uint32_t id = std::exchange(next_, next_ + 2);
    put(frame(kHeaders, kEndHeaders | (end ? kEnd : 0), id, block(f)));
    return id;
  }
  /// Reads a frame and files it. False at the end of the connection.
  bool step() {
    Frame f;
    while (!take(in_, f)) {
      std::array<char, 65536> buf; // NOLINT
      const ssize_t n = ::read(fd_, buf.data(), buf.size());
      if (n < 0 && errno == EINTR) continue;
      if (n <= 0) return false;
      in_.append(buf.data(), static_cast<size_t>(n));
    }
    Answer &a = answers[f.stream];
    switch (f.type) {
    case kHeaders: {
      std::string_view n;
      std::string_view v;
      decoder_.start({reinterpret_cast<const uint8_t *>(f.payload.data()), f.payload.size()});
      Fields fields;
      while (decoder_.next(n, v) == HpackDecoder::Step::Field) fields.emplace_back(n, v);
      (a.fields.empty() ? a.fields : a.trailers) = fields;
      break;
    }
    case kData:
      a.body += f.payload;
      if (!f.payload.empty() && give_back) {
        put(frame(kWindow, 0, 0, u32(static_cast<uint32_t>(f.payload.size()))));
        if ((f.flags & kEnd) == 0) put(frame(kWindow, 0, f.stream, u32(static_cast<uint32_t>(f.payload.size()))));
      }
      break;
    case kReset: a.reset = code_of(f); a.ended = true; break;
    case kPing:
      if ((f.flags & kAck) == 0) {
        ++pings;
        if (answer_pings) put(frame(kPing, kAck, 0, f.payload));
      }
      return true;
    case kGoAway: went_away = code_of(f); break;
    case kSettings: if ((f.flags & kAck) == 0) put(frame(kSettings, kAck, 0)); return true;
    default: return true;
    }
    if (f.type != kReset && (f.flags & kEnd) != 0) a.ended = true;
    return true;
  }
  Answer wait(uint32_t id) {
    while (!answers[id].ended && step()) {}
    EXPECT_TRUE(answers[id].ended) << "stream " << id;
    return answers[id];
  }
  Answer ask(const Fields &f, const std::string &body = {}) {
    const uint32_t id = send(f, body.empty());
    for (size_t at = 0; at < body.size(); at += 16384)
      put(frame(kData, at + 16384 >= body.size() ? kEnd : 0, id, std::string_view(body).substr(at, 16384)));
    return wait(id);
  }

  std::map<uint32_t, Answer> answers;
  int64_t went_away = -1;
  bool give_back = true;
  bool answer_pings = false;
  int pings = 0;

private:
  int fd_ = -1;
  uint32_t next_ = 1;
  std::string in_;
  HpackDecoder decoder_;
};

std::vector<std::pair<std::string, ReactorKind>> kinds() {
  std::vector<std::pair<std::string, ReactorKind>> k{{"Default", ReactorKind::Default}};
  if (make_reactor(ReactorKind::IoUring)->name() == "io_uring") k.emplace_back("IoUring", ReactorKind::IoUring);
  return k;
}

class Http2Server : public testing::TestWithParam<std::pair<std::string, ReactorKind>> {
protected:
  Http2Server() : app(1, GetParam().second) {
    app.set_signal_handling(false);
    app.get("/hello", [](const Request &, Response &res) { res.header("Content-Type", "text/plain").body("hi"); });
    app.post("/echo/:id", [](const Request &req, Response &res) { res.header("X-Id", req.param("id")).body(req.body()); });
    app.get("/big", [this](const Request &, Response &res) { res.body(big); });
    app.get("/later", AsyncHandler([](const Request &req, Response &res) -> Task<void> {
      co_await sleep(req.query("long").empty() ? 30 : 400);
      res.body(req.query("n"));
    }));
  }
  ~Http2Server() override {
    if (!thread.joinable()) return;
    app.stop();
    thread.join();
    EXPECT_EQ(app.snapshot_metrics().active_connections, 0U);
  }
  uint16_t run() {
    thread = std::thread([this] { EXPECT_TRUE(app.listen(0)); });
    while (app.port() == 0) std::this_thread::sleep_for(1ms);
    return app.port();
  }
  void wait_until_empty() {
    for (int i = 0; i < 500 && app.snapshot_metrics().active_connections > 0; ++i) std::this_thread::sleep_for(10ms);
    EXPECT_EQ(app.snapshot_metrics().active_connections, 0U);
  }

  const std::string big = std::string(5'000'000, 'b');
  App app;
  std::thread thread;
};

} // namespace

INSTANTIATE_TEST_SUITE_P(Reactors, Http2Server, testing::ValuesIn(kinds()), [](const auto &i) { return i.param.first; });

TEST_P(Http2Server, RequestsAndResponses) {
  Client c(run());
  auto a = c.ask(get("/hello"));
  EXPECT_EQ(a[":status"], "200");
  EXPECT_EQ(a["content-type"], "text/plain");
  EXPECT_EQ(a["content-length"], "2");
  EXPECT_FALSE(a["date"].empty());
  EXPECT_EQ(a.body, "hi");
  std::string body(700'000, 'e');
  body += "end";
  a = c.ask(get("/echo/7", "POST"), body);
  EXPECT_EQ(a["x-id"], "7");
  EXPECT_TRUE(a.body == body);
  EXPECT_EQ(c.ask(get("/none"))[":status"], "404");
  a = c.ask(get("/echo/1"));
  EXPECT_EQ(a[":status"], "405");
  EXPECT_EQ(a["allow"], "POST");
  EXPECT_EQ(c.ask(get("/a/../b"))[":status"], "400");
  a = c.ask(get("/big", "HEAD"));
  EXPECT_EQ(a["content-length"], std::to_string(big.size()));
  EXPECT_EQ(a.body, "");
  EXPECT_TRUE(c.ask(get("/big")).body == big);
  a = c.ask(with(get("/big"), {{"range", "bytes=3-6"}}));
  EXPECT_EQ(a[":status"], "206");
  EXPECT_EQ(a.body, "bbbb");
}

TEST_P(Http2Server, SlowRequestsDoNotHoldUpOthers) {
  Client c(run());
  std::vector<uint32_t> slow;
  const auto start = std::chrono::steady_clock::now();
  for (int i = 0; i < 100; ++i) slow.push_back(c.send(get("/later?long=1&n=" + std::to_string(i))));
  EXPECT_EQ(c.ask(get("/hello")).body, "hi");
  EXPECT_FALSE(c.answers[slow[0]].ended);
  for (int i = 0; i < 100; ++i) EXPECT_EQ(c.wait(slow[static_cast<size_t>(i)]).body, std::to_string(i));
  EXPECT_LT(std::chrono::steady_clock::now() - start, 4s); // 40 s one after the other
}

TEST_P(Http2Server, StreamsInBothDirections) {
  std::atomic<int> broken{0};
  app.stream(Method::Post, "/upper", [&](const Request &req, Response &res) -> Task<void> {
    size_t n = 0;
    for (auto part = co_await req.read(); !part.empty(); part = co_await req.read()) {
      n += part.size();
      std::string up(part);
      for (char &ch : up) ch = static_cast<char>(ch >= 'a' && ch <= 'z' ? ch - 32 : ch);
      res.chunk(up);
      co_await res.flush();
    }
    if (!req.is_complete()) ++broken;
    res.trailer("X-Bytes", std::to_string(n));
  });
  Client c(run());
  const uint32_t id = c.send(get("/upper", "POST"), false);
  for (const std::string s : {"abc", "def", "ghi"}) { // each answered before the next is sent
    const size_t before = c.answers[id].body.size();
    c.put(frame(kData, 0, id, s));
    while (c.answers[id].body.size() < before + 3 && c.step()) {}
  }
  EXPECT_EQ(c.answers[id].body, "ABCDEFGHI");
  c.put(frame(kData, kEnd, id));
  const Answer a = c.wait(id);
  EXPECT_EQ(a.body, "ABCDEFGHI");
  EXPECT_EQ(a["content-length"], "");
  EXPECT_EQ(a.trailers, (Fields{{"x-bytes", "9"}}));

  // A stream that is reset, and a connection that ends: the handler gets to know.
  const uint32_t gone = c.send(get("/upper", "POST"), false);
  c.put(frame(kData, 0, gone, "x"));
  while (c.answers[gone].body.empty() && c.step()) {}
  c.put(frame(kReset, 0, gone, u32(8)));
  (void)c.send(get("/upper", "POST"), false);
  EXPECT_EQ(c.ask(get("/hello")).body, "hi");
  EXPECT_EQ(broken, 1);
  c.close();
  wait_until_empty();
  EXPECT_EQ(broken, 2);
}

TEST_P(Http2Server, HandlerIsSlowedDownToTheClient) {
  std::atomic<int> parts{0};
  std::atomic<bool> ended{false};
  app.get("/endless", AsyncHandler([&](const Request &, Response &res) -> Task<void> {
    do {
      res.chunk(std::string(10'000, 'x'));
      co_await res.flush();
      ++parts;
    } while (res.is_stream_open());
    ended = true;
  }));
  app.set_timeouts({.idle = 5000, .read = 5000, .write = 300});
  Client c(run(), 100'000);
  c.give_back = false;
  const uint32_t id = c.send(get("/endless"));
  while (c.answers[id].body.size() < 65535 && c.step()) {}
  EXPECT_LE(parts, 11);
  // The client gives nothing more: the stream is given up, the connection goes on.
  EXPECT_EQ(c.wait(id).reset, code(Http2Error::Cancel));
  for (int i = 0; i < 100 && !ended; ++i) std::this_thread::sleep_for(5ms);
  EXPECT_TRUE(ended);
  c.put(frame(kWindow, 0, 0, u32(100'000)));
  EXPECT_EQ(c.ask(get("/hello")).body, "hi");
}

TEST_P(Http2Server, Limits) {
  app.set_max_body_size(1000);
  app.set_timeouts({.idle = 5000, .read = 150, .write = 5000});
  Client c(run());
  EXPECT_EQ(c.ask(with(get("/echo/1", "POST"), {{"content-length", "1001"}}), std::string(1001, 'x'))[":status"], "413");
  EXPECT_EQ(c.ask(get("/echo/1", "POST"), std::string(1001, 'x'))[":status"], "413");
  EXPECT_EQ(c.ask(get("/echo/1", "POST"), std::string(1000, 'x')).body.size(), 1000U);
  Fields many = get("/hello");
  for (int i = 0; i < 100; ++i) many.emplace_back("x" + std::to_string(i), "v");
  EXPECT_EQ(c.ask(many)[":status"], "431");
  const uint32_t half = c.send(get("/echo/1", "POST"), false);
  EXPECT_EQ(c.wait(half)[":status"], "408");
  EXPECT_EQ(c.ask(get("/hello")).body, "hi");
}

TEST_P(Http2Server, MiddlewaresAndErrors) {
  app.use([](const Request &req, Response &res) {
    if (req.header("Authorization") == "yes") return true;
    res.status(401).body("no");
    return false;
  });
  app.get("/throw", AsyncHandler([](const Request &req, Response &res) -> Task<void> {
    if (!req.query("late").empty()) {
      res.chunk("begun");
      co_await res.flush();
    }
    throw std::runtime_error("handler");
  }));
  Client c(run());
  EXPECT_EQ(c.ask(get("/hello"))[":status"], "401");
  const Fields yes{{"authorization", "yes"}};
  EXPECT_EQ(c.ask(with(get("/hello"), yes)).body, "hi");
  EXPECT_EQ(c.ask(with(get("/throw"), yes))[":status"], "500");
  // What has begun cannot become a 500. It must not look complete either.
  EXPECT_EQ(c.ask(with(get("/throw?late=1"), yes)).reset, code(Http2Error::InternalError));
  EXPECT_EQ(c.ask(with(get("/hello"), yes)).body, "hi");
}

TEST_P(Http2Server, FilesArriveWhole) {
  const std::string path = testing::TempDir() + "qbuem_h2_file";
  std::string content(3'000'000, '\0');
  std::mt19937 g(1);
  for (char &ch : content) ch = static_cast<char>(g());
  std::ofstream(path, std::ios::binary) << content;
  app.get("/file", [&](const Request &, Response &res) { res.sendfile_path(path, content.size()); });
  Client c(run(), 1 << 20);
  EXPECT_TRUE(c.ask(get("/file")).body == content);
  const auto a = c.ask(with(get("/file"), {{"range", "bytes=1000000-1999999"}}));
  EXPECT_EQ(a[":status"], "206");
  EXPECT_TRUE(a.body == content.substr(1'000'000, 1'000'000));
  std::remove(path.c_str());
}

TEST_P(Http2Server, IdleConnectionsAreClosedAndStopLetsRequestsFinish) {
  app.set_timeouts({.idle = 150, .read = 5000, .write = 5000});
  const uint16_t port = run();
  Client idle(port);
  EXPECT_EQ(idle.ask(get("/hello")).body, "hi");
  const auto start = std::chrono::steady_clock::now();
  while (idle.step()) {}
  EXPECT_EQ(idle.went_away, 0);
  EXPECT_LT(std::chrono::steady_clock::now() - start, 1500ms);

  Client busy(port);
  const uint32_t id = busy.send(get("/later?n=5"));
  std::this_thread::sleep_for(10ms);
  app.stop();
  EXPECT_EQ(busy.wait(id).body, "5");
  while (busy.step()) {}
  EXPECT_EQ(busy.went_away, 0);
}

TEST_P(Http2Server, ClientsThatDoNotReadAreGivenUp) {
  app.set_timeouts({.idle = 5000, .read = 5000, .write = 300});
  const uint16_t port = run();
  Client c(port, 1 << 30, 4096);
  c.put(frame(kWindow, 0, 0, u32(1 << 30)));
  for (int i = 0; i < 20; ++i) (void)c.send(get("/big"));
  std::this_thread::sleep_for(100ms);
  EXPECT_EQ(app.snapshot_metrics().active_connections, 1U);
  EXPECT_EQ(Client(port).ask(get("/hello")).body, "hi"); // others are served
  wait_until_empty();
}

TEST_P(Http2Server, SilentClientsAreAskedForASignOfLife) {
  std::atomic<bool> stop{false};
  app.get("/wait", AsyncHandler([&](const Request &req, Response &res) -> Task<void> {
    res.chunk("begun");
    co_await res.flush();
    while ((!stop || !req.query("dead").empty()) && res.is_stream_open()) co_await sleep(10);
  }));
  app.set_timeouts({.idle = 100, .read = 200, .write = 5000});
  const uint16_t port = run();
  std::thread living([&] {
    Client alive(port);
    alive.answer_pings = true;
    const uint32_t id = alive.send(get("/wait"));
    while (alive.pings < 5 && alive.step()) {}
    EXPECT_FALSE(alive.answers[id].ended);
    stop = true;
    EXPECT_EQ(alive.wait(id).body, "begun");
  });
  Client dead(port); // it reads, but does not answer
  (void)dead.send(get("/wait?dead=1"));
  const auto start = std::chrono::steady_clock::now();
  while (dead.step()) {}
  EXPECT_LT(std::chrono::steady_clock::now() - start, 2s);
  living.join();
}

// Clients that come, go, reset and stop reading at any moment, with handlers on their way.
TEST_P(Http2Server, Chaos) {
  app.stream(Method::Post, "/count", [](const Request &req, Response &res) -> Task<void> {
    size_t n = 0;
    for (auto p = co_await req.read(); !p.empty(); p = co_await req.read()) n += p.size();
    res.body(std::to_string(n));
  });
  // macOS loses the reset of a connection now and then, and then only a timeout ends it.
  app.set_timeouts({.idle = 2000, .read = 3000, .write = 3000});
  const uint16_t port = run();
  std::atomic<int> wrong{0};
  std::vector<std::thread> clients;
  for (unsigned t = 0; t < 6; ++t)
    clients.emplace_back([&, t] {
      std::mt19937 g(t);
      for (int round = 0; round < 25; ++round) {
        Client c(port, 1 + g() % 200'000);
        std::vector<std::pair<uint32_t, std::string>> expected;
        for (int i = 0; i < 20; ++i) {
          switch (g() % 6) {
          case 0: expected.emplace_back(c.send(get("/hello")), "hi"); break;
          case 1: expected.emplace_back(c.send(get("/later?n=" + std::to_string(i))), std::to_string(i)); break;
          case 2: c.put(frame(kReset, 0, c.send(get(g() % 2 != 0 ? "/later" : "/big")), u32(8))); break;
          case 3: {
            const uint32_t id = c.send(get("/count", "POST"), false);
            c.put(frame(kData, 0, id, std::string(g() % 5000, 'x')));
            if (g() % 2 != 0) c.put(frame(kReset, 0, id, u32(8)));
            break;
          }
          case 4: {
            const std::string body(1 + g() % 9000, 'c');
            const uint32_t id = c.send(get("/count", "POST"), false);
            c.put(frame(kData, kEnd, id, body));
            expected.emplace_back(id, std::to_string(body.size()));
            break;
          }
          default: (void)c.send(get("/big")); break;
          }
        }
        if (g() % 3 != 0) // else it leaves in the middle
          for (const auto &[id, body] : expected)
            if (c.wait(id).body != body) ++wrong;
      }
    });
  for (auto &t : clients) t.join();
  EXPECT_EQ(wrong, 0);
  wait_until_empty();
}
