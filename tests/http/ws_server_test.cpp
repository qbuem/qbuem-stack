/**
 * @file tests/http/ws_server_test.cpp
 * @brief Coverage for the high-level WsServer (include/qbuem/server/ws_server.hpp).
 *
 *   A) Pure units (no sockets): ws_is_valid_utf8() edge cases and
 *      WebSocketHandler::encode_header() length-encoding correctness.
 *
 *   B) WsServer over a socketpair(2), driven on a single-thread Dispatcher
 *      (every awaiter/callback registers on the same thread-local Reactor —
 *      no cross-reactor resume). A blocking client thread performs the
 *      handshake and exercises: echo, fragmentation reassembly, Ping→Pong,
 *      the Close handshake, and a strict-protocol rejection (unmasked frame).
 *
 *   C) WsServer::listen() end-to-end over loopback: accept → HTTP upgrade
 *      parse → handshake → echo (smoke test).
 *
 * The server lives on the reactor thread; the client uses blocking I/O on a
 * separate OS thread with SO_RCVTIMEO so a missing reply fails fast instead of
 * hanging. Connections are always torn down on the reactor thread (client
 * sends Close / closes the socket) before the server is destroyed.
 */

#include "test.hpp"

#include "blocking_io.hpp"
#include "reactor_kinds.hpp"

#include <qbuem/core/dispatcher.hpp>
#include <qbuem/core/task.hpp>
#include <qbuem/http/parser.hpp>
#include <qbuem/http/request.hpp>
#include <qbuem/server/ws_server.hpp>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <future>
#include <mutex>
#include <random>
#include <netinet/in.h>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <sys/time.h>
#include <thread>
#include <unistd.h>
#include <vector>

using namespace qbuem;
using namespace std::chrono_literals;

namespace {

// ─── Test harness ────────────────────────────────────────────────────────────

bool run_until(Dispatcher& disp, const std::atomic<bool>& done,
               std::chrono::milliseconds timeout) {
  std::jthread t([&] { disp.run(); });
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  bool ok = false;
  while (std::chrono::steady_clock::now() < deadline) {
    if (done.load(std::memory_order_acquire)) { ok = true; break; }
    std::this_thread::sleep_for(2ms);
  }
  disp.stop();
  return ok;
}

// A blocking WebSocket client over a raw fd. Server→client frames are unmasked;
// client→server frames are masked (RFC 6455 §5.1).
struct BlockingWsClient {
  int fd;
  std::vector<uint8_t> buf;

  explicit BlockingWsClient(int f) : fd(f) {
    timeval tv{};
    tv.tv_sec = 2;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
  }

  // Read and discard the HTTP/1.1 101 response (through the blank line).
  bool read_handshake(std::string& out) {
    out.clear();
    char c;
    while (out.find("\r\n\r\n") == std::string::npos) {
      ssize_t n = blocking_read(fd, &c, 1);
      if (n < 0) ADD_FAILURE() << "after " << out.size() << " bytes: " << std::strerror(errno);
      if (n <= 0) return false;
      out.push_back(c);
      if (out.size() > 4096) return false;
    }
    return true;
  }

  void send(WsFrame::Opcode op, std::string_view payload, bool fin = true) {
    WsFrame f;
    f.opcode = op;
    f.fin = fin;
    f.payload.assign(payload.begin(), payload.end());
    auto bytes = WebSocketHandler::encode_frame(f, /*mask=*/true);
    size_t off = 0;
    while (off < bytes.size()) {
      ssize_t n = blocking_write(fd, bytes.data() + off, bytes.size() - off);
      if (n <= 0) return;
      off += static_cast<size_t>(n);
    }
  }

  // Send a raw (possibly malformed) frame verbatim.
  void send_raw(std::span<const uint8_t> bytes) {
    size_t off = 0;
    while (off < bytes.size()) {
      ssize_t n = blocking_write(fd, bytes.data() + off, bytes.size() - off);
      if (n <= 0) return;
      off += static_cast<size_t>(n);
    }
  }

  // Read the next complete frame from the server.
  bool recv(WsFrame& out) {
    for (;;) {
      size_t consumed = 0;
      auto r = WebSocketHandler::decode_frame(
          std::span<const uint8_t>(buf.data(), buf.size()), consumed);
      if (r) {
        out = std::move(*r);
        buf.erase(buf.begin(), buf.begin() + static_cast<std::ptrdiff_t>(consumed));
        return true;
      }
      uint8_t tmp[2048];
      ssize_t n = blocking_read(fd, tmp, sizeof(tmp));
      if (n <= 0) return false;
      buf.insert(buf.end(), tmp, tmp + n);
    }
  }
};

std::string frame_text(const WsFrame& f) {
  return std::string(f.payload.begin(), f.payload.end());
}

// Build a minimal HTTP/1.1 WebSocket upgrade request and parse it into a Request.
Request make_upgrade_request() {
  static constexpr std::string_view raw =
      "GET /ws HTTP/1.1\r\n"
      "Host: localhost\r\n"
      "Upgrade: websocket\r\n"
      "Connection: Upgrade\r\n"
      "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
      "Sec-WebSocket-Version: 13\r\n"
      "\r\n";
  HttpParser parser;
  Request req;
  (void)parser.parse(raw, req);
  return req;
}

// Coroutine that upgrades a server-side fd on the reactor thread.
Task<void> serve_on_reactor(WsServer<>* server, int fd, Request req) {
  (void)server->serve_connection(fd, std::move(req));
  co_return;
}

} // namespace

// ─── A) Pure units ───────────────────────────────────────────────────────────

TEST(WsMemory, IsGivenBack) {
  std::vector<std::byte> v(1000);
  detail::give_memory_back(v);
  EXPECT_EQ(v.capacity(), 0U);
}

TEST(WsUtf8, AcceptsValidSequences) {
  auto ok = [](std::string_view s) {
    return ws_is_valid_utf8(reinterpret_cast<const uint8_t*>(s.data()), s.size());
  };
  EXPECT_TRUE(ok(""));
  EXPECT_TRUE(ok("hello world"));
  EXPECT_TRUE(ok("\xC3\xA9"));             // é  (U+00E9, 2 bytes)
  EXPECT_TRUE(ok("\xE2\x82\xAC"));         // €  (U+20AC, 3 bytes)
  EXPECT_TRUE(ok("\xF0\x9F\x98\x80"));     // 😀 (U+1F600, 4 bytes)
  EXPECT_TRUE(ok("\xEC\x95\x88\xEB\x85\x95")); // "안녕" (Korean)
}

TEST(WsUtf8, RejectsMalformedSequences) {
  auto bad = [](std::initializer_list<uint8_t> bytes) {
    std::vector<uint8_t> v(bytes);
    return !ws_is_valid_utf8(v.data(), v.size());
  };
  EXPECT_TRUE(bad({0x80}));                   // lone continuation byte
  EXPECT_TRUE(bad({0xC0, 0x80}));             // overlong 2-byte
  EXPECT_TRUE(bad({0xE0, 0x80, 0x80}));       // overlong 3-byte
  EXPECT_TRUE(bad({0xF0, 0x80, 0x80, 0x80})); // overlong 4-byte
  EXPECT_TRUE(bad({0xED, 0xA0, 0x80}));       // UTF-16 surrogate U+D800
  EXPECT_TRUE(bad({0xF5, 0x80, 0x80, 0x80})); // > U+10FFFF
  EXPECT_TRUE(bad({0xC3}));                    // truncated 2-byte
  EXPECT_TRUE(bad({0xE2, 0x82}));             // truncated 3-byte
  EXPECT_TRUE(bad({0xC3, 0x28}));             // bad continuation
}

TEST(WsEncodeHeader, LengthEncodings) {
  std::array<uint8_t, WebSocketHandler::kMaxHeaderBytes> h{};

  // < 126 → 2-byte header, FIN + Binary.
  size_t n = WebSocketHandler::encode_header(h.data(), WsFrame::Opcode::Binary,
                                             5, /*fin=*/true, /*mask=*/false);
  EXPECT_EQ(n, 2u);
  EXPECT_EQ(h[0], 0x82);            // FIN | Binary
  EXPECT_EQ(h[1], 5);

  // 126..65535 → 4-byte header.
  n = WebSocketHandler::encode_header(h.data(), WsFrame::Opcode::Text, 200);
  EXPECT_EQ(n, 4u);
  EXPECT_EQ(h[0], 0x81);            // FIN | Text
  EXPECT_EQ(h[1], 126);
  EXPECT_EQ((h[2] << 8) | h[3], 200);

  // > 65535 → 10-byte header.
  n = WebSocketHandler::encode_header(h.data(), WsFrame::Opcode::Binary, 70000);
  EXPECT_EQ(n, 10u);
  EXPECT_EQ(h[1], 127);

  // Masked → +4 bytes for the key, MASK bit set.
  std::array<uint8_t, 4> key{1, 2, 3, 4};
  n = WebSocketHandler::encode_header(h.data(), WsFrame::Opcode::Text, 1,
                                      /*fin=*/true, /*mask=*/true, key);
  EXPECT_EQ(n, 6u);
  EXPECT_EQ(h[1] & 0x80, 0x80);
}

TEST(WsDecodeFrame, ExposesRsvBits) {
  // FIN + RSV1 + Text, unmasked, empty payload.
  std::array<uint8_t, 2> bytes{0xC1, 0x00};
  size_t consumed = 0;
  auto r = WebSocketHandler::decode_frame(bytes, consumed);
  ASSERT_TRUE(r.has_value());
  EXPECT_TRUE(r->rsv1);
  EXPECT_FALSE(r->rsv2);
  EXPECT_FALSE(r->rsv3);
  EXPECT_EQ(consumed, 2u);
}

// ─── B) WsServer over socketpair ─────────────────────────────────────────────

TEST(WsServer, HandshakeEchoFragmentationControlClose) {
  int sv[2];
  ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, sv), 0);

  std::atomic<bool> opened{false};
  std::atomic<bool> closed{false};
  std::atomic<int>  msg_count{0};
  std::vector<std::string> messages; // reactor-thread only

  // Dispatcher first → the reactor outlives the WsServer destructor.
  Dispatcher disp(1);
  WsServer<> server({
      .on_open    = [&](auto) { opened.store(true); },
      .on_message = [&](auto conn, WsMessage m) {
        messages.emplace_back(m.text());
        msg_count.fetch_add(1);
        conn->send_text(m.text()); // echo
      },
      .on_close   = [&](auto, uint16_t) { closed.store(true); },
  });

  disp.spawn(serve_on_reactor(&server, sv[0], make_upgrade_request()));

  std::string client_log;
  std::jthread client([&] {
    BlockingWsClient c(sv[1]);
    std::string hs;
    if (!c.read_handshake(hs)) { client_log = "no-handshake"; return; }
    if (hs.find("101 Switching Protocols") == std::string::npos ||
        hs.find("Sec-WebSocket-Accept:") == std::string::npos) {
      client_log = "bad-handshake";
      return;
    }

    WsFrame f;

    // 1) Single-frame echo.
    c.send(WsFrame::Opcode::Text, "hello");
    if (!c.recv(f) || frame_text(f) != "hello") { client_log = "echo-fail"; return; }

    // 2) Fragmented message: "foo" (fin=0) + "bar" (continuation, fin=1).
    c.send(WsFrame::Opcode::Text, "foo", /*fin=*/false);
    c.send(WsFrame::Opcode::Continuation, "bar", /*fin=*/true);
    if (!c.recv(f) || frame_text(f) != "foobar") { client_log = "frag-fail"; return; }

    // 3) Ping → Pong (payload echoed).
    c.send(WsFrame::Opcode::Ping, "pq");
    if (!c.recv(f) || f.opcode != WsFrame::Opcode::Pong ||
        frame_text(f) != "pq") { client_log = "ping-fail"; return; }

    // 4) Close handshake.
    c.send(WsFrame::Opcode::Close, "");
    if (!c.recv(f) || f.opcode != WsFrame::Opcode::Close) {
      client_log = "close-fail";
      return;
    }
    client_log = "ok";
  });

  bool ok = run_until(disp, closed, 3s);
  client.join();

  EXPECT_TRUE(ok) << "server never reported close";
  EXPECT_EQ(client_log, "ok");
  EXPECT_TRUE(opened.load());
  EXPECT_TRUE(closed.load());
  ASSERT_EQ(msg_count.load(), 2);
  EXPECT_EQ(messages[0], "hello");
  EXPECT_EQ(messages[1], "foobar");
}

// The connection may end in the middle of on_message(): the message has to stay readable. It
// arrives in two parts, so that it is in a buffer of the connection.
TEST(WsServer, AnswersSomebodyWhoHasGone) {
  std::array<int, 2> sv{};
  ASSERT_EQ(::socketpair(AF_UNIX, SOCK_STREAM, 0, sv.data()), 0);
  std::atomic<bool> gone{false};
  std::atomic<bool> closed{false};
  std::atomic<int> errors{0};
  Dispatcher disp(1);
  WsServer<> server({.on_message =
                         [&](auto c, WsMessage m) {
                           while (!gone) std::this_thread::sleep_for(1ms);
                           c->send_text(m.text());
                         },
                     .on_close = [&](auto, uint16_t code) {
                       EXPECT_EQ(code, kWsAbnormalClosure);
                       closed = true;
                     },
                     .on_error = [&](auto, std::error_code) { ++errors; }});
  disp.spawn(serve_on_reactor(&server, sv[0], make_upgrade_request()));
  std::jthread client([&] {
    BlockingWsClient c(sv[1]);
    std::string hs;
    EXPECT_TRUE(c.read_handshake(hs));
    c.send(WsFrame::Opcode::Text, "hello");
    ::close(sv[1]);
    gone = true;
  });
  EXPECT_TRUE(run_until(disp, closed, 10s));
  EXPECT_EQ(errors, 1);
}

/// The rest of a message waits until the client reads, and it never will.
TEST(WsServer, SendsToSomebodyWhoStopsReading) {
  std::array<int, 2> sv{};
  ASSERT_EQ(::socketpair(AF_UNIX, SOCK_STREAM, 0, sv.data()), 0);
  std::atomic<bool> sent{false};
  std::atomic<bool> closed{false};
  std::atomic<int> errors{0};
  Dispatcher disp(1);
  WsServer<> server({.on_message =
                         [&](auto c, WsMessage) {
                           EXPECT_TRUE(c->send_text(std::string(4'000'000, 'x')));
                           sent = true;
                         },
                     .on_close = [&](auto, uint16_t code) {
                       EXPECT_EQ(code, kWsAbnormalClosure);
                       closed = true;
                     },
                     .on_error = [&](auto, std::error_code) { ++errors; }});
  disp.spawn(serve_on_reactor(&server, sv[0], make_upgrade_request()));
  std::jthread client([&] {
    BlockingWsClient c(sv[1]);
    std::string hs;
    EXPECT_TRUE(c.read_handshake(hs));
    c.send(WsFrame::Opcode::Text, "hello");
    while (!sent) std::this_thread::sleep_for(1ms);
    ::shutdown(sv[1], SHUT_RD);
    std::array<char, 65536> rest{}; // some systems tell the other end only when there is room again
    while (blocking_read(sv[1], rest.data(), rest.size()) > 0) {}
    const auto end = std::chrono::steady_clock::now() + 1s; // and macOS only when the other end is closed
    while (!closed && std::chrono::steady_clock::now() < end) std::this_thread::sleep_for(1ms);
    ::close(sv[1]);
  });
  EXPECT_TRUE(run_until(disp, closed, 10s));
  EXPECT_EQ(errors, 1);
}

/// Others get their turn although one has a lot to say.
TEST(WsServer, MuchThatIsThereAtOnce) {
  std::array<int, 2> sv{};
  ASSERT_EQ(::socketpair(AF_UNIX, SOCK_STREAM, 0, sv.data()), 0);
  const int large = 3 << 20; // some systems give less: then it comes in parts
  (void)::setsockopt(sv[0], SOL_SOCKET, SO_RCVBUF, &large, sizeof(large));
  (void)::setsockopt(sv[1], SOL_SOCKET, SO_SNDBUF, &large, sizeof(large));
  std::atomic<size_t> got{0};
  std::atomic<bool> closed{false};
  Dispatcher disp(1);
  WsServer<> server({.on_message = [&](auto, WsMessage m) { got += m.bytes().size(); }, .on_close = [&](auto, uint16_t) { closed = true; }});
  std::jthread client([&] {
    BlockingWsClient c(sv[1]);
    c.send(WsFrame::Opcode::Binary, std::string(2U << 20U, 'x')); // before the server begins
    c.send(WsFrame::Opcode::Close, "");
    std::string hs;
    EXPECT_TRUE(c.read_handshake(hs));
    WsFrame f;
    EXPECT_TRUE(c.recv(f));
    ::close(sv[1]);
  });
  std::this_thread::sleep_for(100ms);
  disp.spawn(serve_on_reactor(&server, sv[0], make_upgrade_request()));
  EXPECT_TRUE(run_until(disp, closed, 10s));
  EXPECT_EQ(got, 2U << 20U);
}

TEST(WsServer, MessageOutlivesItsConnection) {
  int sv[2];
  ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, sv), 0);
  const std::string text(5000, 'm');
  std::atomic<bool> done{false};
  std::string seen;
  Dispatcher disp(1);
  WsServerConfig cfg;
  cfg.max_send_queue = 1000;
  WsServer<> server({
      .on_message = [&](auto conn, WsMessage m) {
        EXPECT_FALSE(conn->send_text(std::string(2000, 'x'))); // too much: the connection is closed
        EXPECT_FALSE(conn->is_open());
        seen = m.text();
        done = true;
      },
  }, cfg);
  disp.spawn(serve_on_reactor(&server, sv[0], make_upgrade_request()));
  std::jthread client([&] {
    BlockingWsClient c(sv[1]);
    std::string hs;
    if (!c.read_handshake(hs)) return;
    WsFrame f;
    f.opcode = WsFrame::Opcode::Text;
    f.payload.assign(text.begin(), text.end());
    const auto bytes = WebSocketHandler::encode_frame(f, /*mask=*/true);
    c.send_raw(std::span(bytes).first(1000));
    std::this_thread::sleep_for(20ms);
    c.send_raw(std::span(bytes).subspan(1000));
    (void)c.recv(f);
  });
  EXPECT_TRUE(run_until(disp, done, 3s));
  EXPECT_EQ(seen, text);
}

TEST(WsServer, RejectsUnmaskedClientFrame) {
  int sv[2];
  ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, sv), 0);

  std::atomic<bool> closed{false};
  Dispatcher disp(1);
  WsServer<> server({
      .on_close = [&](auto, uint16_t code) {
        EXPECT_EQ(code, std::to_underlying(WsCloseCode::ProtocolError));
        closed.store(true);
      },
  });

  disp.spawn(serve_on_reactor(&server, sv[0], make_upgrade_request()));

  std::string client_log;
  std::jthread client([&] {
    BlockingWsClient c(sv[1]);
    std::string hs;
    if (!c.read_handshake(hs)) { client_log = "no-handshake"; return; }
    // Unmasked Text frame "hi" — server MUST close with 1002.
    std::array<uint8_t, 4> raw{0x81, 0x02, 'h', 'i'};
    c.send_raw(raw);
    WsFrame f;
    client_log = (c.recv(f) && f.opcode == WsFrame::Opcode::Close) ? "ok"
                                                                   : "no-close";
  });

  bool ok = run_until(disp, closed, 3s);
  client.join();
  EXPECT_TRUE(ok);
  EXPECT_EQ(client_log, "ok");
}

TEST(WsServer, BroadcastAndRooms) {
  // Two server-side connections; broadcast to a room reaches only its members.
  int a[2], b[2];
  ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, a), 0);
  ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, b), 0);

  // Dispatcher declared BEFORE the server so the reactor outlives WsServer's
  // destructor (teardown unregisters events through the reactor).
  Dispatcher disp(1);

  std::atomic<int> opened{0};
  std::atomic<bool> all_closed{false};
  int closed_count = 0; // reactor-thread only
  WsServer<>* server_ptr = nullptr;

  WsServer<> server({
      .on_open = [&](auto conn) {
        // First connection joins room "red"; second does not.
        if (opened.load() == 0) server_ptr->join_room(conn->id(), "red");
        opened.fetch_add(1);
      },
      .on_close = [&](auto, uint16_t) {
        if (++closed_count == 2) all_closed.store(true);
      },
  });
  server_ptr = &server;

  disp.spawn(serve_on_reactor(&server, a[0], make_upgrade_request()));
  disp.spawn(serve_on_reactor(&server, b[0], make_upgrade_request()));

  // Wait until both connections are open, then broadcast from the reactor.
  disp.spawn([](WsServer<>* s, std::atomic<int>* op) -> Task<void> {
    for (int i = 0; i < 200 && op->load() < 2; ++i) co_await sleep(5);
    s->broadcast_room_text("red", "to-red");   // only conn A
    s->broadcast_text("to-all");               // both
    co_return;
  }(&server, &opened));

  std::string a_log, b_log;

  std::jthread ca([&] {
    BlockingWsClient c(a[1]);
    std::string hs; c.read_handshake(hs);
    WsFrame f1, f2;
    bool g1 = c.recv(f1), g2 = c.recv(f2);
    a_log = (g1 && g2 && frame_text(f1) == "to-red" && frame_text(f2) == "to-all")
                ? "ok" : "bad";
    ::close(a[1]); // drive server-side teardown on the reactor thread
  });
  std::jthread cb([&] {
    BlockingWsClient c(b[1]);
    std::string hs; c.read_handshake(hs);
    WsFrame f1;
    bool g1 = c.recv(f1);              // should be "to-all" (NOT "to-red")
    b_log = (g1 && frame_text(f1) == "to-all") ? "ok" : "bad";
    ::close(b[1]);
  });

  bool ok = run_until(disp, all_closed, 3s);
  ca.join(); cb.join();

  EXPECT_TRUE(ok) << "both connections should be torn down on the reactor";
  EXPECT_EQ(a_log, "ok");
  EXPECT_EQ(b_log, "ok");
}

// ─── C) listen() end-to-end (loopback) ───────────────────────────────────────

TEST(WsServer, ListenAcceptUpgradeEcho) {
  std::atomic<bool> echoed{false};
  Dispatcher disp(1);
  WsServer<> server({
      .on_message = [&](auto conn, WsMessage m) { conn->send_text(m.text()); },
  });

  disp.spawn([](WsServer<>* s) -> Task<void> {
    (void)co_await s->listen(0);
    co_return;
  }(&server));

  std::string client_log;
  std::jthread client([&] {
    for (int i = 0; i < 5000 && server.port() == 0; ++i) std::this_thread::sleep_for(1ms);
    int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in sa{};
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    sa.sin_port = htons(server.port());
    if (::connect(fd, reinterpret_cast<sockaddr*>(&sa), sizeof(sa)) != 0) {
      client_log = "connect-fail";
      ::close(fd);
      return;
    }
    // Send the HTTP upgrade request.
    static constexpr std::string_view req =
        "GET /ws HTTP/1.1\r\nHost: localhost\r\nUpgrade: websocket\r\n"
        "Connection: Upgrade\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
        "Sec-WebSocket-Version: 13\r\n\r\n";
    (void)blocking_write(fd, req.data(), req.size());

    BlockingWsClient c(fd);
    std::string hs;
    if (!c.read_handshake(hs) ||
        hs.find("101 Switching Protocols") == std::string::npos) {
      client_log = "handshake-fail";
      ::close(fd);
      return;
    }
    c.send(WsFrame::Opcode::Text, "ping-pong");
    WsFrame f;
    if (c.recv(f) && frame_text(f) == "ping-pong") {
      echoed.store(true);
      client_log = "ok";
    } else {
      client_log = "echo-fail";
    }
    c.send(WsFrame::Opcode::Close, "");
    ::close(fd);
  });

  run_until(disp, echoed, 4s);
  server.stop();
  client.join();
  EXPECT_EQ(client_log, "ok");
  EXPECT_TRUE(echoed.load());
}

// ─── D) Under strain ─────────────────────────────────────────────────────────

namespace {

// A server on its own thread, and clients connected to it.
class WsStrain : public ::testing::Test {
protected:
  void start(WsHandlers<> handlers, WsServerConfig cfg = {}, ReactorKind kind = ReactorKind::Default) {
    ended = false;
    disp = std::make_unique<Dispatcher>(1, kind);
    server = std::make_unique<WsServer<>>(std::move(handlers), cfg);
    loop = std::thread([this] { disp->run(); });
    disp->spawn([](WsServer<>* s, std::atomic<bool>* done) -> Task<void> {
      EXPECT_TRUE(co_await s->listen(0));
      *done = true;
    }(server.get(), &ended));
    for (int i = 0; i < 2000 && server->port() == 0; ++i) std::this_thread::sleep_for(1ms);
    ASSERT_NE(server->port(), 0);
  }

  // The callbacks refer to variables of the test: nothing may be left when it returns.
  void TearDown() override {
    if (!server) return;
    server->stop();
    for (int i = 0; i < 2000 && !ended; ++i) std::this_thread::sleep_for(1ms);
    EXPECT_TRUE(ended);
    disp->stop();
    loop.join();
    server.reset();
  }

  // Runs f on the server's thread.
  template <typename F>
  auto on_loop(F f) {
    std::promise<decltype(f())> p;
    disp->post([&] { p.set_value(f()); });
    return p.get_future().get();
  }

  [[nodiscard]] int dial(int receive_buffer = 0) const {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (receive_buffer > 0) ::setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &receive_buffer, sizeof(receive_buffer));
    sockaddr_in sa{};
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    sa.sin_port = htons(server->port());
    EXPECT_EQ(::connect(fd, reinterpret_cast<sockaddr*>(&sa), sizeof(sa)), 0);
    return fd;
  }

  static std::string hello(std::string_view more = {}) {
    std::string s = "GET /ws HTTP/1.1\r\nHost: x\r\nUpgrade: websocket\r\nConnection: keep-alive, Upgrade\r\n"
                    "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n";
    return s.append(more).append("\r\n");
  }

  static std::string frame(WsFrame::Opcode op, std::string_view payload, bool fin = true) {
    WsFrame f;
    f.opcode = op;
    f.fin = fin;
    f.payload.assign(payload.begin(), payload.end());
    const auto b = WebSocketHandler::encode_frame(f, true);
    return {b.begin(), b.end()};
  }

  static void put(int fd, std::string_view s) {
    while (!s.empty()) {
      const ssize_t n = ::send(fd, s.data(), s.size(), detail::kNoSignal);
      if (n < 0 && errno == EINTR) continue;
      if (n <= 0) return;
      s.remove_prefix(static_cast<size_t>(n));
    }
  }

  // The code of the Close frame a client gets, 0 if the connection ends without one.
  static int close_code(BlockingWsClient& c) {
    WsFrame f;
    while (c.recv(f))
      if (f.opcode == WsFrame::Opcode::Close)
        return f.payload.size() >= 2 ? f.payload[0] << 8 | f.payload[1] : 1005;
    return 0;
  }

  std::unique_ptr<Dispatcher> disp;
  std::unique_ptr<WsServer<>> server;
  std::thread loop;
  std::atomic<bool> ended{false};
};

WsHandlers<> echo() {
  return {.on_message = [](auto c, WsMessage m) { m.is_text ? c->send_text(m.text()) : c->send_binary(m.bytes()); }};
}

} // namespace

TEST_F(WsStrain, AnySplitOfTheBytes) {
  start(echo());
  std::mt19937 rng(7); // NOLINT(cert-msc51-cpp)
  std::string big(200'000, 'x');
  for (char& ch : big) ch = static_cast<char>('a' + rng() % 26);
  const std::string all = hello() + frame(WsFrame::Opcode::Text, "one") + frame(WsFrame::Opcode::Binary, big) +
                          frame(WsFrame::Opcode::Text, "tw", false) + frame(WsFrame::Opcode::Ping, "still there?") +
                          frame(WsFrame::Opcode::Continuation, "", false) + frame(WsFrame::Opcode::Continuation, "o") +
                          frame(WsFrame::Opcode::Text, "") + frame(WsFrame::Opcode::Close, "\x03\xe8" "bye");
  for (int round = 0; round < 12; ++round) {
    const int fd = dial();
    std::thread sender([&, round] {
      std::mt19937 r(static_cast<unsigned>(round)); // NOLINT(cert-msc51-cpp)
      for (size_t at = 0; at < all.size();) {
        const size_t n = std::min<size_t>(all.size() - at, 1 + r() % (at < 600 ? 7 : 40'000));
        put(fd, std::string_view(all).substr(at, n));
        at += n;
        if (round != 0 && r() % 4 == 0) std::this_thread::sleep_for(100us);
      }
    });
    BlockingWsClient c(fd);
    std::string head;
    EXPECT_TRUE(c.read_handshake(head));
    WsFrame f;
    const std::array<std::pair<WsFrame::Opcode, std::string>, 5> expected{{
        {WsFrame::Opcode::Text, "one"}, {WsFrame::Opcode::Binary, big}, {WsFrame::Opcode::Pong, "still there?"},
        {WsFrame::Opcode::Text, "two"}, {WsFrame::Opcode::Text, ""}}};
    for (const auto& [op, text] : expected) {
      ASSERT_TRUE(c.recv(f)) << round;
      EXPECT_EQ(f.opcode, op);
      EXPECT_EQ(frame_text(f) == text, true) << round;
    }
    EXPECT_EQ(close_code(c), 1000);
    char ch = 0;
    EXPECT_EQ(blocking_read(fd, &ch, 1), 0) << "the server closes the connection";
    sender.join();
    ::close(fd);
  }
}

// Messages that come together with the request, and take longer than one turn of the server.
TEST_F(WsStrain, ManyMessagesWithTheRequest) {
  for (const auto& [name, kind] : kinds()) {
    start({.on_message =
               [](auto c, WsMessage m) {
                 std::this_thread::sleep_for(300us);
                 c->send_text(m.text());
               }},
          {}, kind);
    const int fd = dial();
    std::string all = hello();
    for (int i = 0; i < 20; ++i) all += frame(WsFrame::Opcode::Text, std::to_string(i));
    put(fd, all);
    BlockingWsClient c(fd);
    std::string head;
    ASSERT_TRUE(c.read_handshake(head));
    for (int i = 0; i < 20; ++i) {
      WsFrame f;
      ASSERT_TRUE(c.recv(f)) << name << ' ' << i;
      EXPECT_EQ(frame_text(f), std::to_string(i));
    }
    ::close(fd);
    TearDown();
  }
}

// The end of the connection may come together with the last message, and must not be missed.
TEST_F(WsStrain, AMessageAndTheEndAtOnce) {
  for (const auto& [name, kind] : kinds()) {
    std::atomic<int> messages{0};
    std::atomic<int> closed{0};
    start({.on_message = [&](auto, WsMessage m) { messages += m.text() == "last"; },
           .on_close = [&](auto, uint16_t) { ++closed; }},
          {.ping_interval_ms = 0}, kind);
    constexpr int kRounds = 400;
    for (int round = 0; round < kRounds; ++round) {
      const int fd = dial();
      put(fd, hello());
      BlockingWsClient c(fd);
      std::string head;
      ASSERT_TRUE(c.read_handshake(head));
      if (round % 3 == 0) std::this_thread::sleep_for(50us); // so that the server waits in its reactor
      put(fd, frame(WsFrame::Opcode::Text, "last"));
      if (round % 4 == 1) ::shutdown(fd, SHUT_WR);
      ::close(fd);
    }
    for (int i = 0; i < 5000 && closed < kRounds; ++i) std::this_thread::sleep_for(1ms);
    EXPECT_EQ(closed, kRounds) << name;
    EXPECT_EQ(messages, kRounds) << name;
    TearDown();
  }
}

TEST(WsMask, AnyLengthAndPlace) {
  std::mt19937 rng(3); // NOLINT(cert-msc51-cpp)
  std::vector<uint8_t> from(400);
  for (uint8_t& b : from) b = static_cast<uint8_t>(rng());
  const std::array<uint8_t, 4> key{0x12, 0x9A, 0x00, 0xFF};
  for (size_t at = 0; at < 17; ++at)
    for (size_t n = 0; n < 300; ++n) {
      std::vector<uint8_t> expected = from;
      for (size_t i = 0; i < n; ++i) expected[at + i] ^= key[i % 4];
      std::vector<uint8_t> in_place = from;
      WebSocketHandler::xor_mask(in_place.data() + at, in_place.data() + at, n, key);
      ASSERT_EQ(in_place, expected) << at << ' ' << n;
      std::vector<uint8_t> other(n + 1, 0x55);
      WebSocketHandler::xor_mask(from.data() + at, other.data(), n, key);
      ASSERT_TRUE(std::equal(other.begin(), other.end() - 1, expected.begin() + static_cast<std::ptrdiff_t>(at)));
      ASSERT_EQ(other.back(), 0x55);
    }
}

TEST_F(WsStrain, ViolationsGetTheirCode) {
  WsServerConfig cfg;
  cfg.max_message_size = 1000;
  cfg.close_timeout_ms = 200;
  start(echo(), cfg);
  const auto raw = [](std::initializer_list<int> b) {
    std::string s;
    for (const int v : b) s.push_back(static_cast<char>(v));
    return s;
  };
  using Op = WsFrame::Opcode;
  const std::vector<std::pair<std::string, int>> cases = {
      {raw({0x81, 0x02, 'h', 'i'}), 1002},                                      // not masked
      {raw({0xC1, 0x80, 0, 0, 0, 0}), 1002},                                    // reserved bit
      {raw({0x83, 0x80, 0, 0, 0, 0}), 1002},                                    // unknown opcode
      {raw({0x8B, 0x80, 0, 0, 0, 0}), 1002},
      {raw({0x09, 0x80, 0, 0, 0, 0}), 1002},                                    // fragmented Ping
      {raw({0x89, 0xFE, 0, 126}), 0},                                           // incomplete, see below
      {frame(Op::Ping, std::string(126, 'x')), 1002},                           // too long for a Ping
      {raw({0x82, 0xFE, 0, 5, 0, 0, 0, 0, 1, 2, 3, 4, 5}), 1002},               // length not in the shortest form
      {raw({0x82, 0xFF, 0x80, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}), 1002},         // 2^63
      {raw({0x82, 0xFF, 0x7F, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0, 0, 0, 0}), 1009},
      {frame(Op::Continuation, "x"), 1002},                                     // nothing to continue
      {frame(Op::Text, "a", false) + frame(Op::Text, "b"), 1002},               // message in a message
      {frame(Op::Text, std::string(600, 'a'), false) + frame(Op::Continuation, std::string(600, 'a')), 1009},
      {frame(Op::Text, "\xC0\x80"), 1007},
      {frame(Op::Text, "\xE2\x82", false) + frame(Op::Continuation, ""), 1007}, // cut in a character
      {frame(Op::Text, "\xE2\x82", false) + frame(Op::Continuation, "\xAC") + frame(Op::Close, "\x0B\xB8"), 3000},
      {frame(Op::Close, "x"), 1002},                                            // half a code
      {frame(Op::Close, "\x03\xEE"), 1002},                                     // 1006 is never sent
      {frame(Op::Close, "\x03\xE8\xFF"), 1007},
      {frame(Op::Close, ""), 1005},
  };
  for (size_t i = 0; i < cases.size(); ++i) {
    const int fd = dial();
    put(fd, hello() + cases[i].first);
    if (cases[i].second == 0) ::shutdown(fd, SHUT_WR);
    BlockingWsClient c(fd);
    std::string head;
    EXPECT_TRUE(c.read_handshake(head));
    EXPECT_EQ(close_code(c), cases[i].second) << "case " << i;
    ::close(fd);
  }
}

TEST_F(WsStrain, HandshakeIsChecked) {
  WsHandlers<> h = echo();
  h.on_request = [](const Request& req, std::string& protocol) {
    protocol = "v2";
    return req.header("Origin") != "http://evil.example";
  };
  WsServerConfig cfg;
  cfg.handshake_timeout_ms = 100;
  start(std::move(h), cfg);
  const auto answer = [&](const std::string& s) {
    const int fd = dial();
    put(fd, s);
    BlockingWsClient c(fd);
    std::string head;
    c.read_handshake(head);
    ::close(fd);
    return head;
  };
  EXPECT_NE(answer(hello("Sec-WebSocket-Protocol: v1, v2\r\n")).find("Sec-WebSocket-Protocol: v2\r\n"), std::string::npos);
  EXPECT_EQ(answer(hello()).find("Sec-WebSocket-Protocol"), std::string::npos) << "the client did not ask for one";
  EXPECT_EQ(answer(hello("Origin: http://evil.example\r\n")).substr(9, 3), "403");
  std::string s = hello();
  EXPECT_EQ(answer(s.replace(s.find(": 13"), 4, ": 8")).substr(9, 3), "426");
  s = hello();
  EXPECT_EQ(answer(s.replace(s.find("dGhl"), 4, "")).substr(9, 3), "400");
  s = hello();
  EXPECT_EQ(answer(s.replace(0, 3, "PUT")).substr(9, 3), "400");
  EXPECT_EQ(answer("nonsense\r\n\r\n").substr(9, 3), "400");
  const auto t0 = std::chrono::steady_clock::now();
  EXPECT_EQ(answer("GET /ws HTTP/1.1\r\n"), "") << "given up";
  EXPECT_LT(std::chrono::steady_clock::now() - t0, 1500ms);
}

// Sending to all used to walk the list from which a full queue removes a connection.
TEST_F(WsStrain, BroadcastSurvivesClientsThatDoNotRead) {
  std::atomic<int> closed{0};
  WsServerConfig cfg;
  cfg.max_send_queue = 200'000;
  start({.on_open = [&](auto c) { server->join_room(c->id(), "all"); },
         .on_message = {},
         .on_close = [&](auto, uint16_t code) { closed += code == 1013 ? 1 : 100; }},
        cfg);
  std::vector<int> stuck;
  for (int i = 0; i < 8; ++i) {
    stuck.push_back(dial(4096));
    put(stuck.back(), hello());
  }
  const int good = dial();
  put(good, hello());
  for (int i = 0; i < 2000 && on_loop([&] { return server->room_size("all"); }) != 9; ++i) std::this_thread::sleep_for(1ms);
  std::atomic<size_t> got{0};
  std::thread reader([&] {
    BlockingWsClient c(good);
    std::string head;
    c.read_handshake(head);
    WsFrame f;
    while (c.recv(f) && f.opcode == WsFrame::Opcode::Text) ++got;
  });
  const std::string msg(50'000, 'm');
  size_t sent = 0;
  for (; sent < 2000 && closed < 8; ++sent) {
    on_loop([&] {
      sent % 2 == 0 ? server->broadcast_text(msg) : server->broadcast_room_text("all", msg);
      return 0;
    });
    // The good client is not faster than the network either.
    for (int i = 0; i < 2000 && got + 2 < sent; ++i) std::this_thread::sleep_for(100us);
  }
  EXPECT_EQ(closed, 8);
  EXPECT_EQ(on_loop([&] { return server->connection_count(); }), 1U);
  EXPECT_EQ(on_loop([&] { return server->room_size("all"); }), 1U);
  for (int i = 0; i < 2000 && got < sent; ++i) std::this_thread::sleep_for(1ms);
  EXPECT_EQ(got, sent);
  on_loop([&] { server->close_all(); return 0; });
  reader.join();
  for (int i = 0; i < 3000 && on_loop([&] { return server->connection_count(); }) != 0; ++i) std::this_thread::sleep_for(1ms);
  ::close(good);
  for (const int fd : stuck) ::close(fd);
}

// What the client does not take at once is kept, and arrives in order; Close comes last.
TEST_F(WsStrain, ASlowClientGetsEverything) {
  std::shared_ptr<WsConnection<>> kept;
  start({.on_open = [&](auto c) { kept = c; }, .on_message = {}, .on_close = {}});
  const int fd = dial(4096);
  put(fd, hello());
  for (int i = 0; i < 2000 && !on_loop([&] { return kept != nullptr; }); ++i) std::this_thread::sleep_for(1ms);
  const auto text = [](int i) { return std::to_string(i) + std::string(20'000, static_cast<char>('a' + i % 26)); };
  constexpr int kMany = 200;
  const size_t queued = on_loop([&] {
    for (int i = 0; i < kMany; ++i) EXPECT_TRUE(kept->send_text(text(i)));
    return kept->send_queue_size();
  });
  EXPECT_GT(queued, 0U);
  std::this_thread::sleep_for(20ms);
  BlockingWsClient c(fd);
  std::string head;
  ASSERT_TRUE(c.read_handshake(head));
  WsFrame f;
  for (int i = 0; i < kMany; ++i) {
    ASSERT_TRUE(c.recv(f)) << i;
    ASSERT_TRUE(frame_text(f) == text(i)) << i;
    if (i == kMany / 2) // while a part waits: goes behind it
      on_loop([&] {
        EXPECT_TRUE(kept->send_text("behind"));
        kept->close();
        return 0;
      });
  }
  ASSERT_TRUE(c.recv(f));
  EXPECT_EQ(frame_text(f), "behind");
  EXPECT_EQ(close_code(c), 1000);
  on_loop([&] {
    EXPECT_EQ(kept->send_queue_size(), 0U);
    kept.reset();
    return 0;
  });
  ::close(fd);
}

// One that is full does not even look at the request.
TEST_F(WsStrain, MoreThanAreAllowed) {
  WsServerConfig cfg;
  cfg.max_connections = 1;
  start(echo(), cfg);
  const int first = dial();
  put(first, hello());
  BlockingWsClient c(first);
  std::string head;
  ASSERT_TRUE(c.read_handshake(head));
  const int second = dial();
  put(second, hello());
  BlockingWsClient d(second);
  ASSERT_TRUE(d.read_handshake(head));
  EXPECT_TRUE(head.starts_with("HTTP/1.1 503 ")) << head;
  ::close(second);
  c.send(WsFrame::Opcode::Text, "still here");
  WsFrame f;
  ASSERT_TRUE(c.recv(f));
  EXPECT_EQ(frame_text(f), "still here");
  ::close(first);
}

TEST_F(WsStrain, SilentClientsAreDropped) {
  std::atomic<int> code{0};
  std::atomic<int> errors{0};
  WsServerConfig cfg;
  cfg.ping_interval_ms = 50;
  cfg.pong_timeout_ms = 50;
  start({.on_open = {}, .on_message = {}, .on_close = [&](auto, uint16_t c) { code = c; },
         .on_error = [&](auto, std::error_code e) { errors += e == std::errc::timed_out ? 1 : 100; }},
        cfg);
  const int fd = dial();
  BlockingWsClient c(fd);
  put(fd, hello());
  std::string head;
  ASSERT_TRUE(c.read_handshake(head));
  WsFrame f;
  for (int i = 0; i < 4; ++i) { // as long as it answers it stays
    ASSERT_TRUE(c.recv(f));
    ASSERT_EQ(f.opcode, WsFrame::Opcode::Ping);
    c.send(WsFrame::Opcode::Pong, "");
  }
  EXPECT_EQ(code, 0);
  ASSERT_TRUE(c.recv(f));
  EXPECT_FALSE(c.recv(f));
  for (int i = 0; i < 1000 && on_loop([&] { return server->connection_count(); }) != 0; ++i) std::this_thread::sleep_for(1ms);
  EXPECT_EQ(code, kWsAbnormalClosure);
  EXPECT_EQ(errors, 1);
  ::close(fd);
}

// The last handle closes the socket. The reactor must be done with its number by then: for ThreadSanitizer.
TEST_F(WsStrain, LastHandleGoesInAnotherThread) {
  std::mutex mu;
  std::vector<std::shared_ptr<WsConnection<>>> over;
  std::atomic<int> closed{0};
  start({.on_close = [&](auto c, uint16_t) {
    const std::lock_guard lock(mu);
    over.push_back(std::move(c));
    ++closed;
  }});
  std::atomic<bool> stop{false};
  std::thread other([&] {
    while (!stop) {
      const std::lock_guard lock(mu);
      over.clear();
    }
  });
  constexpr int kTimes = 300;
  for (int i = 0; i < kTimes; ++i) {
    const int fd = dial();
    put(fd, hello());
    BlockingWsClient reader(fd);
    std::string head;
    EXPECT_TRUE(reader.read_handshake(head));
    const linger now{.l_onoff = 1, .l_linger = 0};
    if (i % 2 == 0) ::setsockopt(fd, SOL_SOCKET, SO_LINGER, &now, sizeof(now));
    ::close(fd);
  }
  for (int i = 0; i < 3000 && closed < kTimes; ++i) std::this_thread::sleep_for(1ms);
  stop = true;
  other.join();
  EXPECT_EQ(closed, kTimes);
}

// Clients that send, vanish, send garbage; messages and closes from other threads.
TEST_F(WsStrain, Chaos) {
  std::mutex mu;
  std::vector<std::shared_ptr<WsConnection<>>> known;
  std::atomic<int> opened{0};
  std::atomic<int> closed{0};
  WsServerConfig cfg;
  cfg.ping_interval_ms = 20;
  cfg.pong_timeout_ms = 200;
  cfg.close_timeout_ms = 50;
  start({.on_open = [&](auto c) {
           ++opened;
           server->join_room(c->id(), c->id() % 2 == 0 ? "even" : "odd");
           const std::lock_guard lock(mu);
           known.push_back(c);
         },
         .on_message = [&](auto c, WsMessage m) {
           if (c->id() % 7 == 0) return c->close(WsCloseCode::PolicyViolation, "no");
           server->broadcast_room_binary("odd", m.bytes());
           if (c->id() % 5 == 0) server->leave_room(c->id(), "odd");
         },
         .on_close = [&](auto, uint16_t) { ++closed; }},
        cfg);
  std::atomic<bool> stop{false};
  std::thread meddler([&] {
    std::mt19937 rng(1); // NOLINT(cert-msc51-cpp)
    while (!stop) {
      std::shared_ptr<WsConnection<>> c;
      {
        const std::lock_guard lock(mu);
        if (!known.empty()) c = known[rng() % known.size()];
      }
      if (c) rng() % 10 == 0 ? c->close() : static_cast<void>(c->send_text("from elsewhere"));
      std::this_thread::sleep_for(50us);
    }
  });
  std::vector<std::thread> clients;
  for (unsigned t = 0; t < 4; ++t)
    clients.emplace_back([&, t] {
      std::mt19937 rng(t + 10);
      for (int round = 0; round < 60; ++round) {
        const int fd = dial();
        ::fcntl(fd, F_SETFL, O_NONBLOCK);
        std::string s = hello();
        for (unsigned i = rng() % 20; i > 0; --i) s += frame(WsFrame::Opcode::Binary, std::string(rng() % 3000, 'b'));
        if (rng() % 3 == 0) s[s.size() - 1 - rng() % (s.size() / 2)] ^= static_cast<char>(1 + rng() % 255);
        (void)::send(fd, s.data(), rng() % 4 == 0 ? rng() % s.size() : s.size(), detail::kNoSignal);
        std::this_thread::sleep_for(std::chrono::microseconds(rng() % 5000));
        std::array<char, 5000> buf{};
        (void)::recv(fd, buf.data(), buf.size(), 0);
        if (rng() % 2 == 0) {
          const linger now{.l_onoff = 1, .l_linger = 0};
          ::setsockopt(fd, SOL_SOCKET, SO_LINGER, &now, sizeof(now));
        }
        ::close(fd);
      }
    });
  for (auto& t : clients) t.join();
  stop = true;
  meddler.join();
  // All that have been made are there after this one, which was the last.
  const int last = dial();
  put(last, hello());
  BlockingWsClient reader(last);
  std::string head;
  EXPECT_TRUE(reader.read_handshake(head));
  ::close(last);
  for (int i = 0; i < 3000 && on_loop([&] { return server->connection_count(); }) != 0; ++i) std::this_thread::sleep_for(1ms);
  EXPECT_EQ(on_loop([&] { return server->connection_count(); }), 0U);
  EXPECT_EQ(on_loop([&] { return server->room_size("odd") + server->room_size("even"); }), 0U);
  EXPECT_EQ(opened, closed);
  EXPECT_GT(opened, 50);
}

TEST(WsServer, StopEndsListenAndItCanStartAgain) {
  Dispatcher disp(1);
  std::thread loop([&] { disp.run(); });
  WsServer<> server({});
  for (int i = 0; i < 20; ++i) {
    std::atomic<bool> ended{false};
    disp.spawn([](WsServer<>* s, std::atomic<bool>* done) -> Task<void> {
      EXPECT_TRUE(co_await s->listen(0));
      *done = true;
    }(&server, &ended));
    if (i % 2 == 0) std::this_thread::sleep_for(2ms); // else stop() may come first
    server.stop();
    server.stop();
    for (int k = 0; k < 1000 && !ended; ++k) std::this_thread::sleep_for(1ms);
    ASSERT_TRUE(ended) << i;
    std::this_thread::sleep_for(1ms);
  }
  disp.stop();
  loop.join();
}
