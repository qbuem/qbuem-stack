/**
 * @file tests/http/http_connection_test.cpp
 * @brief HTTP/1.x request framing (parser) and connection-loop regressions.
 *
 * The end-to-end half runs a real App on loopback and speaks raw bytes to it, so
 * packet boundaries, header spelling and pipelining are under the test's control.
 */

#include "test.hpp"

#include "blocking_io.hpp"
#include "elsewhere.hpp"
#include "reactor_kinds.hpp"

#include <qbuem/core/cancel.hpp>
#include <qbuem/http/parser.hpp>
#include <qbuem/middleware/sse.hpp>
#include <qbuem/qbuem_stack.hpp>

#include <arpa/inet.h>
#include <atomic>
#include <chrono>
#include <netinet/in.h>
#include <fcntl.h>
#include <fstream>
#include <functional>
#include <netinet/tcp.h>
#include <random>
#include <filesystem>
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
  const std::string wire = "POST / HTTP/1.1\r\nHost: t\r\ncontent-length: 5\r\nX-ToKeN:\t v \r\n\r\nhello";
  HttpParser parser;
  Request req;
  ASSERT_EQ(parser.parse(wire, req), wire.size());
  EXPECT_TRUE(parser.is_complete());
  EXPECT_EQ(req.body(), "hello");
  EXPECT_EQ(req.header("Content-Length"), "5");
  EXPECT_EQ(req.header("x-token"), "v");
}

TEST(HttpFraming, AmbiguousFramingIsRejected) {
  EXPECT_EQ(parse_status("GET / HTTP/1.1\r\n\r\n"), 400) << "no Host";
  EXPECT_EQ(parse_status("GET / HTTP/1.0\r\n\r\n"), 0) << "was not invented yet";
  EXPECT_EQ(parse_status("GET / HTTP/1.1\r\nHost:\r\n\r\n"), 0) << "may be empty";
  EXPECT_EQ(parse_status("GET / HTTP/1.1\r\nHost: [::1]:80\r\n\r\n"), 0);
  for (const std::string host : {"a b", "a/b", "me@a", "a,b", "a?", "a\\b", "\"a\""}) EXPECT_EQ(parse_status("GET / HTTP/1.1\r\nHost: " + host + "\r\n\r\n"), 400) << host;
  EXPECT_EQ(parse_status("POST / HTTP/1.1\r\nHost: t\r\ncontent-length: 1\r\ntransfer-encoding: chunked\r\n\r\n"), 400);
  EXPECT_EQ(parse_status("POST / HTTP/1.1\r\nHost: t\r\nContent-Length: 1\r\ncontent-length: 2\r\n\r\nab"), 400);
  EXPECT_EQ(parse_status("POST / HTTP/1.1\r\nHost: t\r\nTransfer-Encoding: gzip, chunked\r\n\r\n"), 501);
  EXPECT_EQ(parse_status("POST / HTTP/1.1\r\nHost: t\r\nContent-Length : 1\r\n\r\na"), 400);   // space before ':'
  EXPECT_EQ(parse_status("POST / HTTP/1.1\r\nHost: t\r\nA: b\r\n Content-Length: 1\r\n\r\n"), 400); // obs-fold
  EXPECT_EQ(parse_status("POST / HTTP/1.1\r\nHost: t\r\nContent-Length: 12\nA: b\r\n\r\n"), 400);   // bare LF
  EXPECT_EQ(parse_status("POST / HTTP/1.1\r\nHost: t\r\nnocolon\r\nContent-Length: 1\r\n\r\na"), 400);
  EXPECT_EQ(parse_status("garbage\r\n\r\n"), 400);
  EXPECT_EQ(parse_status("POST / HTTP/1.1\r\nHost: t\r\nTransfer-Encoding: Chunked\r\n\r\n0\r\n\r\n"), 0);
}

TEST(HttpFraming, TooManyHeadersIsAnErrorNotSilentLoss) {
  auto with = [](int n) {
    std::string w = "GET / HTTP/1.1\r\nHost: t\r\n";
    for (int i = 1; i < n; ++i) w += "h" + std::to_string(i) + ": v\r\n";
    return w + "\r\n";
  };
  EXPECT_EQ(parse_status(with(64)), 0);
  EXPECT_EQ(parse_status(with(65)), 431);
}

TEST(HttpFraming, ChunkedTrailersAreFullyConsumed) {
  const std::string first =
      "POST / HTTP/1.1\r\nHost: t\r\nTransfer-Encoding: chunked\r\n\r\n3\r\nabc\r\n0\r\nA: 1\r\nB: 2\r\n\r\n";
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

uint16_t g_port = 0; // of the server that the suite shares

// read(), also when a signal or the end of an io_uring interrupts it
ssize_t read_some(int fd, void *buf, size_t size) {
  ssize_t n = 0;
  do n = blocking_read(fd, buf, size);
  while (n < 0 && errno == EINTR);
  return n;
}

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
      sa.sin_port = htons(g_port);
      ok_ = ::connect(fd_, reinterpret_cast<sockaddr *>(&sa), sizeof(sa)) == 0;
    }
    if (!unix_path) EXPECT_TRUE(ok_) << "connect: " << std::strerror(errno); // the others try until it is there
  }
  ~Client() { ::close(fd_); }
  Client(const Client &) = delete;
  Client &operator=(const Client &) = delete;

  bool ok() const { return ok_; }
  void send(std::string_view s) { ASSERT_EQ(blocking_write(fd_, s.data(), s.size()), static_cast<ssize_t>(s.size())); }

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
    const ssize_t n = read_some(fd_, tmp, sizeof(tmp));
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
    thread = new std::thread([] { EXPECT_TRUE(app->listen(0)); });
    for (int i = 0; i < 5000 && app->port() == 0; ++i) std::this_thread::sleep_for(1ms);
    g_port = app->port();
  }
  static void TearDownTestSuite() {
    app->stop();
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
  return "POST /slow/" + std::string(id) + " HTTP/1.1\r\nHost: t\r\nx-tag: t" + std::string(id) +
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
        c.send("GET /hello HTTP/1.1\r\nHost: t\r\n\r\n");
        if (c.recv() == "200 hi") ++good;
      }
    });
  for (auto &t : clients) t.join();
  EXPECT_EQ(good.load(), 16 * 40);
}

TEST_F(HttpConnection, LowercaseContentLengthBodyIsNotARequest) {
  const std::string inner = "GET /hello HTTP/1.1\r\nHost: t\r\n\r\n";
  Client c;
  c.send("POST /echo HTTP/1.1\r\nHost: t\r\ncontent-length: " + std::to_string(inner.size()) + "\r\n\r\n");
  std::this_thread::sleep_for(50ms);
  c.send(inner);
  EXPECT_EQ(c.recv(), "200 " + inner);
  c.send("GET /x HTTP/1.1\r\nHost: t\r\n\r\n"); // next response is for this, not for `inner`
  EXPECT_EQ(c.recv(), "200 x");
}

TEST_F(HttpConnection, PipelinedRequestsAllAnswered) {
  Client c;
  c.send("GET /hello HTTP/1.1\r\nHost: t\r\n\r\nPOST /echo HTTP/1.1\r\nHost: t\r\nContent-Length: 3\r\n\r\nabcGET /x HTTP/1.1\r\nHost: t\r\n\r\n");
  EXPECT_EQ(c.recv(), "200 hi");
  EXPECT_EQ(c.recv(), "200 abc");
  EXPECT_EQ(c.recv(), "200 x");
}

// The suspended handler must keep its own bytes and its place in the order.
TEST_F(HttpConnection, PipeliningBehindSuspendedHandler) {
  Client c;
  c.send(slow("1", "first") + slow("2", "second"));
  std::this_thread::sleep_for(20ms);
  c.send("GET /x HTTP/1.1\r\nHost: t\r\n\r\n"); // arrives while /slow/1 is suspended
  EXPECT_EQ(c.recv(), "200 1|t1|first");
  EXPECT_EQ(c.recv(), "200 2|t2|second");
  EXPECT_EQ(c.recv(), "200 x");
}

TEST_F(HttpConnection, ChunkedBodySurvivesSuspension) {
  Client c;
  c.send("POST /slow/9 HTTP/1.1\r\nHost: t\r\ntransfer-encoding: chunked\r\n\r\n"
         "20\r\n0123456789abcdef0123456789abcdef\r\n0\r\n\r\n");
  EXPECT_EQ(c.recv(), "200 9||0123456789abcdef0123456789abcdef");
}

TEST_F(HttpConnection, ClientLeavingMidHandlerIsHarmless) {
  for (int i = 0; i < 20; ++i) {
    Client gone;
    gone.send(slow("7", "bye"));
  }
  Client c; // likely reuses one of those descriptors on the server
  c.send("GET /hello HTTP/1.1\r\nHost: t\r\n\r\n");
  EXPECT_EQ(c.recv(), "200 hi");
  std::this_thread::sleep_for(150ms);
  c.send("GET /x HTTP/1.1\r\nHost: t\r\n\r\n");
  EXPECT_EQ(c.recv(), "200 x");
}

// Used to terminate the whole process.
TEST_F(HttpConnection, ThrowingAsyncHandlerIsA500) {
  Client c;
  c.send("GET /boom HTTP/1.1\r\nHost: t\r\n\r\nGET /boom?late=1 HTTP/1.1\r\nHost: t\r\n\r\nGET /x HTTP/1.1\r\nHost: t\r\n\r\n");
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
  c.send("GET /x HTTP/1.1\r\nHost: t\r\n\r\n");
  EXPECT_EQ(c.recv(), "200 x");
  c.send("GET /a/.. HTTP/1.1\r\nHost: t\r\n\r\n");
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
    c.send("GET /hello HTTP/1.1\r\nHost: t\r\nCONNECTION: Close\r\n\r\n");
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
    c.send("GET /hello HTTP/1.1\r\nHost: t\r\n\r\n");
    EXPECT_EQ(c.recv(), "401 denied");
    c.send("GET /hello HTTP/1.1\r\nHost: t\r\nx-throw: 1\r\n\r\n");
    EXPECT_EQ(c.recv(), "500 Internal Server Error");
    c.send("GET /hello HTTP/1.1\r\nHost: t\r\nauthorization: ok\r\nx-async-throw: 1\r\n\r\n");
    EXPECT_EQ(c.recv(), "500 Internal Server Error");
    c.send("POST /slow/3 HTTP/1.1\r\nHost: t\r\nauthorization: ok\r\nContent-Length: 1\r\n\r\nz");
    EXPECT_EQ(c.recv(), "200 3||z");
  }
  app.stop();
  th.join();
}

TEST(HttpConnectionUnix, TakesOnlyAFileThatNobodyUses) {
  const std::string path = "/tmp/qbuem_http_unix_" + std::to_string(::getpid()) + ".sock";
  const auto answers = [&] {
    for (int i = 0; i < 100; ++i, std::this_thread::sleep_for(20ms)) {
      Client c{path.c_str()};
      if (!c.ok()) continue;
      c.send("GET /hello HTTP/1.1\r\nHost: t\r\n\r\n");
      return c.recv();
    }
    return std::string("nobody");
  };
  { auto stale = UnixSocket::bind(path); ASSERT_TRUE(stale); } // closed, the file is still there
  App first{1};
  add_routes(first);
  std::thread one([&] { EXPECT_TRUE(first.listen_unix(path)); });
  EXPECT_EQ(answers(), "200 hi");

  App second{1};
  EXPECT_EQ(second.listen_unix(path).error(), std::errc::address_in_use);
  EXPECT_EQ(answers(), "200 hi");

  // The file is taken away and another server puts its own there: the end of the first leaves it alone.
  ASSERT_EQ(::unlink(path.c_str()), 0);
  App third{1};
  add_routes(third);
  std::thread three([&] { EXPECT_TRUE(third.listen_unix(path)); });
  EXPECT_EQ(answers(), "200 hi");
  first.stop();
  one.join();
  EXPECT_EQ(answers(), "200 hi");
  third.stop();
  three.join();
  EXPECT_NE(::access(path.c_str(), F_OK), 0);

  std::ofstream(path) << "not a socket";
  EXPECT_EQ(second.listen_unix(path).error(), std::errc::address_in_use);
  EXPECT_EQ(::unlink(path.c_str()), 0);
}

// ─── The server under strain, on every reactor ───────────────────────────────

namespace {

class Server : public ::testing::TestWithParam<std::pair<std::string, ReactorKind>> {
protected:
  explicit Server(size_t threads = 1) : app(threads, GetParam().second) {
    app.set_signal_handling(false);
    add_routes(app);
  }
  ~Server() override {
    if (!thread.joinable()) return;
    app.stop();
    thread.join();
    EXPECT_EQ(app.snapshot_metrics().active_connections, 0U);
  }
  void run() {
    thread = std::thread([this] { EXPECT_TRUE(app.listen(0)); });
    while (app.port() == 0) std::this_thread::sleep_for(1ms);
  }
  int connect(int receive_buffer = 0) const {
    for (int attempt = 0;; ++attempt) {
      const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
      if (receive_buffer > 0) setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &receive_buffer, sizeof(receive_buffer));
      const int one = 1;
      setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
      const timeval tv{10, 0};
      setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
      sockaddr_in a{};
      a.sin_family = AF_INET;
      a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
      a.sin_port = htons(app.port());
      if (::connect(fd, reinterpret_cast<sockaddr *>(&a), sizeof(a)) == 0) return fd;
      // macOS resets connections when 128 (kern.ipc.somaxconn) wait to be accepted.
      const int error = errno;
      if (error != ECONNRESET || attempt == 200) {
        ADD_FAILURE() << "connect: " << error << ", attempt " << attempt << ", to port " << ntohs(a.sin_port) << ", the server has "
                      << app.port() << " and " << app.snapshot_metrics().active_connections << " connections";
        return fd;
      }
      ::close(fd);
      std::this_thread::sleep_for(5ms);
    }
  }
  static void put(int fd, std::string_view s) {
    while (!s.empty()) {
      const ssize_t n = blocking_write(fd, s.data(), s.size());
      if (n < 0 && errno == EINTR) continue;
      if (n <= 0) return;
      s.remove_prefix(static_cast<size_t>(n));
    }
  }
  static std::string read_to_end(int fd) {
    std::string all;
    std::vector<char> buf(65536);
    for (ssize_t n = 0; (n = read_some(fd, buf.data(), buf.size())) > 0;) all.append(buf.data(), static_cast<size_t>(n));
    return all;
  }
  // The whole answer to a request that is the last of its connection.
  std::string ask(const std::string &line, const std::string &header = {}, const std::string &body = {}) const {
    const int fd = connect();
    put(fd, line + " HTTP/1.1\r\nHost: x\r\nConnection: close\r\n" + header + "\r\n" + body);
    std::string all = read_to_end(fd);
    ::close(fd);
    return all;
  }
  static bool has(const std::string &all, std::string_view part) { return all.find(part) != std::string::npos; }
  static std::string body_of(const std::string &all) { return all.substr(all.find("\r\n\r\n") + 4); }

  App app;
  std::thread thread;
};

} // namespace

INSTANTIATE_TEST_SUITE_P(Reactors, Server, ::testing::ValuesIn(kinds()),
                         [](const auto &info) { return info.param.first; });

// However the bytes are cut, the answers are the same.
TEST_P(Server, AnyFragmentationGivesTheSameAnswers) {
  run();
  const std::string big(100'000, 'b');
  const std::string wire = "GET /hello HTTP/1.1\r\nHost: a\r\n\r\n"
                           "POST /echo HTTP/1.1\r\nHost: t\r\nAccept: */*\r\nContent-Length: 100000\r\n\r\n" + big +
                           "POST /echo HTTP/1.1\r\nHost: t\r\nTransfer-Encoding: chunked\r\n\r\n"
                           "5;x=\"y\"\r\nhello\r\nA\r\n0123456789\r\n0\r\nT: 1\r\n\r\n"
                           "POST /slow/7 HTTP/1.1\r\nHost: t\r\nX-Tag: t\r\nContent-Length: 3\r\n\r\nabc"
                           "GET /x HTTP/1.1\r\nHost: t\r\nConnection: close\r\n\r\n";
  std::mt19937 g(1);
  for (int round = 0; round < 25; ++round) {
    const int fd = connect();
    std::thread writer([&, seed = g()] {
      std::mt19937 h(seed);
      for (size_t at = 0; at < wire.size();) {
        const size_t most = round % 3 == 0 ? 7 : round % 3 == 1 ? 1500 : 60'000;
        const size_t n = std::min(wire.size() - at, at > 300 && at < 90'000 ? 9000 + h() % 9000 : 1 + h() % most);
        put(fd, std::string_view(wire).substr(at, n));
        at += n;
        if (h() % 8 == 0) std::this_thread::yield();
      }
    });
    std::string all = read_to_end(fd);
    writer.join();
    ::close(fd);
    std::string bodies;
    for (size_t at = 0; at < all.size();) {
      const size_t end = all.find("\r\n\r\n", at);
      const size_t len = all.find("Content-Length: ", at);
      ASSERT_LT(len, end);
      const size_t n = std::stoul(all.substr(len + 16));
      bodies += all.substr(at + 9, 3) + ":" + (n == big.size() ? "big" : all.substr(end + 4, n)) + " ";
      at = end + 4 + n;
    }
    ASSERT_EQ(bodies, "200:hi 200:big 200:hello0123456789 200:7|t|abc 200:x ");
  }
}

// A client that does not read must not cost the others anything. It used to stop the thread for 5 s.
TEST_P(Server, SlowReaderDoesNotHoldUpOthers) {
  const std::string big(8 << 20, 'z');
  app.get("/big", [&](const Request &, Response &res) { res.body(big); });
  app.set_timeouts({.idle = 30'000, .read = 10'000, .write = 400});
  run();
  const int slow = connect(4096);
  put(slow, "GET /big HTTP/1.1\r\nHost: t\r\nConnection: close\r\n\r\n");
  std::this_thread::sleep_for(20ms);
  const auto start = std::chrono::steady_clock::now();
  for (int i = 0; i < 50; ++i) ASSERT_TRUE(has(ask("GET /hello"), "hi"));
  EXPECT_LT(std::chrono::steady_clock::now() - start, 2s);

  // Slow but alive is fine: this takes longer than the timeout and arrives completely.
  const int steady = connect(4096);
  put(steady, "GET /big HTTP/1.1\r\nHost: t\r\nConnection: close\r\n\r\n");
  size_t got = 0;
  std::vector<char> buf(1 << 18);
  for (ssize_t n = 0; (n = read_some(steady, buf.data(), buf.size())) > 0;) {
    if (got / 1'000'000 != (got + static_cast<size_t>(n)) / 1'000'000) std::this_thread::sleep_for(80ms);
    got += static_cast<size_t>(n);
  }
  EXPECT_GT(got, big.size());
  ::close(steady);

  // The other one has been given up by now.
  for (int i = 0; i < 300 && app.snapshot_metrics().active_connections > 0; ++i) std::this_thread::sleep_for(10ms);
  EXPECT_EQ(app.snapshot_metrics().active_connections, 0U);
  ::close(slow);
}

// Parts go out while the handler is running, and a client that stops taking them, or has gone,
// ends the stream instead of holding the handler for ever.
// Waiting until the client takes the response must not cost the connection its next request.
TEST_P(Server, NextRequestAfterALargeResponse) {
  const std::string big(8 << 20, 'b');
  app.get("/big", [&](const Request &, Response &res) { res.body(big); });
  run();
  const int fd = connect(4096);
  const auto read_until = [&](std::string_view last) {
    std::string end;
    std::vector<char> buf(1 << 18);
    for (ssize_t n = 0; !end.ends_with(last) && (n = read_some(fd, buf.data(), buf.size())) > 0;)
      end = (end + std::string(buf.data(), static_cast<size_t>(n))).substr(std::max<ssize_t>(n - 8, 0));
    return end.ends_with(last);
  };
  for (int i = 0; i < 5; ++i) {
    put(fd, "GET /big HTTP/1.1\r\nHost: t\r\n\r\n");
    std::this_thread::sleep_for(5ms); // the server has to wait
    ASSERT_TRUE(read_until("bbbb")) << i;
    put(fd, "GET /x HTTP/1.1\r\nHost: t\r\n\r\n");
    ASSERT_TRUE(read_until("\r\n\r\nx")) << i;
  }
  ::close(fd);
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

class Wandering : public Server {
protected:
  void wander() {
    add_wanderer(app);
    run();
    std::vector<std::thread> clients;
    for (int c = 0; c < 4; ++c)
      clients.emplace_back([&] {
        const int fd = connect();
        std::string in;
        std::vector<char> buf(65536);
        for (int i = 0; i < 40; ++i)
          for (const auto &[how, answer] : kWanderings) {
            put(fd, "GET /wander?how=" + std::string(how) + " HTTP/1.1\r\nHost: t\r\n\r\nGET /hello HTTP/1.1\r\nHost: t\r\n\r\n");
            in.clear(); // both answers, in order
            while (!in.ends_with("\r\n\r\nhi")) {
              const ssize_t n = read_some(fd, buf.data(), buf.size());
              ASSERT_GT(n, 0) << how << in;
              in.append(buf.data(), static_cast<size_t>(n));
            }
            std::string body = body_of(in.substr(0, in.rfind("HTTP/1.1")));
            if (how.contains('f')) {
              EXPECT_TRUE(body.ends_with("0\r\n\r\n")) << how;
              body = std::string(static_cast<size_t>(std::ranges::count(body, 'c')), 'c');
            }
            EXPECT_EQ(body, answer) << how;
            EXPECT_EQ(has(in, "HTTP/1.1 503"), answer == "thrown") << how;
          }
        ::close(fd);
      });
    for (auto &t : clients) t.join();
  }
};

INSTANTIATE_TEST_SUITE_P(Reactors, Wandering, ::testing::ValuesIn(kinds()),
                         [](const auto &info) { return info.param.first; });

TEST_P(Wandering, HandlersMayEndInAnyThread) { wander(); }

TEST_P(Wandering, AndMiddlewares) {
  add_wandering_middlewares(app);
  wander();
}

// Several coroutines of a handler may flush, whether the client is slow or not. Nothing is lost.
TEST_P(Server, FlushedByTwoAtOnceAndGivenUp) {
  app.get("/two", AsyncHandler([](const Request &, Response &res) -> Task<void> {
    const auto half = [](Response &r, char c) -> Task<void> {
      for (int i = 0; i < 40; ++i) {
        r.chunk(std::string(50'000, c));
        co_await r.flush();
        if (i % 8 == 0) co_await sleep(1);
      }
    };
    auto other = half(res, 'b');
    other.resume();
    co_await half(res, 'a');
    co_await other;
  }));
  app.get("/large", AsyncHandler([](const Request &, Response &res) -> Task<void> {
    const auto part = [](Response &r, char c) -> Task<void> {
      r.chunk(std::string(8'000'000, c));
      co_await r.flush();
    };
    auto first = part(res, 'a'); // more than the system takes
    first.resume();
    co_await part(res, 'b'); // is sent by the first one
    co_await first;
  }));
  app.get("/impatient", AsyncHandler([](const Request &, Response &res) -> Task<void> {
    res.chunk(std::string(8'000'000, 'x'));
    EXPECT_FALSE(co_await with_timeout(res.flush(), 20ms));
    EXPECT_FALSE(res.is_stream_open()); // a part of a chunk is not something to go on from
    res.chunk("more");
    co_await res.flush();
  }));
  run();
  for (const int buffer : {0, 4096}) {
    const int fd = connect(buffer);
    put(fd, "GET /two HTTP/1.1\r\nHost: t\r\nConnection: close\r\n\r\n");
    const std::string all = read_to_end(fd);
    ::close(fd);
    size_t at = all.find("\r\n\r\n") + 4;
    size_t a = 0;
    size_t b = 0;
    for (;;) { // every chunk is whole
      const size_t size = std::stoul(all.substr(at, 16), nullptr, 16);
      at = all.find("\r\n", at) + 2;
      if (size == 0) break;
      ASSERT_EQ(size, 50'000U);
      const std::string chunk = all.substr(at, size);
      EXPECT_EQ(chunk, std::string(size, chunk[0]));
      (chunk[0] == 'a' ? a : b) += 1;
      at += size + 2;
    }
    EXPECT_EQ(a, 40U);
    EXPECT_EQ(b, 40U);
    EXPECT_EQ(all.substr(at), "\r\n");
  }
  const int late = connect(4096);
  put(late, "GET /large HTTP/1.1\r\nHost: t\r\nConnection: close\r\n\r\n");
  std::this_thread::sleep_for(50ms);
  const std::string large = read_to_end(late);
  ::close(late);
  EXPECT_EQ(std::ranges::count(large.substr(large.find("\r\n\r\n")), 'a'), 8'000'000 + 2) << "and in the length, 7a1200, twice";
  EXPECT_TRUE(large.ends_with("b\r\n0\r\n\r\n"));
  const int slow = connect(4096);
  put(slow, "GET /impatient HTTP/1.1\r\nHost: t\r\n\r\n");
  std::this_thread::sleep_for(100ms);
  const std::string cut = read_to_end(slow);
  ::close(slow);
  EXPECT_LT(cut.size(), 8'000'000U);
  EXPECT_FALSE(has(cut, "more"));
}

TEST_P(Server, Streaming) {
  std::atomic<int> ended{0};
  std::atomic<bool> go_on{false};
  app.get("/parts", AsyncHandler([&](const Request &, Response &res) -> Task<void> {
    res.header("X-A", "b").chunk("one");
    co_await res.flush();
    while (!go_on) co_await sleep(1);
    res.chunk("two").trailer("X-T", "t");
  }));
  app.get("/endless", AsyncHandler([&](const Request &, Response &res) -> Task<void> {
    const std::string part(1 << 16, 'p');
    while (res.is_stream_open()) {
      res.chunk(part);
      co_await res.flush();
    }
    ended.fetch_add(1);
  }));
  app.set_timeouts({.idle = 30'000, .read = 10'000, .write = 300});
  run();

  const int fd = connect();
  put(fd, "GET /hello HTTP/1.1\r\nHost: t\r\n\r\nGET /parts HTTP/1.1\r\nHost: t\r\n\r\nGET /hello HTTP/1.1\r\nHost: t\r\nConnection: close\r\n\r\n");
  std::string in;
  std::array<char, 4096> buf{};
  for (ssize_t n = 0; !has(in, "one\r\n") && (n = read_some(fd, buf.data(), buf.size())) > 0;)
    in.append(buf.data(), static_cast<size_t>(n));
  EXPECT_TRUE(has(in, "X-A: b\r\n"));
  EXPECT_TRUE(has(in, "Transfer-Encoding: chunked\r\n"));
  EXPECT_TRUE(has(in, "\r\n\r\n3\r\none\r\n"));
  EXPECT_FALSE(has(in, "two"));
  go_on = true;
  for (ssize_t n = 0; (n = read_some(fd, buf.data(), buf.size())) > 0;) in.append(buf.data(), static_cast<size_t>(n));
  EXPECT_TRUE(has(in, "3\r\ntwo\r\n0\r\nX-T: t\r\n\r\nHTTP/1.1 200 OK\r\n")) << in;
  ::close(fd);

  // HTTP/1.0 has no chunks: everything comes at the end.
  const int old = connect();
  put(old, "GET /parts HTTP/1.0\r\n\r\n");
  const std::string all = read_to_end(old);
  ::close(old);
  EXPECT_FALSE(has(all, "Transfer-Encoding"));
  EXPECT_EQ(body_of(all), "onetwo");

  const int stalled = connect(4096);
  put(stalled, "GET /endless HTTP/1.1\r\nHost: t\r\n\r\n");
  const int gone = connect(4096);
  put(gone, "GET /endless HTTP/1.1\r\nHost: t\r\n\r\n");
  std::this_thread::sleep_for(20ms);
  ::close(gone);
  for (int i = 0; i < 300 && ended < 2; ++i) std::this_thread::sleep_for(10ms);
  EXPECT_EQ(ended, 2);
  ::close(stalled);
}

// A handler of App::stream() starts with the header and takes the body as it comes, of any size.
TEST_P(Server, UploadsAreReadAsTheyArrive) {
  std::atomic<int> cut{0};
  app.stream(Method::Post, "/up", AsyncHandler([&](const Request &req, Response &res) -> Task<void> {
    uint64_t size = 0;
    uint64_t sum = 0;
    for (std::string_view part; !(part = co_await req.read()).empty(); size += part.size())
      for (const char c : part) sum = sum * 31 + static_cast<uint8_t>(c);
    if (!req.is_complete()) {
      cut.fetch_add(1);
      res.status(400).body("cut");
      co_return;
    }
    res.body(std::string(req.header("X-Tag")) + "|" + std::to_string(size) + "|" + std::to_string(sum));
  }));
  app.stream(Method::Post, "/echo-parts", AsyncHandler([](const Request &req, Response &res) -> Task<void> {
    for (std::string_view part; !(part = co_await req.read()).empty();) {
      res.chunk(part);
      co_await res.flush();
    }
  }));
  app.stream(Method::Post, "/first", AsyncHandler([](const Request &req, Response &res) -> Task<void> {
    const std::string_view part = co_await req.read();
    res.body(std::string(part.substr(0, 4)));
  }));
  app.use([](const Request &req, Response &res) {
    if (req.header("X-Deny").empty()) return true;
    res.status(403).body("no");
    return false;
  });
  app.set_max_body_size(1000);
  app.set_timeouts({.idle = 300, .read = 10'000, .write = 10'000});
  run();

  const auto expected = [](const std::string &tag, const std::string &body) {
    uint64_t sum = 0;
    for (const char c : body) sum = sum * 31 + static_cast<uint8_t>(c);
    return tag + "|" + std::to_string(body.size()) + "|" + std::to_string(sum);
  };
  std::string big(5'000'000, '\0');
  for (size_t i = 0; i < big.size(); ++i) big[i] = static_cast<char>(i * 7 + i / 251);

  // Far more than the limit for bodies that are collected.
  EXPECT_EQ(body_of(ask("POST /up", "X-Tag: long\r\nContent-Length: " + std::to_string(big.size()) + "\r\n", big)),
            expected("long", big));
  EXPECT_TRUE(has(ask("POST /echo", "Content-Length: 1001\r\n", big.substr(0, 1001)), " 413 "));

  // In chunks of all sizes, sent in pieces of all sizes, with requests before and behind them.
  std::string chunks;
  for (size_t at = 0, n = 1; at < 300'000; n = n * 5 % 7919 + 1) {
    std::array<char, 16> line{};
    const size_t size = std::min(n, 300'000 - at);
    (void)std::snprintf(line.data(), line.size(), "%zx\r\n", size);
    chunks.append(line.data()).append(big, at, size).append("\r\n");
    at += size;
  }
  const std::string all = "GET /hello HTTP/1.1\r\nHost: t\r\n\r\nPOST /up HTTP/1.1\r\nHost: t\r\nX-Tag: a\r\nTransfer-Encoding: chunked\r\n\r\n" + chunks +
                          "0\r\nX-Trailer: 1\r\n\r\nPOST /up HTTP/1.1\r\nHost: t\r\nX-Tag: b\r\nContent-Length: 3\r\n\r\nabc"
                          "GET /hello HTTP/1.1\r\nHost: t\r\nConnection: close\r\n\r\n";
  for (const size_t piece : {size_t{977}, size_t{70'001}, all.size()}) {
    const int fd = connect();
    std::thread writer([&] {
      for (size_t at = 0; at < all.size(); at += piece) {
        put(fd, std::string_view(all).substr(at, piece));
        if (at < 5 * piece) std::this_thread::sleep_for(1ms);
      }
    });
    const std::string in = read_to_end(fd);
    writer.join();
    ::close(fd);
    EXPECT_TRUE(has(in, expected("a", big.substr(0, 300'000)))) << in;
    EXPECT_TRUE(has(in, expected("b", "abc"))) << in;
    EXPECT_TRUE(in.ends_with("\r\n\r\nhi")) << in;
  }

  { // Both directions in turns; the server asks for the body only when the handler does.
    const int fd = connect();
    const auto until = [&](std::string &in, std::string_view end) {
      std::array<char, 512> buf{};
      while (!has(in, end)) {
        const ssize_t n = read_some(fd, buf.data(), buf.size());
        if (n <= 0) return false;
        in.append(buf.data(), static_cast<size_t>(n));
      }
      return true;
    };
    put(fd, "POST /echo-parts HTTP/1.1\r\nHost: t\r\nExpect: 100-continue\r\nTransfer-Encoding: chunked\r\n\r\n");
    std::string in;
    ASSERT_TRUE(until(in, "100 Continue\r\n\r\n"));
    for (const std::string word : {"one", "two", "six"}) {
      put(fd, "3\r\n" + word + "\r\n");
      ASSERT_TRUE(until(in, "3\r\n" + word + "\r\n")) << in;
    }
    put(fd, "0\r\n\r\nGET /hello HTTP/1.1\r\nHost: t\r\n\r\n");
    ASSERT_TRUE(until(in, "\r\n\r\nhi")) << in;
    ::close(fd);
  }
  { // Refused by a middleware: the client is not asked for the body.
    const std::string in = ask("POST /up", "X-Deny: 1\r\nExpect: 100-continue\r\nContent-Length: 9000000\r\n");
    EXPECT_TRUE(has(in, " 403 ")) << in;
    EXPECT_FALSE(has(in, "100 Continue"));
  }
  { // The handler has seen enough. The rest cannot be told from a request, so this was the last.
    const int fd = connect();
    put(fd, "POST /first HTTP/1.1\r\nHost: t\r\nContent-Length: 100000\r\n\r\nGET /hello HTTP/1.1\r\nHost: t\r\n\r\n");
    const std::string in = read_to_end(fd);
    ::close(fd);
    EXPECT_TRUE(has(in, "Connection: close\r\n"));
    EXPECT_EQ(body_of(in), "GET ");
  }
  // Wrong, broken off, and silent for too long: the handler hears of each, and can answer.
  {
    const int fd = connect();
    put(fd, "POST /up HTTP/1.1\r\nHost: t\r\nTransfer-Encoding: chunked\r\n\r\n");
    std::this_thread::sleep_for(20ms); // all at once it would be refused without the handler
    put(fd, "3\r\nabcd\r\n");
    EXPECT_EQ(body_of(read_to_end(fd)), "cut");
    ::close(fd);
  }
  {
    const int fd = connect();
    put(fd, "POST /up HTTP/1.1\r\nHost: t\r\nContent-Length: 10\r\n\r\nabc");
    ::shutdown(fd, SHUT_WR);
    EXPECT_EQ(body_of(read_to_end(fd)), "cut");
    ::close(fd);
  }
  EXPECT_EQ(body_of(ask("POST /up", "Content-Length: 10\r\n", "abc")), "cut");
  for (int i = 0; i < 20; ++i) {
    const int fd = connect();
    put(fd, "POST /up HTTP/1.1\r\nHost: t\r\nContent-Length: 10\r\n\r\nabc");
    ::close(fd);
  }
  for (int i = 0; i < 300 && cut < 23; ++i) std::this_thread::sleep_for(10ms);
  EXPECT_EQ(cut, 23);
}

// Whoever checks who is asking in a middleware must be asked before a WebSocket is opened, too.
TEST_P(Server, MiddlewaresSeeEveryRequest) {
  for (const bool async : {false, true}) {
    App guarded(1, GetParam().second);
    guarded.set_signal_handling(false);
    std::atomic<int> seen{0};
    guarded.use([&](const Request &req, Response &res) {
      seen.fetch_add(1);
      if (req.header("Authorization") == "ok") return true;
      res.status(401).body("who?");
      return false;
    });
    if (async)
      guarded.use_async([](const Request &req, Response &res, NextFn next) -> Task<bool> {
        co_await sleep(1);
        co_await next();
        res.header("X-Status", std::to_string(res.status_code()));
        if (!req.header("X-Late").empty()) res.status(409).body("changed");
        co_return true;
      });
    std::atomic<int> opened{0};
    guarded.get("/hello", Handler([](const Request &, Response &res) { res.body("hi"); }));
    guarded.ws("/ws", {.on_open = [&](auto) { opened.fetch_add(1); },
                       .on_message = [](auto conn, WsMessage m) { conn->send_text(m.text()); }});
    std::thread t([&] { EXPECT_TRUE(guarded.listen(0)); });
    while (guarded.port() == 0) std::this_thread::sleep_for(1ms);

    const auto talk = [&](const std::string &request, std::string_view until) {
      const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
      const timeval tv{5, 0};
      setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
      sockaddr_in a{};
      a.sin_family = AF_INET;
      a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
      a.sin_port = htons(guarded.port());
      EXPECT_EQ(::connect(fd, reinterpret_cast<sockaddr *>(&a), sizeof(a)), 0);
      put(fd, request);
      std::string in;
      std::array<char, 1024> buf{};
      for (ssize_t n = 0; !has(in, until) && (n = read_some(fd, buf.data(), buf.size())) > 0;)
        in.append(buf.data(), static_cast<size_t>(n));
      ::close(fd);
      return in;
    };
    const std::string upgrade = "GET /ws HTTP/1.1\r\nHost: x\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                                "Sec-WebSocket-Version: 13\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n";
    // The connection stays usable after the refusal.
    const std::string refused = talk(upgrade + "\r\nGET /hello HTTP/1.1\r\nHost: t\r\nAuthorization: ok\r\n\r\n", "\r\n\r\nhi");
    EXPECT_TRUE(refused.starts_with("HTTP/1.1 401 ")) << refused;
    EXPECT_TRUE(refused.ends_with("hi")) << refused;
    EXPECT_EQ(opened, 0);
    // A masked frame right behind the request: "hey"
    const std::string frame("\x81\x83\0\0\0\0hey", 9);
    const std::string open = talk(upgrade + "Authorization: ok\r\n\r\n" + frame, "\x81\x03hey");
    EXPECT_TRUE(open.starts_with("HTTP/1.1 101 ")) << open;
    EXPECT_TRUE(open.ends_with("\x81\x03hey"));
    EXPECT_EQ(opened, 1);
    // A path without a route.
    const std::string missing = talk("GET /nowhere HTTP/1.1\r\nHost: t\r\nAuthorization: ok\r\nConnection: close\r\n\r\n", "\1");
    EXPECT_TRUE(missing.starts_with("HTTP/1.1 404 ")) << missing;
    EXPECT_EQ(has(missing, "X-Status: 404\r\n"), async) << missing;
    if (async) {
      const std::string late = talk(upgrade + "Authorization: ok\r\nX-Late: 1\r\n\r\n", "changed");
      EXPECT_TRUE(late.starts_with("HTTP/1.1 409 ")) << late;
      EXPECT_EQ(opened, 1);
    }
    EXPECT_EQ(seen, async ? 5 : 4);
    guarded.stop();
    t.join();
  }
}

TEST_P(Server, Timeouts) {
  app.set_timeouts({.idle = 150, .read = 150, .write = 150});
  run();
  const int idle = connect();
  put(idle, "GET /x HTTP/1.1\r\nHost: t\r\n\r\n");
  const int half = connect();
  put(half, "GET /x HTTP/1.1\r\nHost: t\r\nHo");
  const int drip = connect();
  std::thread dripping([&] { // a byte now and then must not extend the time
    for (int i = 0; i < 12; ++i) {
      put(drip, "a");
      std::this_thread::sleep_for(30ms);
    }
  });
  const auto start = std::chrono::steady_clock::now();
  EXPECT_TRUE(has(read_to_end(half), "408"));
  EXPECT_TRUE(has(read_to_end(idle), "200"));
  EXPECT_TRUE(has(read_to_end(drip), "408"));
  EXPECT_LT(std::chrono::steady_clock::now() - start, 2s);
  dripping.join();
  // A handler may take longer than any of them.
  app.set_timeouts({.idle = 20, .read = 20, .write = 20});
  EXPECT_TRUE(has(ask("POST /slow/1", "Content-Length: 1\r\n", "z"), "1||z"));
  for (const int fd : {idle, half, drip}) ::close(fd);
}

// Its upload has come to a halt, so reading from it is over. Then it does not take the answer either.
TEST_P(Server, AnUploadThatStopsAndDoesNotReadIsGivenUp) {
  app.stream(Method::Post, "/up", AsyncHandler([big = std::string(8 << 20, 'z')](const Request &req, Response &res) -> Task<void> {
    while (!(co_await req.read()).empty()) {}
    EXPECT_FALSE(req.is_complete());
    res.body(big);
  }));
  app.set_timeouts({.idle = 150, .read = 150, .write = 150});
  run();
  const int fd = connect(4096);
  put(fd, "POST /up HTTP/1.1\r\nHost: t\r\nContent-Length: 100\r\n\r\nabc");
  const auto start = std::chrono::steady_clock::now();
  while (app.snapshot_metrics().active_connections == 0 && std::chrono::steady_clock::now() - start < 10s) std::this_thread::sleep_for(1ms);
  while (app.snapshot_metrics().active_connections > 0 && std::chrono::steady_clock::now() - start < 10s) std::this_thread::sleep_for(1ms);
  EXPECT_LT(std::chrono::steady_clock::now() - start, 3s);
  ::close(fd);
}

TEST_P(Server, Ranges) {
  const std::string file = "/tmp/qbuem_range_" + std::to_string(::getpid());
  std::ofstream(file) << "0123456789";
  app.get("/file", [&](const Request &, Response &res) {
    res.header("ETag", "\"v1\"").sendfile_path(file, 10);
  });
  app.get("/mem", [](const Request &, Response &res) { res.etag("v1").body("0123456789"); });
  app.get("/gone", [](const Request &, Response &res) { res.sendfile_path("/nonexistent/file", 5); });
  run();
  for (const std::string path : {"/file", "/mem"}) {
    const std::string get = "GET " + path;
    EXPECT_EQ(body_of(ask(get)), "0123456789");
    const std::string part = ask(get, "Range: bytes=2-4\r\n");
    EXPECT_TRUE(has(part, "206 Partial Content") && has(part, "Content-Range: bytes 2-4/10") &&
                has(part, "Content-Length: 3\r\n"));
    EXPECT_EQ(body_of(part), "234");
    EXPECT_EQ(body_of(ask(get, "Range: bytes=-3\r\n")), "789");
    EXPECT_EQ(body_of(ask(get, "Range: bytes=8-\r\n")), "89");
    EXPECT_EQ(body_of(ask(get, "Range: bytes=8-99999999999999999999\r\n")), "0123456789"); // not a number
    EXPECT_EQ(body_of(ask(get, "Range: bytes=8-999\r\n")), "89");
    EXPECT_EQ(body_of(ask(get, "Range: bytes=5-2\r\n")), "0123456789");
    EXPECT_EQ(body_of(ask(get, "Range: bytes=1-2,4-5\r\n")), "0123456789");
    EXPECT_TRUE(has(ask(get, "Range: bytes=10-\r\n"), "416 Range Not Satisfiable"));
    EXPECT_EQ(body_of(ask(get, "Range: bytes=0-1\r\nIf-Range: \"v0\"\r\n")), "0123456789");
    EXPECT_EQ(body_of(ask(get, "Range: bytes=0-1\r\nIf-Range: \"v1\"\r\n")), "01");
    const std::string same = ask(get, "If-None-Match: \"v0\", W/\"v1\"\r\n");
    EXPECT_TRUE(has(same, "304 Not Modified") && has(same, "ETag: \"v1\"") && !has(same, "Content-Length"));
    EXPECT_EQ(body_of(same), "");
    const std::string head = ask("HEAD " + path);
    EXPECT_TRUE(has(head, "Content-Length: 10\r\n"));
    EXPECT_EQ(body_of(head), "");
  }
  EXPECT_TRUE(has(ask("GET /gone"), "404"));
  ::unlink(file.c_str());
}

TEST_P(Server, LargeFileArrivesWhole) {
  const std::string file = "/tmp/qbuem_large_" + std::to_string(::getpid());
  std::string content(20 << 20, '\0');
  std::mt19937 g(3);
  for (size_t i = 0; i + 4 <= content.size(); i += 4) *reinterpret_cast<uint32_t *>(content.data() + i) = g();
  std::ofstream(file, std::ios::binary) << content;
  app.get("/file", [&](const Request &, Response &res) { res.sendfile_path(file, content.size()); });
  run();
  std::vector<std::thread> clients;
  std::atomic<int> good{0};
  for (int i = 0; i < 4; ++i) clients.emplace_back([&] { good += body_of(ask("GET /file")) == content ? 1 : 0; });
  for (auto &c : clients) c.join();
  EXPECT_EQ(good.load(), 4);
  ::unlink(file.c_str());
}

TEST_P(Server, ChunkedResponsesEnd) {
  app.get("/chunks", [](const Request &, Response &res) { res.chunk("ab").chunk("cde").end_chunks(); });
  app.get("/open", [](const Request &, Response &res) { res.chunk("ab"); });
  app.get("/trailer", [](const Request &, Response &res) { res.chunk("ab").end_chunks().trailer("X-Sum", "1"); });
  app.get("/sse", AsyncHandler([](const Request &, Response &res) -> Task<void> {
    SseStream sse(res);
    for (int i = 0; i < 3; ++i) {
      co_await sse.send_async(std::to_string(i));
      co_await sleep(2);
    }
  }));
  run();
  EXPECT_EQ(body_of(ask("GET /chunks")), "2\r\nab\r\n3\r\ncde\r\n0\r\n\r\n");
  EXPECT_EQ(body_of(ask("GET /open")), "2\r\nab\r\n0\r\n\r\n");
  EXPECT_EQ(body_of(ask("GET /trailer")), "2\r\nab\r\n0\r\nX-Sum: 1\r\n\r\n");
  const std::string sse = ask("GET /sse");
  EXPECT_TRUE(has(sse, "data: 0\n") && has(sse, "data: 2\n") && sse.ends_with("\r\n0\r\n\r\n"));
  EXPECT_EQ(body_of(ask("HEAD /chunks")), "");
}

TEST_P(Server, HeadersCannotBeInjected) {
  app.get("/set", [](const Request &, Response &res) {
    res.header("X-A", "1\r\nX-Evil: 1\r\n\r\n<html>").header("Bad Name", "x").header("Content-Length", "99");
    res.set_cookie("a", "b\r\nX-Evil: 1").header("x-a", std::string(res.get_header("X-A")) + "!").body("ok");
  });
  run();
  const std::string all = ask("GET /set");
  EXPECT_FALSE(has(all, "\nX-Evil"));
  EXPECT_FALSE(has(all, "Bad Name"));
  EXPECT_FALSE(has(all, "99"));
  EXPECT_FALSE(has(all, "X-A:")); // replaced by x-a
  EXPECT_TRUE(has(all, "x-a: 1"));
  EXPECT_EQ(body_of(all), "ok");
}

TEST_P(Server, StaticFiles) {
  namespace fs = std::filesystem;
  const fs::path root = fs::path("/tmp") / ("qbuem_static_" + std::to_string(::getpid()));
  fs::create_directories(root / "public" / "css");
  const auto write = [&](const char *name, std::string_view text) { std::ofstream(root / name) << text; };
  write("secret", "SECRET");
  write("public/index.html", "INDEX");
  write("public/css/a.css", "CSS");
  write("public/my file+1.txt", "SPACE");
  write("public/\xED\x95\x9C\xEA\xB8\x80.txt", "HANGUL");
  write("public/100%.txt", "PERCENT");
  write("public/data..x", "DOTS");
  write("public/..data", "HIDDEN");
  app.serve_static("/static", (root / "public").string());
  app.get("/x/:name", [](const Request &req, Response &res) { res.body(req.param("name")); });
  run();

  EXPECT_EQ(body_of(ask("GET /static/")), "INDEX");
  const std::string css = ask("GET /static/css/a.css");
  EXPECT_EQ(body_of(css), "CSS");
  EXPECT_TRUE(has(css, "Content-Type: text/css"));
  EXPECT_EQ(body_of(ask("GET /static/my%20file+1.txt")), "SPACE");
  EXPECT_EQ(body_of(ask("GET /static/%ED%95%9C%ea%b8%80.txt")), "HANGUL");
  EXPECT_EQ(body_of(ask("GET /static/100%.txt")), "PERCENT") << "not a code, so it is itself";
  EXPECT_EQ(body_of(ask("GET /static/100%25.txt")), "PERCENT");
  EXPECT_EQ(body_of(ask("GET /static/data..x")), "DOTS");
  EXPECT_TRUE(has(ask("GET /static/..data"), " 404 ")) << "climbs nowhere, but begins with a dot";
  for (const std::string path : {"no", "css", "css/a.css%00.txt", "css/a.css/", "%2525"}) {
    const std::string answer = ask("GET /static/" + path);
    EXPECT_TRUE(has(answer, " 404 ")) << path << answer;
  }
  // Whoever decodes such a path would be somewhere else.
  for (const std::string path : {"../secret", "%2e%2e/secret", ".%2E/secret", "..%2fsecret", "css/..%2F..%2Fsecret", "%2e%2e%2fsecret",
                                 "css%2f..%2f../secret", "css/..", "css/%2e."}) {
    const std::string answer = ask("GET /static/" + path);
    EXPECT_TRUE(has(answer, " 400 ") && !has(answer, "SECRET")) << path << answer;
  }
  EXPECT_TRUE(has(ask("GET /x/..%2f..%2fsecret"), " 400 "));
  EXPECT_EQ(body_of(ask("GET /x/a..b...c%2e")), "a..b...c%2e");
  fs::remove_all(root);
}

TEST_P(Server, MethodsAndMalformedRequests) {
  run();
  const std::string wrong = ask("DELETE /hello");
  EXPECT_TRUE(has(wrong, "405") && has(wrong, "Allow: GET\r\n"));
  EXPECT_TRUE(has(ask("GET http://example.com/hello"), "\r\n\r\nhi"));
  for (const std::string bad : {"GET /hello HTTP/2.0\r\n\r\n", "GET  HTTP/1.1\r\nHost: t\r\n\r\n", "\x16\x03\x01\r\n\r\n",
                                "GET /hello HTTP/1.1\r\nHost: t\r\nA\x01: b\r\n\r\n", "GET /%2e%2e/x HTTP/1.1\r\nHost: t\r\n\r\n",
                                "POST /echo HTTP/1.1\r\nHost: t\r\nTransfer-Encoding: chunked\r\n\r\n5\nhello\r\n0\r\n\r\n",
                                "POST /echo HTTP/1.1\r\nHost: t\r\nTransfer-Encoding: chunked\r\n\r\n5;\n\r\nhello\r\n0\r\n\r\n",
                                "POST /echo HTTP/1.1\r\nHost: t\r\nContent-Length: 18446744073709551617\r\n\r\na",
                                "POST /echo HTTP/1.1\r\nHost: t\r\nContent-Length: +1\r\n\r\na"}) {
    const int fd = connect();
    put(fd, bad + "GET /x HTTP/1.1\r\nHost: t\r\n\r\n"); // must not be answered
    const std::string all = read_to_end(fd);
    EXPECT_TRUE(has(all, "HTTP/1.1 4") || has(all, "HTTP/1.1 505")) << bad << all;
    EXPECT_FALSE(has(all, "200 OK")) << bad;
    ::close(fd);
  }
  EXPECT_TRUE(has(ask("GET /hello", "X: " + std::string(9000, 'a') + "\r\n"), "431"));
}

TEST_P(Server, ConnectionLimit) {
  app.set_max_connections(3);
  run();
  std::vector<int> open;
  for (int i = 0; i < 3; ++i) {
    open.push_back(connect());
    put(open.back(), "GET /x HTTP/1.1\r\nHost: t\r\n\r\n");
    char c = 0;
    ASSERT_EQ(read_some(open.back(), &c, 1), 1);
  }
  const std::string refused = ask("GET /x");
  EXPECT_TRUE(has(refused, "503") && refused.ends_with("connections\"}"));
  for (const int fd : open) ::close(fd);
}

// Thousands of answers without the client reading one: neither side may lock up.
TEST_P(Server, PipeliningFlood) {
  run();
  const int fd = connect();
  constexpr int kRequests = 50'000;
  std::thread writer([&] {
    std::string some;
    for (int i = 0; i < 100; ++i) some += "GET /x HTTP/1.1\r\nHost: t\r\n\r\n";
    for (int i = 0; i < kRequests / 100; ++i) put(fd, some);
    put(fd, "GET /hello HTTP/1.1\r\nHost: t\r\nConnection: close\r\n\r\n");
  });
  const std::string all = read_to_end(fd);
  writer.join();
  ::close(fd);
  size_t answers = 0;
  for (size_t at = all.find("200 OK"); at != std::string::npos; at = all.find("200 OK", at + 1)) ++answers;
  EXPECT_EQ(answers, static_cast<size_t>(kRequests) + 1);
  EXPECT_TRUE(all.ends_with("hi"));
}

// More answers than the sockets take at once: they wait for the client, and none is lost.
TEST_P(Server, PipelinedAnswersWaitForTheClient) {
  const std::string text(20'000, 'x');
  app.get("/big", [&](const Request &, Response &res) { res.body(text); });
  run();
  const int fd = connect();
  std::string all;
  for (int i = 0; i < 1000; ++i) all += "GET /big HTTP/1.1\r\nHost: t\r\n\r\n";
  all += "GET /hello HTTP/1.1\r\nHost: t\r\nConnection: close\r\n\r\n";
  put(fd, all);
  std::this_thread::sleep_for(100ms);
  const std::string answers = read_to_end(fd);
  ::close(fd);
  EXPECT_GT(answers.size(), 1000 * text.size());
  EXPECT_TRUE(answers.ends_with("hi"));
}

// Answers so small that they are collected. When there are enough they have to wait for the client, too.
TEST_P(Server, ManySmallAnswersWaitForTheClient) {
  app.get("/small", [](const Request &, Response &res) { res.body(std::string(300, 'y')); });
  run();
  const int fd = connect();
  std::thread asking([fd] {
    std::string some;
    for (int i = 0; i < 100; ++i) some += "GET /small HTTP/1.1\r\nHost: t\r\n\r\n";
    for (int i = 0; i < 300; ++i) put(fd, some);
    put(fd, "GET /hello HTTP/1.1\r\nHost: t\r\nConnection: close\r\n\r\n");
  });
  std::this_thread::sleep_for(200ms);
  const std::string answers = read_to_end(fd);
  asking.join();
  ::close(fd);
  size_t n = 0;
  for (size_t at = 0; (at = answers.find(" 200 OK", at)) != std::string::npos; ++at) ++n;
  EXPECT_EQ(n, 30'001U);
  EXPECT_TRUE(answers.ends_with("hi"));
}

TEST_P(Server, AFileThatGetsShorterBreaksTheConnection) {
  const std::string file = "/tmp/qbuem_shorter_" + std::to_string(::getpid());
  constexpr size_t kSize = 50 << 20;
  std::ofstream(file) << std::string(kSize, 'x');
  app.get("/file", [&](const Request &, Response &res) { res.sendfile_path(file, kSize); });
  run();
  const int fd = connect();
  put(fd, "GET /file HTTP/1.1\r\nHost: t\r\nConnection: close\r\n\r\n");
  std::this_thread::sleep_for(50ms); // until the socket takes no more
  ASSERT_EQ(::truncate(file.c_str(), 10), 0);
  const std::string all = read_to_end(fd);
  ::close(fd);
  EXPECT_TRUE(has(all, "Content-Length: " + std::to_string(kSize))) << all.substr(0, 300);
  EXPECT_LT(body_of(all).size(), kSize) << "it must not look complete";
  EXPECT_EQ(body_of(ask("GET /file")).size(), 10U) << "the size is that of the file, not what the handler says";
  ::unlink(file.c_str());
}

// The body and the next request came with the header: nothing had to be copied or read.
TEST_P(Server, ARequestRightBehindAnUpload) {
  app.stream(Method::Post, "/up", AsyncHandler([](const Request &req, Response &res) -> Task<void> {
    std::string all;
    for (std::string_view part; !(part = co_await req.read()).empty();) all += part;
    res.body("<" + all + ">");
  }));
  run();
  const int fd = connect();
  put(fd, "POST /up HTTP/1.1\r\nHost: t\r\nContent-Length: 4\r\n\r\nbodyPOST /up HTTP/1.1\r\nHost: t\r\nTransfer-Encoding: chunked\r\n\r\n"
          "3\r\nabc\r\n0\r\n\r\nGET /hello HTTP/1.1\r\nHost: t\r\nConnection: close\r\n\r\n");
  const std::string all = read_to_end(fd);
  ::close(fd);
  EXPECT_TRUE(has(all, "<body>") && has(all, "<abc>") && all.ends_with("hi")) << all;
}

// Larger than what is kept for other handlers, and there at once all the same.
TEST_P(Server, ALargeUploadThatIsThereAtOnce) {
  app.set_max_body_size(10);
  app.stream(Method::Post, "/up", AsyncHandler([](const Request &req, Response &res) -> Task<void> {
    size_t n = 0;
    for (std::string_view part; !(part = co_await req.read()).empty();) n += part.size();
    res.body(std::to_string(n));
  }));
  run();
  const int fd = connect();
  put(fd, "POST /up HTTP/1.1\r\nHost: t\r\nContent-Length: 100\r\n\r\n" + std::string(100, 'x') + "GET /hello HTTP/1.1\r\nHost: t\r\nConnection: close\r\n\r\n");
  const std::string all = read_to_end(fd);
  ::close(fd);
  EXPECT_TRUE(has(all, "\r\n\r\n100HTTP/1.1 200") && all.ends_with("hi")) << all;
}

TEST_P(Server, HeartbeatsOfEventStreams) {
  app.get("/sse", AsyncHandler([](const Request &, Response &res) -> Task<void> {
    SseStream sse(res);
    co_await sse.heartbeat_async();
    EXPECT_TRUE(sse.is_open());
    co_await sse.send_async("1");
    co_await sse.close_async();
    EXPECT_FALSE(sse.is_open());
    co_await sse.heartbeat_async(); // too late
  }));
  run();
  const std::string all = ask("GET /sse");
  EXPECT_TRUE(has(all, ": ping\n\n") && has(all, "data: 1\n") && all.ends_with("\r\n0\r\n\r\n")) << all;
}

TEST_P(Server, StopLetsRequestsFinish) {
  run();
  const int busy = connect();
  put(busy, slow("5", "work"));
  const int idle = connect();
  put(idle, "GET /x HTTP/1.1\r\nHost: t\r\n\r\n");
  std::this_thread::sleep_for(20ms);
  const auto start = std::chrono::steady_clock::now();
  app.stop();
  app.stop();
  EXPECT_TRUE(has(read_to_end(busy), "5|t5|work"));
  EXPECT_TRUE(has(read_to_end(idle), "200 OK"));
  thread.join();
  EXPECT_LT(std::chrono::steady_clock::now() - start, 1s);
  ::close(busy);
  ::close(idle);
}

// A stream of events waits for ever. It ends in order when the server does, and not only after the time limit.
TEST_P(Server, StoppingEndsHandlersThatWait) {
  AsyncChannel<int> events(4);
  std::atomic<int> ended{0};
  app.get("/events", AsyncHandler([&](const Request &, Response &res) -> Task<void> {
    SseStream sse(res);
    co_await sse.send_async("begin");
    while (true) {
      const auto e = co_await with_stop(with_timeout(events.recv(), 60s), app.stopping());
      if (!e) {
        EXPECT_EQ(e.error(), std::errc::operation_canceled);
        break;
      }
    }
    ++ended;
  }));
  for (int round = 1; round <= 3; ++round) { // each listen() has its own token
    run();
    EXPECT_FALSE(app.stopping().stop_requested());
    const std::stop_token token = app.stopping();
    std::array<int, 4> fds{};
    for (int &fd : fds) {
      fd = connect();
      put(fd, "GET /events HTTP/1.1\r\nHost: t\r\n\r\n");
      std::string in;
      std::array<char, 4096> buf{};
      while (!has(in, "data: begin")) {
        const ssize_t n = read_some(fd, buf.data(), buf.size());
        ASSERT_GT(n, 0);
        in.append(buf.data(), static_cast<size_t>(n));
      }
    }
    const auto start = std::chrono::steady_clock::now();
    app.stop();
    EXPECT_TRUE(token.stop_requested());
    for (const int fd : fds) {
      EXPECT_TRUE(read_to_end(fd).ends_with("0\r\n\r\n"));
      ::close(fd);
    }
    thread.join();
    EXPECT_LT(std::chrono::steady_clock::now() - start, 2s);
    EXPECT_EQ(ended, round * 4);
    EXPECT_EQ(app.snapshot_metrics().active_connections, 0U);
  }
}

// As soon as the port is known, stopping() and stop() are about this run and not the last one.
TEST_P(Server, StopAsSoonAsItListens) {
  for (int round = 0; round < 300; ++round) {
    thread = std::thread([this] { EXPECT_TRUE(app.listen(0)); });
    while (app.port() == 0) {} // no pause: the moment is short
    const std::stop_token token = app.stopping();
    const bool was_stopped = token.stop_requested();
    app.stop();
    thread.join();
    ASSERT_FALSE(was_stopped) << round;
    ASSERT_TRUE(token.stop_requested()) << round;
    ASSERT_TRUE(app.stopping().stop_requested()) << round;
  }
}

// What is left of one listen() must not end the next one, at once or after a while.
class ListenAgain : public Server {
protected:
  using Server::Server;
  void end(int drain_timeout_ms) {
    app.stop(drain_timeout_ms);
    thread.join();
  }
  // Whether listen() is still at work `time` after it began.
  void begin_and_expect_it_lasts(std::chrono::milliseconds time) {
    std::atomic<bool> over{false};
    thread = std::thread([this, &over] {
      EXPECT_TRUE(app.listen(0));
      over = true;
    });
    for (const auto until = std::chrono::steady_clock::now() + time; std::chrono::steady_clock::now() < until && !over;)
      std::this_thread::sleep_for(1ms);
    while (app.port() == 0 && !over) std::this_thread::sleep_for(1ms);
    EXPECT_FALSE(over);
    if (!over) {
      EXPECT_TRUE(has(ask("GET /hello"), "hi"));
      app.stop();
    }
    thread.join();
  }
  void several_stops() {
    for (int round = 0; round < 40; ++round) {
      run();
      std::thread other([this] { app.stop(20); });
      app.stop(20);
      other.join();
      thread.join();
      // One of them may have come after the end, and then it is for the next listen(). Let one take it.
      app.stop(0);
      EXPECT_TRUE(app.listen(0));
      begin_and_expect_it_lasts(40ms);
    }
  }
};
INSTANTIATE_TEST_SUITE_P(Reactors, ListenAgain, ::testing::ValuesIn(kinds()),
                         [](const auto &info) { return info.param.first; });

TEST_P(ListenAgain, AfterARequestThatNeverCameToItsEnd) {
  run();
  const int fd = connect();
  put(fd, "GET /hello HTTP/1.1\r\nHost: t\r\nX-Half: ");
  while (app.snapshot_metrics().active_connections == 0) std::this_thread::sleep_for(1ms);
  std::this_thread::sleep_for(20ms); // it has been read
  end(30);
  ::close(fd);
  begin_and_expect_it_lasts(50ms);
}

TEST_P(ListenAgain, WhileAHandlerOfTheLastTimeStillWaits) {
  std::atomic<int> waiting{0};
  std::atomic<int> gone_on{0};
  app.get("/long", AsyncHandler([&](const Request &, Response &res) -> Task<void> {
    ++waiting;
    co_await sleep(200);
    ++gone_on;
    res.body("late");
  }));
  run();
  const int fd = connect();
  put(fd, "GET /long HTTP/1.1\r\nHost: t\r\nConnection: close\r\n\r\n");
  while (waiting == 0) std::this_thread::sleep_for(1ms);
  end(20);
  ::close(fd);
  begin_and_expect_it_lasts(400ms); // the handler goes on, and its connection ends, meanwhile
  EXPECT_EQ(gone_on, 1);
}

TEST_P(ListenAgain, AfterAWebSocketThatDoesNotAnswer) {
  app.ws("/ws", {});
  run();
  const int fd = connect();
  put(fd, "GET /ws HTTP/1.1\r\nHost: x\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Version: 13\r\n"
          "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n\r\n");
  std::array<char, 1024> buf{};
  ASSERT_GT(read_some(fd, buf.data(), buf.size()), 0);
  end(30); // the Close frame gets no answer
  begin_and_expect_it_lasts(50ms);
  ::close(fd);
}

TEST_P(ListenAgain, AfterAStopThatTookEffectBeforeItReturned) {
  for (int round = 0; round < 60; ++round) {
    run();
    end(20);
    begin_and_expect_it_lasts(40ms);
  }
}

TEST_P(ListenAgain, AfterSeveralStops) { several_stops(); }
class ListenAgainWithThreads : public ListenAgain {
protected:
  ListenAgainWithThreads() : ListenAgain(4) {}
};
INSTANTIATE_TEST_SUITE_P(Reactors, ListenAgainWithThreads, ::testing::ValuesIn(kinds()),
                         [](const auto &info) { return info.param.first; });
TEST_P(ListenAgainWithThreads, AfterSeveralStops) { several_stops(); }

TEST_P(ListenAgain, AStopBeforehandCounts) {
  for (const int limit : {5000, 0}) {
    app.stop(limit);
    const auto begin = std::chrono::steady_clock::now();
    EXPECT_TRUE(app.listen(0));
    EXPECT_LT(std::chrono::steady_clock::now() - begin, 4s);
    EXPECT_TRUE(app.stopping().stop_requested());
    begin_and_expect_it_lasts(20ms);
  }
}

TEST_P(Server, CanBeStoppedByAHandlerAndListenAgain) {
  app.get("/stop", [&](const Request &, Response &res) {
    app.stop();
    res.body("bye");
  });
  for (int i = 0; i < 3; ++i) {
    std::atomic<bool> done{false};
    std::thread t([&] {
      EXPECT_TRUE(app.listen(0));
      done = true;
    });
    std::string answer;
    for (int k = 0; k < 200 && !has(answer, "bye"); ++k) {
      std::this_thread::sleep_for(5ms);
      if (app.port() == 0) continue;
      const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
      sockaddr_in a{};
      a.sin_family = AF_INET;
      a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
      a.sin_port = htons(app.port());
      if (::connect(fd, reinterpret_cast<sockaddr *>(&a), sizeof(a)) == 0) {
        put(fd, "GET /stop HTTP/1.1\r\nHost: t\r\nConnection: close\r\n\r\n");
        answer = read_to_end(fd);
      }
      ::close(fd);
    }
    EXPECT_TRUE(has(answer, "bye"));
    t.join();
    EXPECT_TRUE(done);
  }
}

// Clients that do everything at any time, on several threads.
TEST_P(Server, Chaos) {
  app.get("/later", AsyncHandler([](const Request &, Response &res) -> Task<void> {
    static std::atomic<unsigned> n{0};
    co_await sleep(static_cast<int>(n++ % 7));
    res.body(std::string(n % 3 == 0 ? 200'000 : 10, 'q'));
  }));
  run();
  std::vector<std::thread> clients;
  for (unsigned t = 0; t < 8; ++t)
    clients.emplace_back([&, t] {
      std::mt19937 g(t);
      for (int i = 0; i < 120; ++i) {
        const int fd = connect();
        for (unsigned k = g() % 5; k > 0; --k) {
          switch (g() % 6) {
          case 0: put(fd, "GET /hello HTTP/1.1\r\nHost: t\r\n\r\n"); break;
          case 1: put(fd, "GET /later HTTP/1.1\r\nHost: t\r\n\r\nGET /later HTTP/1.1\r\nHost: t\r\n\r\n"); break;
          case 2: put(fd, "POST /echo HTTP/1.1\r\nHost: t\r\nContent-Length: 50\r\n\r\nabc"); break;
          case 3: put(fd, "nonsense\r\n\r\n"); break;
          case 4: put(fd, "GET /boom?late=1 HTTP/1.1\r\nHost: t\r\n\r\n"); break;
          default: {
            char buf[512];
            (void)::recv(fd, buf, sizeof(buf), MSG_DONTWAIT);
          }
          }
        }
        if (g() % 4 == 0) {
          const linger l{1, 0}; // reset instead of a normal close
          setsockopt(fd, SOL_SOCKET, SO_LINGER, &l, sizeof(l));
        }
        ::close(fd);
      }
    });
  for (auto &c : clients) c.join();
  std::string last;
  for (int i = 0; i < 100 && last.empty(); ++i) { // as in connect(): the queue may still be full
    last = ask("GET /hello");
    if (last.empty()) std::this_thread::sleep_for(20ms);
  }
  EXPECT_TRUE(has(last, "hi")) << last;
}

/// Connections that wait to be taken when the server is stopped are closed, whichever thread they were meant for.
TEST(ServerStop, ConnectionsOnTheirWay) {
  for (int round = 0; round < 5; ++round) {
    App app(2);
    app.set_signal_handling(false);
    std::atomic<int> held{0};
    app.get("/hold", [&](const Request &, Response &res) {
      ++held;
      std::this_thread::sleep_for(60ms); // nothing else happens in this thread
      res.body("x");
    });
    std::thread t([&] { EXPECT_TRUE(app.listen(0)); });
    while (app.port() == 0) std::this_thread::sleep_for(1ms);
    std::vector<int> fds;
    const auto dial = [&] {
      const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
      sockaddr_in a{};
      a.sin_family = AF_INET;
      a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
      a.sin_port = htons(app.port());
      EXPECT_EQ(::connect(fd, reinterpret_cast<sockaddr *>(&a), sizeof(a)), 0);
      fds.push_back(fd);
      return fd;
    };
    const std::string_view ask = "GET /hold HTTP/1.1\r\nHost: x\r\n\r\n";
    for (int i = 0; i < 2; ++i) EXPECT_EQ(blocking_write(dial(), ask.data(), ask.size()), static_cast<ssize_t>(ask.size()));
    for (int i = 0; i < 1000 && held < 2; ++i) std::this_thread::sleep_for(1ms);
    for (int i = 0; i < 20; ++i) (void)dial();
    app.stop();
    t.join();
    EXPECT_EQ(app.snapshot_metrics().active_connections, 0U);
    for (const int fd : fds) ::close(fd);
  }
}
