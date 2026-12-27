/**
 * @file tests/http/http2_test.cpp
 * @brief HTTP/2: the protocol without sockets, and a real App spoken to in frames.
 *
 * What a client may do wrong is covered by h2spec and by the fuzz target as well.
 */

#include "elsewhere.hpp"
#include "http2_client.hpp"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <functional>
#include <random>
#include <thread>

using namespace h2test;
using namespace qbuem;
using namespace std::chrono_literals;

namespace {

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
      with(get("/"), {{"host", "other"}, {"host", "test"}}),
      {{":method", "GET"}, {":scheme", "http"}, {":path", "/"}, {"host", "a"}, {"host", "a"}},
      {{":method", "GET"}, {":scheme", "http"}, {":path", "/"}, {"host", "a/b"}},
      {{":method", "GET"}, {":scheme", "http"}, {":path", "/"}, {":authority", "user@test"}},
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

TEST(Http2Core, WhatAnOpenStreamMayStillReceive) {
  const std::string open = frame(kHeaders, kEndHeaders, 1, block(get("/", "POST")));
  const std::string five = frame(kHeaders, kEndHeaders, 1, block(with(get("/", "POST"), {{"content-length", "5"}})));
  const auto reset_by = [](const std::string &first, const std::string &then) {
    Core c;
    c.events.answer = false;
    EXPECT_TRUE(c.put(first));
    return c.reset_after(then);
  };
  const std::string sum = block({{"x-sum", "1"}});
  // Trailers
  EXPECT_EQ(reset_by(five, frame(kData, 0, 1, "12345") + frame(kHeaders, kEnd | kEndHeaders, 1, sum)), -1);
  EXPECT_EQ(reset_by(five, frame(kData, 0, 1, "1234") + frame(kHeaders, kEnd | kEndHeaders, 1, sum)), code(Http2Error::ProtocolError));
  EXPECT_EQ(reset_by(open, frame(kHeaders, kEndHeaders, 1, sum)), code(Http2Error::ProtocolError)) << "not the end";
  EXPECT_EQ(reset_by(open, frame(kHeaders, kEnd | kEndHeaders, 1, block({{":path", "/"}}))), code(Http2Error::ProtocolError));
  EXPECT_EQ(reset_by(open, frame(kHeaders, kEnd | kEndHeaders, 1, sum) + frame(kHeaders, kEnd | kEndHeaders, 1, sum)),
            code(Http2Error::StreamClosed));
  // Data
  EXPECT_EQ(reset_by(five, frame(kData, 0, 1, "123456")), code(Http2Error::ProtocolError));
  EXPECT_EQ(reset_by(five, frame(kData, kEnd, 1, "1234")), code(Http2Error::ProtocolError));
  EXPECT_EQ(reset_by(open, frame(kData, kEnd, 1, "1") + frame(kData, 0, 1, "2")), code(Http2Error::StreamClosed));
  EXPECT_EQ(reset_by(open + frame(kReset, 0, 1, u32(8)), frame(kData, 0, 1, "2")), code(Http2Error::StreamClosed));
  // Windows and priorities
  EXPECT_EQ(reset_by(open, frame(kWindow, 0, 1, u32(0))), code(Http2Error::ProtocolError));
  EXPECT_EQ(reset_by(open, frame(kWindow, 0, 1, u32(0x7FFFFFFF))), code(Http2Error::FlowControlError));
  EXPECT_EQ(reset_by(open, frame(kPriority, 0, 1, "1234")), code(Http2Error::FrameSizeError));
  EXPECT_EQ(reset_by(open, frame(kPriority, 0, 1, u32(1) + "x")), code(Http2Error::ProtocolError)) << "depends on itself";
  EXPECT_EQ(reset_by(open, frame(kPriority, 0, 1, u32(3) + "x")), -1);

  // The trailers are the end of the request, and nothing else.
  Core c;
  ASSERT_TRUE(c.put(open + frame(kData, 0, 1, "body") + frame(kHeaders, kEnd | kEndHeaders, 1, sum)));
  (void)c.out();
  EXPECT_EQ(c.events.log, "H1 C1 X1 ");
  EXPECT_EQ(c.events.bodies[1], "body");
  EXPECT_EQ(c.error_after(frame(kHeaders, kEnd | kEndHeaders, 1, sum)), code(Http2Error::StreamClosed));
}

TEST(Http2Core, FramesOfLittleInterest) {
  constexpr uint8_t kWithPriority = 0x20;
  const auto on_fresh = [](std::string_view wire) { return Core().error_after(wire); };
  EXPECT_EQ(on_fresh(frame(kGoAway, 0, 1, u32(0) + u32(0))), code(Http2Error::ProtocolError));
  EXPECT_EQ(on_fresh(frame(kGoAway, 0, 0, "1234")), code(Http2Error::FrameSizeError));
  EXPECT_EQ(on_fresh(frame(kPriority, 0, 0, u32(1) + "x")), code(Http2Error::ProtocolError));
  EXPECT_EQ(on_fresh(frame(kPriority, 0, 1, "1234")), code(Http2Error::FrameSizeError)); // no such stream
  EXPECT_EQ(on_fresh(frame(kHeaders, kEnd | kEndHeaders | kWithPriority, 1, "1234")), code(Http2Error::FrameSizeError));
  EXPECT_EQ(on_fresh(frame(kHeaders, kEnd | kEndHeaders | kWithPriority, 1, u32(1) + "x" + block(get("/")))), code(Http2Error::ProtocolError));
  EXPECT_EQ(on_fresh(frame(kSettings, 0, 0, setting(2, 2))), code(Http2Error::ProtocolError));      // ENABLE_PUSH
  EXPECT_EQ(on_fresh(frame(kSettings, 0, 0, setting(5, 16383))), code(Http2Error::ProtocolError));  // MAX_FRAME_SIZE
  EXPECT_EQ(on_fresh(frame(kSettings, 0, 0, setting(5, 1U << 24U))), code(Http2Error::ProtocolError));
  EXPECT_EQ(on_fresh(frame(kSettings, 0, 0, setting(4, 0x80000000U))), code(Http2Error::FlowControlError));
  EXPECT_EQ(on_fresh(frame(kSettings, 0, 0, setting(2, 0) + setting(5, 16384) + setting(0x99, 7))), -1);

  Core c;
  ASSERT_TRUE(c.put(frame(0x77, 0xFF, 5, "whatever")));
  ASSERT_TRUE(c.put(frame(kHeaders, kEnd | kEndHeaders | kWithPriority, 1, u32(0) + "x" + block(get("/")))));
  EXPECT_FALSE(c.session.is_going_away());
  c.events.answer = false;
  ASSERT_TRUE(c.put(frame(kHeaders, kEnd | kEndHeaders, 3, block(get("/")))));
  ASSERT_TRUE(c.put(frame(kGoAway, 0, 0, u32(0) + u32(0)))); // what it has asked for it still gets
  (void)c.out();
  EXPECT_TRUE(c.session.is_going_away());
  ASSERT_TRUE(c.put(frame(kHeaders, kEnd | kEndHeaders, 5, block(get("/"))))); // but nothing new
  EXPECT_EQ(c.session.stream_count(), 1U);
}

TEST(Http2Core, SendNow) {
  Core c;
  c.events.answer = false;
  ASSERT_TRUE(c.put(frame(kSettings, 0, 0, setting(4, 10)) + frame(kHeaders, kEndHeaders, 1, block(get("/", "POST")))));
  Http2Stream *stream = nullptr;
  c.session.for_each([&](Http2Stream &s) { stream = &s; });
  ASSERT_NE(stream, nullptr);
  std::string b;
  HpackEncoder::status(b, 200);
  c.session.send_header(*stream, b, false);
  c.session.output().clear();
  c.session.send(*stream, "12345678", false);
  c.session.send_now(*stream, 100);
  EXPECT_FALSE(stream->is_sending());
  EXPECT_EQ(c.session.output().size(), 17U);
  c.session.send(*stream, "abc", false); // 2 bytes are left of the window
  c.session.send_now(*stream, 100);
  EXPECT_TRUE(stream->is_sending()) << "waits as a whole";
  EXPECT_EQ(c.session.output().size(), 17U);
  ASSERT_TRUE(c.put(frame(kWindow, 0, 1, u32(100))));
  c.session.send_now(*stream, 5);
  EXPECT_TRUE(stream->is_sending()) << "there is too much already";
  const auto all = c.out();
  ASSERT_EQ(all.size(), 2U);
  EXPECT_EQ(all[1].payload, "abc");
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

TEST_P(Http2Server, ExpectContinue) {
  Client c(run());
  const Fields f = with(get("/echo/1", "POST"), {{"expect", "100-continue"}, {"content-length", "2"}});
  const uint32_t id = c.send(f, false);
  while (c.answers[id].fields.empty() && c.step()) {}
  EXPECT_EQ(c.answers[id][":status"], "100");
  c.answers[id].fields.clear();
  c.put(frame(kData, kEnd, id, "ok"));
  const Answer a = c.wait(id);
  EXPECT_EQ(a[":status"], "200");
  EXPECT_EQ(a.body, "ok");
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

/// The answer is over, and the client still has something to say.
TEST_P(Http2Server, AnsweredBeforeTheEndOfTheRequest) {
  app.stream(Method::Post, "/early", [](const Request &, Response &res) -> Task<void> {
    res.chunk("enough");
    co_await res.flush();
  });
  Client c(run());
  const uint32_t id = c.send(get("/early", "POST"), false);
  const Answer a = c.wait(id);
  EXPECT_EQ(a.body, "enough");
  EXPECT_EQ(a.reset, -1);
  c.put(frame(kData, kEnd, id, "more"));
  EXPECT_EQ(c.ask(get("/hello")).body, "hi");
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

namespace {
// Handlers that never wait, wait here, or go on in another thread, and end or fail there.
struct InAnotherThread {
  bool await_ready() const noexcept { return false; }
  void await_suspend(std::coroutine_handle<> h) const {
    resume_in_another_thread(h);
  }
  void await_resume() const noexcept {}
};
void add_wanderer(App &app) {
  app.on_error([](std::exception_ptr e, const Request &, Response &res) {
    try {
      std::rethrow_exception(e);
    } catch (const std::exception &x) {
      res.status(503).body(x.what());
    }
  });
  app.get("/wander", AsyncHandler([](const Request &req, Response &res) -> Task<void> {
    const std::string_view how = req.query("how");
    for (const char step : how) {
      if (step == 'h') co_await sleep(1);
      if (step == 't') co_await InAnotherThread{};
      if (step == 'f') co_await res.flush();
      if (step == 'c') res.chunk("c");
      if (step == 'x') throw std::runtime_error("thrown");
      if (step == 'b') res.body("b");
    }
  }));
}
// One that waits, or not, in this thread or another, before and after the handler.
void add_wandering_middlewares(App &app) {
  const auto wander = [](const Request &, Response &, NextFn next) -> Task<bool> {
    static std::atomic<unsigned> turn{0};
    const unsigned t = turn++;
    if (t % 2 == 1) co_await InAnotherThread{};
    if (t % 3 == 1) {
      auto rest = next(); // begins now
      co_await InAnotherThread{};
      co_await rest;
    } else {
      co_await next();
    }
    if (t % 5 == 1) co_await sleep(1);
    if (t % 5 == 2) co_await InAnotherThread{};
    co_return true;
  };
  app.use_async(wander);
  app.use([](const Request &, Response &) { return true; });
  app.use_async(wander);
}
constexpr std::array<std::pair<std::string_view, std::string_view>, 12> kWanderings{{
    {"b", "b"}, {"x", "thrown"}, {"hb", "b"}, {"hx", "thrown"}, {"tb", "b"}, {"tx", "thrown"}, {"bt", "b"},
    {"tbtbt", "b"}, {"cfc", "cc"}, {"tcfcft", "cc"}, {"cftcfhc", "ccc"}, {"cfcftcfcf", "cccc"}}};
} // namespace

// Handlers of streams that were taken back count until they end. With too many of them the server refuses.
Answer ask_until_served(Client &c, const Fields &request) {
  for (int i = 0;; ++i) {
    Answer a = c.ask(request);
    if (a.reset != code(Http2Error::RefusedStream) || i == 5000) return a;
    std::this_thread::sleep_for(1ms);
  }
}

TEST_P(Http2Server, HandlersMayEndInAnyThread) {
  add_wanderer(app);
  Client c(run());
  for (int i = 0; i < 40; ++i) {
    std::vector<std::pair<uint32_t, std::string_view>> asked; // all at once
    for (const auto &[how, answer] : kWanderings) asked.emplace_back(c.send(get("/wander?how=" + std::string(how))), answer);
    for (const auto &[id, answer] : asked) {
      const Answer a = c.wait(id);
      EXPECT_EQ(a.body, answer);
      EXPECT_EQ(a[":status"], answer == "thrown" ? "503" : "200");
    }
  }
  // Streams that are taken back while a handler is somewhere else.
  for (int i = 0; i < 200; ++i) {
    const uint32_t id = c.send(get("/wander?how=" + std::string(kWanderings[static_cast<size_t>(i) % 12].first)));
    c.put(frame(kReset, 0, id, u32(8)));
    if (i % 20 == 0) EXPECT_EQ(ask_until_served(c, get("/hello")).body, "hi");
  }
}

TEST_P(Http2Server, HandlersAndMiddlewaresMayEndInAnyThread) {
  add_wandering_middlewares(app);
  add_wanderer(app);
  Client c(run());
  for (int i = 0; i < 40; ++i) {
    std::vector<std::pair<uint32_t, std::string_view>> asked; // all at once
    for (const auto &[how, answer] : kWanderings) asked.emplace_back(c.send(get("/wander?how=" + std::string(how))), answer);
    for (const auto &[id, answer] : asked) {
      const Answer a = c.wait(id);
      EXPECT_EQ(a.body, answer);
      EXPECT_EQ(a[":status"], answer == "thrown" ? "503" : "200");
    }
  }
  // Streams that are taken back while a handler is somewhere else.
  for (int i = 0; i < 200; ++i) {
    const uint32_t id = c.send(get("/wander?how=" + std::string(kWanderings[static_cast<size_t>(i) % 12].first)));
    c.put(frame(kReset, 0, id, u32(8)));
    if (i % 20 == 0) EXPECT_EQ(ask_until_served(c, get("/hello")).body, "hi");
  }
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
  const std::string path = testing::TempDir() + "qbuem_h2_file_" + std::to_string(::getpid());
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

TEST_P(Http2Server, AFileThatGetsShorterEndsTheStream) {
  const std::string path = "/tmp/qbuem_h2_shorter_" + std::to_string(::getpid());
  constexpr size_t kSize = 5 << 20;
  std::ofstream(path) << std::string(kSize, 'x');
  app.get("/file", [&](const Request &, Response &res) { res.sendfile_path(path, kSize); });
  app.get("/fine", [](const Request &, Response &res) { res.body("ok"); });
  Client c(run());
  const uint32_t id = c.send(get("/file"));
  while (c.answers[id].body.empty() && c.step()) {} // the window is small, so there is much to come
  ASSERT_EQ(::truncate(path.c_str(), 10), 0);
  const Answer a = c.wait(id);
  EXPECT_EQ(a[":status"], "200");
  EXPECT_EQ(a.reset, code(Http2Error::InternalError)) << "it must not look complete";
  EXPECT_LT(a.body.size(), kSize);
  EXPECT_EQ(c.ask(get("/fine")).body, "ok") << "the connection goes on";
  std::remove(path.c_str());
}

// The first bytes may come one by one, and then it is a connection that has not asked for anything yet.
TEST_P(Http2Server, ThePrefaceMayComeInParts) {
  app.get("/fine", [](const Request &, Response &res) { res.body("ok"); });
  const uint16_t port = run();
  Client c(port, 65535, 0, 2);
  EXPECT_EQ(c.ask(get("/fine")).body, "ok");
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

// Slowloris: connections that cost the client nothing must not stay for ever.
TEST_P(Http2Server, AlmostNothingIsNoRequest) {
  app.set_timeouts({.idle = 600, .read = 200, .write = 5000});
  const uint16_t port = run();
  const std::string ping = frame(kPing, 0, 0, "12345678");
  const std::string header = block(get("/hello"));
  struct Way {
    const char *name;
    std::string first;
    std::string again;
    std::chrono::milliseconds limit;
  };
  const std::vector<Way> ways{
      {.name = "pings", .first = "", .again = ping, .limit = 600ms},
      {.name = "a block without an end", .first = frame(kHeaders, kEnd, 3, header), .again = frame(kContinuation, 0, 3), .limit = 200ms},
      {.name = "a frame without an end", .first = frame(kHeaders, kEnd | kEndHeaders, 3, std::string(1000, 'x')).substr(0, 20), .again = "x", .limit = 200ms},
      {.name = "nothing after a block has begun", .first = frame(kHeaders, kEnd, 3, header), .again = "", .limit = 200ms},
  };
  std::vector<std::thread> clients; // NOLINT: joined below
  for (const Way &w : ways)
    clients.emplace_back([&w, port] {
      Client c(port);
      EXPECT_EQ(c.ask(get("/hello")).body, "hi"); // also: no SETTINGS in the middle of a block
      c.put(w.first);
      std::atomic<bool> over{false};
      std::thread more([&] {
        while (!over) {
          c.put(w.again);
          std::this_thread::sleep_for(20ms);
        }
      });
      const auto begun = std::chrono::steady_clock::now();
      while (c.step()) {}
      const auto took = std::chrono::steady_clock::now() - begun;
      over = true;
      more.join();
      EXPECT_GE(took, w.limit - 20ms) << w.name;
      EXPECT_LT(took, w.limit + 3s) << w.name;
    });
  for (auto &t : clients) t.join();
}

// But each request has its own time, and what is on its way when the server looks need not be the same as the last time.
TEST_P(Http2Server, SlowClientsThatGetAheadStay) {
  app.set_timeouts({.idle = 5000, .read = 1000, .write = 5000});
  Client c(run());
  const auto end = std::chrono::steady_clock::now() + 2500ms;
  int done = 0;
  for (; std::chrono::steady_clock::now() < end; ++done) {
    uint32_t id = 0;
    std::string all = c.request(get("/echo/1", "POST"), id);
    all += frame(kData, kEnd, id, "body"); // not in one expression: which side is first is up to the compiler
    for (size_t at = 0; at < all.size(); at += 8) {
      c.put(std::string_view(all).substr(at, 8));
      std::this_thread::sleep_for(5ms);
    }
    ASSERT_EQ(c.wait(id).body, "body") << done;
  }
  EXPECT_GE(done, 3);
}

// Its windows are open, but the socket is full for a while.
TEST_P(Http2Server, ASocketWithoutRoom) {
  const std::string text(8'000'000, 'z');
  app.get("/large", [&](const Request &, Response &res) { res.body(text); });
  Client c(run(), 0x7FFFFFFF, 4096);
  c.give_back = false;
  c.put(frame(kWindow, 0, 0, u32(1U << 30U)));
  const uint32_t one = c.send(get("/large"));
  const uint32_t two = c.send(get("/large"));
  std::this_thread::sleep_for(100ms);
  EXPECT_TRUE(c.wait(one).body == text);
  EXPECT_TRUE(c.wait(two).body == text);
}

// So many of these at once end a connection. In the course of time they are no attack.
TEST_P(Http2Server, NuisancesAreForgottenAfterASecond) {
  Client c(run());
  std::string many;
  for (int i = 0; i < 700; ++i) many += frame(kPing, 0, 0, "12345678");
  for (int i = 0; i < 3; ++i) {
    c.put(many);
    std::this_thread::sleep_for(2100ms); // it looks once a second
  }
  EXPECT_EQ(c.ask(get("/hello"))[":status"], "200");
  c.put(many + many);
  while (c.step()) {}
  EXPECT_EQ(c.went_away, code(Http2Error::EnhanceYourCalm));
}

TEST_P(Http2Server, ClientsThatDoNotReadAreGivenUp) {
  app.set_timeouts({.idle = 5000, .read = 5000, .write = 300});
  const uint16_t port = run();
  Client c(port, 1 << 30, 4096);
  c.put(frame(kWindow, 0, 0, u32(1 << 30)));
  for (int i = 0; i < 20; ++i) (void)c.send(get("/big"));
  for (int i = 0; i < 20'000 && app.snapshot_metrics().active_connections == 0; ++i) std::this_thread::sleep_for(1ms);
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

// The first look at a connection may come before anything has been sent to it, if there is much to do. It was given up then,
// as one that had taken nothing since the machine was started.
TEST_P(Http2Server, ALateStartIsNoSilence) {
  app.get("/late", [this](const Request &, Response &res) {
    std::this_thread::sleep_for(8ms); // so that the timer is due
    res.body(big);
  });
  app.set_timeouts({.idle = 20, .read = 5000, .write = 5000}); // it looks every 5 ms
  const uint16_t port = run();
  for (int i = 0; i < 100; ++i) {
    Client c(port, 1 << 20);
    const uint32_t id = c.send(get("/late"));
    while (c.answers[id].body.empty() && c.step()) {}
    ASSERT_FALSE(c.answers[id].body.empty()) << i;
  }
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
        c.patience = 3s;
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
          {
            const Answer a = c.wait(id);
            if (a.body == body || c.age() >= c.patience) continue;
            ++wrong;
            std::fprintf(stderr, "stream %u: status %s, reset %lld, %zu bytes instead of %zu, after %lld ms\n", id, a[":status"].c_str(),
                         static_cast<long long>(a.reset), a.body.size(), body.size(), static_cast<long long>(c.age().count()));
          }
      }
    });
  for (auto &t : clients) t.join();
  EXPECT_EQ(wrong, 0);
  wait_until_empty();
}

TEST(Http2Off, IsNotUnderstoodThen) {
  App app(1);
  app.set_signal_handling(false);
  app.set_http2(false);
  app.set_busy_poll(std::chrono::microseconds(50));
  app.get("/hello", [](const Request &, Response &res) { res.body("hi"); });
  std::thread t([&] { EXPECT_TRUE(app.listen(0)); });
  while (app.port() == 0) std::this_thread::sleep_for(1ms);
  {
    Client c(app.port());
    const uint32_t id = c.send(get("/hello"));
    while (c.step()) {}
    EXPECT_FALSE(c.answers[id].ended);
  }
  app.stop();
  t.join();
}
