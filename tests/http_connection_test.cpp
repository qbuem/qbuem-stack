/**
 * @file tests/http_connection_test.cpp
 * @brief HTTP/1.x request framing (parser) and connection-loop regressions.
 *
 * The end-to-end half runs a real App on loopback and speaks raw bytes to it, so
 * packet boundaries, header spelling and pipelining are under the test's control.
 */

#include <qbuem/http/parser.hpp>
#include <qbuem/qbuem_stack.hpp>

#include <arpa/inet.h>
#include <atomic>
#include <chrono>
#include <gtest/gtest.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <string>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <thread>
#include <unistd.h>
#include <vector>

using namespace qbuem;
using namespace std::chrono_literals;

// ─── Parser ──────────────────────────────────────────────────────────────────

namespace {
int parse_status(std::string_view wire) { // 0 = accepted and complete, -1 = incomplete
  HttpParser parser;
  Request req;
  if (!parser.parse(wire, req)) return parser.error_status();
  return parser.is_complete() ? 0 : -1;
}
} // namespace

TEST(HttpFraming, HeaderNamesAreCaseInsensitive) {
  const std::string wire = "POST / HTTP/1.1\r\ncontent-length: 5\r\nX-ToKeN:\t v \r\n\r\nhello";
  HttpParser parser;
  Request req;
  ASSERT_EQ(parser.parse(wire, req), wire.size());
  EXPECT_TRUE(parser.is_complete());
  EXPECT_EQ(req.body(), "hello");
  EXPECT_EQ(req.header("Content-Length"), "5");
  EXPECT_EQ(req.header("x-token"), "v");
}

TEST(HttpFraming, AmbiguousFramingIsRejected) {
  EXPECT_EQ(parse_status("POST / HTTP/1.1\r\ncontent-length: 1\r\ntransfer-encoding: chunked\r\n\r\n"), 400);
  EXPECT_EQ(parse_status("POST / HTTP/1.1\r\nContent-Length: 1\r\ncontent-length: 2\r\n\r\nab"), 400);
  EXPECT_EQ(parse_status("POST / HTTP/1.1\r\nTransfer-Encoding: gzip, chunked\r\n\r\n"), 501);
  EXPECT_EQ(parse_status("POST / HTTP/1.1\r\nContent-Length : 1\r\n\r\na"), 400);   // space before ':'
  EXPECT_EQ(parse_status("POST / HTTP/1.1\r\nA: b\r\n Content-Length: 1\r\n\r\n"), 400); // obs-fold
  EXPECT_EQ(parse_status("POST / HTTP/1.1\r\nContent-Length: 12\nA: b\r\n\r\n"), 400);   // bare LF
  EXPECT_EQ(parse_status("POST / HTTP/1.1\r\nnocolon\r\nContent-Length: 1\r\n\r\na"), 400);
  EXPECT_EQ(parse_status("garbage\r\n\r\n"), 400);
  EXPECT_EQ(parse_status("POST / HTTP/1.1\r\nTransfer-Encoding: Chunked\r\n\r\n0\r\n\r\n"), 0);
}

TEST(HttpFraming, TooManyHeadersIsAnErrorNotSilentLoss) {
  auto with = [](int n) {
    std::string w = "GET / HTTP/1.1\r\n";
    for (int i = 0; i < n; ++i) w += "h" + std::to_string(i) + ": v\r\n";
    return w + "\r\n";
  };
  EXPECT_EQ(parse_status(with(64)), 0);
  EXPECT_EQ(parse_status(with(65)), 431);
}

TEST(HttpFraming, ChunkedTrailersAreFullyConsumed) {
  const std::string first =
      "POST / HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n3\r\nabc\r\n0\r\nA: 1\r\nB: 2\r\n\r\n";
  HttpParser parser;
  Request req;
  EXPECT_EQ(parser.parse(first + "GET /next", req), first.size());
  EXPECT_TRUE(parser.is_complete());
  EXPECT_EQ(req.body(), "abc");
  EXPECT_EQ(parse_status(first.substr(0, first.size() - 2)), -1);
}

TEST(HttpFraming, TokenLists) {
  EXPECT_TRUE(header_has_token("Keep-Alive, Close", "close"));
  EXPECT_FALSE(header_has_token("closed", "close"));
  EXPECT_FALSE(header_has_token("", "close"));
}

// ─── End to end ──────────────────────────────────────────────────────────────

namespace {

constexpr uint16_t kPort = 48377;

class Client {
public:
  explicit Client(const char *unix_path = nullptr) {
    fd_ = ::socket(unix_path ? AF_UNIX : AF_INET, SOCK_STREAM, 0);
    timeval tv{3, 0};
    setsockopt(fd_, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    if (unix_path) {
      sockaddr_un sa{};
      sa.sun_family = AF_UNIX;
      std::snprintf(sa.sun_path, sizeof(sa.sun_path), "%s", unix_path);
      ok_ = ::connect(fd_, reinterpret_cast<sockaddr *>(&sa), sizeof(sa)) == 0;
    } else {
      int one = 1;
      setsockopt(fd_, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
      sockaddr_in sa{};
      sa.sin_family = AF_INET;
      sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
      sa.sin_port = htons(kPort);
      ok_ = ::connect(fd_, reinterpret_cast<sockaddr *>(&sa), sizeof(sa)) == 0;
    }
  }
  ~Client() { ::close(fd_); }
  Client(const Client &) = delete;
  Client &operator=(const Client &) = delete;

  bool ok() const { return ok_; }
  void send(std::string_view s) { ASSERT_EQ(::write(fd_, s.data(), s.size()), static_cast<ssize_t>(s.size())); }

  // One response as "<status> <body>", or "EOF" / "TIMEOUT".
  std::string recv() {
    size_t end = 0;
    while ((end = in_.find("\r\n\r\n")) == std::string::npos)
      if (auto why = fill(); !why.empty()) return why;
    const std::string head = in_.substr(0, end);
    size_t len = 0;
    if (auto p = head.find("Content-Length: "); p != std::string::npos)
      len = std::stoul(head.substr(p + 16));
    while (in_.size() < end + 4 + len)
      if (auto why = fill(); !why.empty()) return why;
    std::string out = head.substr(9, 3) + " " + in_.substr(end + 4, len);
    in_.erase(0, end + 4 + len);
    return out;
  }

  std::string recv_bytes(size_t n) {
    while (in_.size() < n)
      if (auto why = fill(); !why.empty()) return why;
    return in_.substr(0, n);
  }

private:
  std::string fill() {
    char tmp[4096];
    const ssize_t n = ::read(fd_, tmp, sizeof(tmp));
    if (n == 0) return "EOF";
    if (n < 0) return errno == ECONNRESET ? "EOF" : "TIMEOUT";
    in_.append(tmp, static_cast<size_t>(n));
    return {};
  }
  int fd_ = -1;
  bool ok_ = false;
  std::string in_;
};

void add_routes(App &app) {
  app.get("/hello", [](const Request &, Response &res) { res.status(200).body("hi"); });
  app.get("/x", [](const Request &, Response &res) { res.status(200).body("x"); });
  app.post("/echo", [](const Request &req, Response &res) { res.status(200).body(req.body()); });
  app.get("/boom", AsyncHandler([](const Request &req, Response &) -> Task<void> {
    if (!req.query("late").empty()) co_await sleep(10);
    throw std::runtime_error("handler");
  }));
  // Suspends first, then reads everything back out of the request.
  app.post("/slow/:id", AsyncHandler([](const Request &req, Response &res) -> Task<void> {
    co_await sleep(60);
    res.status(200).body(std::string(req.param("id")) + "|" +
                         std::string(req.header("X-Tag")) + "|" + std::string(req.body()));
  }));
}

class HttpConnection : public ::testing::Test {
protected:
  static void SetUpTestSuite() {
    app = new App{2};
    add_routes(*app);
    app->ws("/ws", {.on_message = [](auto conn, WsMessage m) {
      conn->send_text(std::to_string(m.text().size()));
    }});
    thread = new std::thread([] { (void)app->listen(kPort); });
    for (int i = 0; i < 100 && !Client{}.ok(); ++i) std::this_thread::sleep_for(20ms);
  }
  static void TearDownTestSuite() {
    app->stop(0);
    thread->join();
    delete thread;
    delete app;
  }
  static App *app;
  static std::thread *thread;
};
App *HttpConnection::app = nullptr;
std::thread *HttpConnection::thread = nullptr;

std::string slow(std::string_view id, std::string_view body) {
  return "POST /slow/" + std::string(id) + " HTTP/1.1\r\nx-tag: t" + std::string(id) +
         "\r\ncontent-length: " + std::to_string(body.size()) + "\r\n\r\n" + std::string(body);
}

} // namespace

// Used to wedge the kqueue reactor: dropped registrations and stranded accepts.
TEST_F(HttpConnection, ConnectionChurnNeverStalls) {
  std::atomic<int> good{0};
  std::vector<std::thread> clients;
  for (int t = 0; t < 16; ++t)
    clients.emplace_back([&] {
      for (int i = 0; i < 40; ++i) {
        Client c;
        c.send("GET /hello HTTP/1.1\r\n\r\n");
        if (c.recv() == "200 hi") ++good;
      }
    });
  for (auto &t : clients) t.join();
  EXPECT_EQ(good.load(), 16 * 40);
}

TEST_F(HttpConnection, LowercaseContentLengthBodyIsNotARequest) {
  const std::string inner = "GET /hello HTTP/1.1\r\n\r\n";
  Client c;
  c.send("POST /echo HTTP/1.1\r\ncontent-length: " + std::to_string(inner.size()) + "\r\n\r\n");
  std::this_thread::sleep_for(50ms);
  c.send(inner);
  EXPECT_EQ(c.recv(), "200 " + inner);
  c.send("GET /x HTTP/1.1\r\n\r\n"); // next response is for this, not for `inner`
  EXPECT_EQ(c.recv(), "200 x");
}

TEST_F(HttpConnection, PipelinedRequestsAllAnswered) {
  Client c;
  c.send("GET /hello HTTP/1.1\r\n\r\nPOST /echo HTTP/1.1\r\nContent-Length: 3\r\n\r\nabcGET /x HTTP/1.1\r\n\r\n");
  EXPECT_EQ(c.recv(), "200 hi");
  EXPECT_EQ(c.recv(), "200 abc");
  EXPECT_EQ(c.recv(), "200 x");
}

// The suspended handler must keep its own bytes and its place in the order.
TEST_F(HttpConnection, PipeliningBehindSuspendedHandler) {
  Client c;
  c.send(slow("1", "first") + slow("2", "second"));
  std::this_thread::sleep_for(20ms);
  c.send("GET /x HTTP/1.1\r\n\r\n"); // arrives while /slow/1 is suspended
  EXPECT_EQ(c.recv(), "200 1|t1|first");
  EXPECT_EQ(c.recv(), "200 2|t2|second");
  EXPECT_EQ(c.recv(), "200 x");
}

TEST_F(HttpConnection, ChunkedBodySurvivesSuspension) {
  Client c;
  c.send("POST /slow/9 HTTP/1.1\r\ntransfer-encoding: chunked\r\n\r\n"
         "20\r\n0123456789abcdef0123456789abcdef\r\n0\r\n\r\n");
  EXPECT_EQ(c.recv(), "200 9||0123456789abcdef0123456789abcdef");
}

TEST_F(HttpConnection, ClientLeavingMidHandlerIsHarmless) {
  for (int i = 0; i < 20; ++i) {
    Client gone;
    gone.send(slow("7", "bye"));
  }
  Client c; // likely reuses one of those descriptors on the server
  c.send("GET /hello HTTP/1.1\r\n\r\n");
  EXPECT_EQ(c.recv(), "200 hi");
  std::this_thread::sleep_for(150ms);
  c.send("GET /x HTTP/1.1\r\n\r\n");
  EXPECT_EQ(c.recv(), "200 x");
}

// Used to terminate the whole process.
TEST_F(HttpConnection, ThrowingAsyncHandlerIsA500) {
  Client c;
  c.send("GET /boom HTTP/1.1\r\n\r\nGET /boom?late=1 HTTP/1.1\r\n\r\nGET /x HTTP/1.1\r\n\r\n");
  EXPECT_EQ(c.recv(), "500 Internal Server Error");
  EXPECT_EQ(c.recv(), "500 Internal Server Error");
  EXPECT_EQ(c.recv(), "200 x");
}

// Larger than one server-side read, delivered as a single burst.
TEST_F(HttpConnection, LargeWebSocketMessageIsReadCompletely) {
  Client c;
  c.send("GET /ws HTTP/1.1\r\nhost: x\r\nupgrade: websocket\r\nconnection: Upgrade\r\n"
         "sec-websocket-version: 13\r\nsec-websocket-key: dGhlIHNhbXBsZSBub25jZQ==\r\n\r\n");
  ASSERT_EQ(c.recv(), "101 ");
  constexpr uint32_t kLen = 200'000;
  std::string frame("\x82\xff\0\0\0\0", 6);
  for (int shift = 24; shift >= 0; shift -= 8) frame += static_cast<char>(kLen >> shift);
  frame.append(4, '\0'); // all-zero mask: payload goes out unchanged
  frame.append(kLen, 'a');
  c.send(frame);
  EXPECT_EQ(c.recv_bytes(8), std::string("\x81\x06") + "200000");
}

TEST_F(HttpConnection, ShortPathsAreNotTraversal) {
  Client c;
  c.send("GET /x HTTP/1.1\r\n\r\n");
  EXPECT_EQ(c.recv(), "200 x");
  c.send("GET /a/.. HTTP/1.1\r\n\r\n");
  EXPECT_EQ(c.recv(), "400 Bad Request");
}

TEST_F(HttpConnection, PersistenceFollowsVersionAndConnectionHeader) {
  {
    Client c;
    c.send("GET /x HTTP/1.0\r\n\r\n");
    EXPECT_EQ(c.recv(), "200 x");
    EXPECT_EQ(c.recv(), "EOF");
  }
  {
    Client c;
    c.send("GET /x HTTP/1.0\r\nconnection: Keep-Alive\r\n\r\n");
    EXPECT_EQ(c.recv(), "200 x");
    c.send("GET /hello HTTP/1.1\r\nCONNECTION: Close\r\n\r\n");
    EXPECT_EQ(c.recv(), "200 hi");
    EXPECT_EQ(c.recv(), "EOF");
  }
}

TEST(HttpConnectionMw, AsyncChainRejectionIsAnswered) {
  App app{1};
  app.use([](const Request &req, Response &res) {
    if (!req.header("X-Throw").empty()) throw std::runtime_error("mw");
    if (req.header("Authorization") == "ok") return true;
    res.status(401).body("denied");
    return false;
  });
  app.use_async([](const Request &req, Response &res, NextFn next) -> Task<bool> {
    if (!req.header("X-Async-Throw").empty()) throw std::runtime_error("async mw");
    co_await next();
    res.header("X-After", "1");
    co_return true;
  });
  add_routes(app);
  const std::string path = "/tmp/qbuem_http_conn_" + std::to_string(::getpid()) + ".sock";
  std::thread th([&] { (void)app.listen_unix(path); });
  for (int i = 0; i < 100 && !Client{path.c_str()}.ok(); ++i) std::this_thread::sleep_for(20ms);
  {
    Client c{path.c_str()}; // the Unix listener shares the same connection loop
    c.send("GET /hello HTTP/1.1\r\n\r\n");
    EXPECT_EQ(c.recv(), "401 denied");
    c.send("GET /hello HTTP/1.1\r\nx-throw: 1\r\n\r\n");
    EXPECT_EQ(c.recv(), "500 Internal Server Error");
    c.send("GET /hello HTTP/1.1\r\nauthorization: ok\r\nx-async-throw: 1\r\n\r\n");
    EXPECT_EQ(c.recv(), "500 Internal Server Error");
    c.send("POST /slow/3 HTTP/1.1\r\nauthorization: ok\r\nContent-Length: 1\r\n\r\nz");
    EXPECT_EQ(c.recv(), "200 3||z");
  }
  app.stop(0);
  th.join();
}
