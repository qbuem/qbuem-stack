// The HTTP client: URLs, the response parser, name lookup, and requests to a server that answers
// whatever a test wants.

#include "quiet_port.hpp"
#include "silent.hpp"
#include "test.hpp"

#include "reactor_kinds.hpp"

#include <qbuem/http/fetch.hpp>
#include <qbuem/net/dns.hpp>
#include <qbuem/net/tcp_listener.hpp>
#include <qbuem/transport/plain_transport.hpp>
#include <qbuem/qbuem_stack.hpp>

#include <atomic>
#include <functional>
#include <memory>
#include <random>
#include <string>
#include <thread>

using namespace qbuem;
using namespace std::chrono_literals;

#define CO_ASSERT(x)       \
  if (!(x)) {              \
    ADD_FAILURE() << #x;   \
    co_return;             \
  }

namespace {

// ── URLs ─────────────────────────────────────────────────────────────────────

std::string parts(const Result<ParsedUrl> &u) {
  return u ? u->scheme + "|" + u->host + "|" + std::to_string(u->port) + "|" + u->path : "invalid";
}

TEST(Url, Parse) {
  const std::pair<const char *, const char *> cases[] = {
      {"http://example.com", "http|example.com|80|/"},
      {"HTTPS://Example.COM/A?b=C#frag", "https|example.com|443|/A?b=C"},
      {"http://h:8080/x", "http|h|8080|/x"},
      {"http://h:/x", "http|h|80|/x"},
      {"http://h?q=/", "http|h|80|/?q=/"},
      {"http://h#x", "http|h|80|/"},
      {"http://[::1]:81/x", "http|::1|81|/x"},
      {"http://[2001:DB8::1]", "http|2001:db8::1|80|/"},
      {"http://h/\xed\x95\x9c", "http|h|80|/%ED%95%9C"},
      {"http://h/a:b@c", "http|h|80|/a:b@c"},
      {"http://h/a/../b/./c?/../d", "http|h|80|/b/c?/../d"},
      {"http://h/../..", "http|h|80|/"},
  };
  for (const auto &[in, out] : cases) EXPECT_EQ(parts(ParsedUrl::parse(in)), out) << in;
  for (const char *bad :
       {"", "h", "/x", "ftp://h/", "http:/h", "http://", "http:///x", "http://:80/", "http://h:0/", "http://h:65536/", "http://h:8x/",
        "http://h:-1/", "http://h:80:80/", "http://u@h/", "http://u:p@h/", "http://h /", "http://h/a b", "http://h/\r\nX: y",
        "http://h\r\n/", "http://h/\x7f", "http://[::1/", "http://[::g]/", "http://[::1]x/", "http://[]/", "http://[::1%en0]/", "http://[::1%\r\nX-Admin: 1]/", "http://[::1%25lo0]/", "http://h\\x/", "http://\xed\x95\x9c/"})
    EXPECT_EQ(parts(ParsedUrl::parse(bad)), "invalid") << bad;
  EXPECT_FALSE(ParsedUrl::parse(std::string_view("http://h/\0x", 11)));
  EXPECT_FALSE(ParsedUrl::parse(std::string_view("http://h\0x/", 11)));
}

TEST(Url, Resolve) { // RFC 3986 §5.4, as far as it concerns http
  const auto base = *ParsedUrl::parse("http://a:81/b/c/d;p?q");
  const std::pair<const char *, const char *> cases[] = {
      {"g", "/b/c/g"},          {"./g", "/b/c/g"},       {"g/", "/b/c/g/"},       {"/g", "/g"},
      {"?y", "/b/c/d;p?y"},     {"g?y", "/b/c/g?y"},     {"#s", "/b/c/d;p?q"},    {"g#s", "/b/c/g"},
      {";x", "/b/c/;x"},        {"", "/b/c/d;p?q"},      {".", "/b/c/"},          {"./", "/b/c/"},
      {"..", "/b/"},            {"../", "/b/"},          {"../g", "/b/g"},        {"../..", "/"},
      {"../../g", "/g"},        {"../../../g", "/g"},    {"/./g", "/g"},          {"/../g", "/g"},
      {"g.", "/b/c/g."},        {"..g", "/b/c/..g"},     {"./../g", "/b/g"},      {"g/./h", "/b/c/g/h"},
      {"g/../h", "/b/c/h"},     {"g?y/./x", "/b/c/g?y/./x"}, {"g?y/../x", "/b/c/g?y/../x"}, {"x?u=http://z/", "/b/c/x?u=http://z/"},
  };
  for (const auto &[ref, path] : cases) EXPECT_EQ(parts(base.resolve(ref)), std::string("http|a|81|") + path) << ref;
  EXPECT_EQ(parts(base.resolve("//g/x")), "http|g|80|/x");
  EXPECT_EQ(parts(base.resolve("https://g")), "https|g|443|/");
  EXPECT_FALSE(base.resolve("mailto:x"));
  EXPECT_FALSE(base.resolve("javascript:x"));
  EXPECT_FALSE(base.resolve("/a\r\nb"));
  using namespace std::string_view_literals;
  EXPECT_FALSE(ParsedUrl::parse("http://[::1\0x]/"sv)); // not only up to the zero
  EXPECT_FALSE(ParsedUrl::parse("http://h\0x/"sv));
  EXPECT_EQ(ParsedUrl::parse("http://[::1]:9/")->authority(), "[::1]:9");
  EXPECT_EQ(ParsedUrl::parse("https://h/")->authority(), "h");
  std::string host = "Host: ";
  ParsedUrl::parse("http://[::1]:9/")->append_authority(host);
  EXPECT_EQ(host, "Host: [::1]:9");
  EXPECT_EQ(ParsedUrl::parse("http://h/\xc3\xa4/x")->path, "/%C3%A4/x");
  EXPECT_EQ(ParsedUrl::parse("http://h/\xc3\xa4/../x?/../\xc3")->path, "/x?/../%C3");
  EXPECT_EQ(parts(ParsedUrl::parse("http://[::1]/a/b")->resolve("c")), "http|::1|80|/a/c");
}

// ── The parser ───────────────────────────────────────────────────────────────

struct Parsed {
  FetchResponse r;
  std::error_code error;
  bool complete = false;
  bool reusable = false;
  bool operator==(const Parsed &o) const {
    return error == o.error && complete == o.complete && reusable == o.reusable &&
           (error || (r.status() == o.r.status() && r.body() == o.r.body() && r.headers() == o.r.headers()));
  }
};

Parsed parse_split(std::string_view all, const std::function<size_t()> &step, bool eof = false, bool head = false, size_t max = 1000) {
  Parsed p;
  ResponseParser x(p.r, head, max);
  while (!all.empty() && !p.error) {
    const size_t n = std::min(all.size(), step());
    p.error = x.feed(std::string(all.substr(0, n))); // a copy: it must not keep views
    all.remove_prefix(n);
  }
  if (eof && !p.error) p.error = x.end();
  p.complete = x.complete();
  p.reusable = x.reusable();
  return p;
}
Parsed parse(std::string_view all, bool eof = false, bool head = false) {
  return parse_split(all, [] { return size_t{100'000}; }, eof, head);
}

TEST(ResponseParser, Bodies) {
  auto p = parse("HTTP/1.1 200 OK\r\nContent-Length: 5\r\nX-A:  b c \r\n\r\nhello");
  EXPECT_TRUE(p.complete && p.reusable && p.r.ok());
  EXPECT_EQ(p.r.body(), "hello");
  EXPECT_EQ(p.r.header("x-a"), "b c");
  EXPECT_EQ(p.r.header("none"), "");
  p = parse("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n5;a=b\r\n0\r\n\r\n\r\nA\r\n0123456789\r\n0\r\nT: x\r\n\r\n");
  EXPECT_TRUE(p.complete && p.reusable);
  EXPECT_EQ(p.r.body(), "0\r\n\r\n0123456789") << "the end of the chunks also occurs in the body";
  p = parse("HTTP/1.1 200 OK\r\n\r\nall of it", true);
  EXPECT_TRUE(p.complete && !p.reusable);
  EXPECT_EQ(p.r.body(), "all of it");
  EXPECT_FALSE(parse("HTTP/1.1 200 OK\r\n\r\nmore?").complete);
  EXPECT_EQ(parse("HTTP/1.1 200 OK\r\nA: b\r\n").r.body(), "") << "the header is not complete";
  EXPECT_EQ(parse("HTTP/1.1 100 Continue\r\n\r\nHTTP/1.1 200").r.body(), "");
  EXPECT_EQ(parse_split("HTTP/1.1 100 Continue\r\n\r\n", [] { return size_t{7}; }).r.body(), "");
  p = parse("HTTP/1.1 100 Continue\r\n\r\nHTTP/1.1 103 Early Hints\r\nLink: x\r\n\r\nHTTP/1.1 204 No Content\r\n\r\n");
  EXPECT_TRUE(p.complete && p.reusable);
  EXPECT_EQ(p.r.status(), 204);
  EXPECT_EQ(p.r.header("Link"), "");
  EXPECT_TRUE(parse("HTTP/1.1 304 Not Modified\r\nContent-Length: 5\r\n\r\n").complete);
  EXPECT_TRUE(parse("HTTP/1.1 200 OK\r\nContent-Length: 5\r\n\r\n", false, true).complete);
  EXPECT_TRUE(parse("HTTP/1.1 200\r\nContent-Length: 0\r\n\r\n").reusable) << "without a text";
  p = parse("HTTP/1.1 200 OK\r\nSet-Cookie: a=1\r\nset-cookie: b=2\r\nContent-Length: 0\r\n\r\n");
  EXPECT_EQ(p.r.headers().size(), 3U);
  EXPECT_EQ(p.r.header("Set-Cookie"), "a=1");
  EXPECT_EQ(std::move(p.r).take_body(), "");
}

TEST(FetchResponse, ManyFieldsMovesAndCopies) { // more fields than have a fixed place
  std::string text = "HTTP/1.1 200 OK\r\nContent-Length: 4\r\n";
  for (int i = 0; i < 40; ++i) text += "X-" + std::to_string(i) + ": " + std::to_string(i * i) + "\r\n";
  const auto check = [](const FetchResponse &r) {
    EXPECT_EQ(r.headers().size(), 41U);
    for (int i = 0; i < 40; ++i) EXPECT_EQ(r.header("x-" + std::to_string(i)), std::to_string(i * i));
    EXPECT_EQ(r.body(), "body");
  };
  const auto check_empty = [](const FetchResponse &r) {
    EXPECT_TRUE(r.body().empty() && r.headers().empty() && r.header("x-1").empty());
  };
  FetchResponse a = parse(text + "\r\nbody").r;
  check(a);
  const FetchResponse copy = a;
  check(copy);
  FetchResponse b = std::move(a);
  check(b);
  check_empty(a); // NOLINT(bugprone-use-after-move): it has to be harmless
  a = std::move(b);
  check(a);
  check_empty(b); // NOLINT(bugprone-use-after-move)
  EXPECT_EQ(std::move(a).take_body(), "body");
  check_empty(a); // NOLINT(bugprone-use-after-move)
  check(copy);
  check_empty(FetchResponse{});
}

TEST(ResponseParser, Reuse) {
  EXPECT_FALSE(parse("HTTP/1.1 200 OK\r\nConnection: foo, Close\r\nContent-Length: 0\r\n\r\n").reusable);
  EXPECT_FALSE(parse("HTTP/1.0 200 OK\r\nContent-Length: 0\r\n\r\n").reusable);
  EXPECT_TRUE(parse("HTTP/1.0 200 OK\r\nConnection: Keep-Alive\r\nContent-Length: 0\r\n\r\n").reusable);
  const auto p = parse("HTTP/1.1 200 OK\r\nContent-Length: 1\r\n\r\nabc");
  EXPECT_TRUE(p.complete && !p.error);
  EXPECT_FALSE(p.reusable) << "something else came with it";
}

TEST(ResponseParser, Errors) {
  for (const char *bad : {
           "HTTP/2 200 OK\r\n\r\n", "HTTQ", "SSH-2.0-x\r\n", "HTTP/1.1 20 OK\r\n\r\n", "HTTP/1.1 2000\r\n\r\n", "HTTP/1.1  200 OK\r\n\r\n",
           "HTTP/1.1 099 x\r\n\r\n", "HTTP/1.1 101 Switching\r\n\r\n", "HTTP/1.1 200 OK\nA: b\r\n\r\n",
           "HTTP/1.1 200 OK\r\nA: b\nC: d\r\n\r\n", "HTTP/1.1 200 OK\r\nA : b\r\n\r\n", "HTTP/1.1 200 OK\r\n: b\r\n\r\n",
           "HTTP/1.1 200 OK\r\nA: b\r\n c\r\n\r\n", "HTTP/1.1 200 OK\r\nno colon\r\n\r\n", "HTTP/1.1 200 OK\r\nA: \x01\r\n\r\n",
           "HTTP/1.1 200 OK\r\nContent-Length: 1\r\nContent-Length: 2\r\n\r\n", "HTTP/1.1 200 OK\r\nContent-Length: +1\r\n\r\n",
           "HTTP/1.1 200 OK\r\nContent-Length:\r\n\r\n", "HTTP/1.1 200 OK\r\nContent-Length: 1x\r\n\r\n",
           "HTTP/1.1 200 OK\r\nTransfer-Encoding: gzip, chunked\r\n\r\n",
           "HTTP/1.1 200 OK\r\nContent-Length: 1\r\nTransfer-Encoding: chunked\r\n\r\n",
           "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\nx\r\n", "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n\r\n",
           "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n1\r\nab\r\n", "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n1\nab",
           "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n1 2\r\nab"})
    EXPECT_EQ(parse(bad).error, std::errc::protocol_error) << bad;
  for (const std::string &large :
       {std::string("HTTP/1.1 200 OK\r\nContent-Length: 1001\r\n\r\n"), std::string("HTTP/1.1 200 OK\r\nContent-Length: 99999999999999999999999\r\n\r\n"),
        std::string("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\nffffffffffffffffffffff1\r\n"),
        std::string("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n3e8\r\n") + std::string(1000, 'x') + "\r\n1\r\n",
        "HTTP/1.1 200 OK\r\n\r\n" + std::string(1001, 'x'), "HTTP/1.1 200 OK\r\nA: " + std::string(70'000, 'x')})
    EXPECT_EQ(parse(large).error, std::errc::message_size) << large.substr(0, 80);
  EXPECT_FALSE(parse("HTTP/1.1 200 OK\r\n\r\n" + std::string(1000, 'x'), true).error);
  std::string hints;
  for (int i = 0; i < 5000; ++i) hints += "HTTP/1.1 100 Continue\r\n\r\n";
  EXPECT_EQ(parse(hints).error, std::errc::message_size) << "it must not go on for ever";
  for (const char *cut : {"", "HTTP/1.1 200", "HTTP/1.1 200 OK\r\nContent-Length: 5\r\n\r\nhell",
                          "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n5\r\nhello\r\n",
                          "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n5\r\nhello\r\n0\r\n"})
    EXPECT_EQ(parse(cut, true).error, std::errc::connection_reset) << cut;
}

TEST(ResponseParser, AnySplit) {
  std::mt19937 rng(7);
  for (const std::string_view m :
       {"HTTP/1.1 100 Continue\r\n\r\nHTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\nA: b\r\n\r\n5;a=b\r\nhello\r\nA\r\n0123456789\r\n0\r\nT: x\r\n\r\n",
        "HTTP/1.1 200 OK\r\nContent-Length: 11\r\nA: b\r\nCc: dd\r\n\r\nhello world", "HTTP/1.0 200 OK\r\nA: b\r\n\r\nhello world",
        "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n5\r\nhellox\r\n"}) {
    const Parsed whole = parse(m, true);
    EXPECT_TRUE(parse_split(m, [] { return size_t{1}; }, true) == whole) << m;
    for (int i = 0; i < 200; ++i) EXPECT_TRUE(parse_split(m, [&] { return size_t{1} + rng() % 30; }, true) == whole) << m;
  }
}

// ── Requests ─────────────────────────────────────────────────────────────────

class Fetch : public testing::TestWithParam<NamedReactor> {
protected:
  std::unique_ptr<Reactor> reactor = make_reactor(GetParam().second);
  void SetUp() override { Reactor::set_current(reactor.get()); }
  void TearDown() override {
    reactor.reset();
    Reactor::set_current(nullptr);
  }
  void run(Task<void> t) {
    t.resume();
    const auto end = std::chrono::steady_clock::now() + 20s;
    while (!t.await_ready() && std::chrono::steady_clock::now() < end) (void)reactor->poll(10);
    EXPECT_TRUE(t.await_ready()) << "it hangs";
  }
};

/// Gives a prepared answer to each request, whatever it is. An empty answer: close without one.
struct Script {
  std::vector<std::string> answers;
  std::vector<std::string> requests = {};
  int connections = 0;
  bool close_after_each = false;
  std::unique_ptr<TcpListener> listener = {};
  uint16_t port = 0;
  std::vector<Task<void>> tasks = {};

  explicit Script(std::vector<std::string> a) : answers(std::move(a)) {
    auto l = TcpListener::bind(*SocketAddr::from_ipv4("127.0.0.1", quiet_port()));
    EXPECT_TRUE(l);
    listener = std::make_unique<TcpListener>(std::move(*l));
    sockaddr_in in{};
    socklen_t n = sizeof(in);
    ::getsockname(listener->fd(), reinterpret_cast<sockaddr *>(&in), &n);
    port = ntohs(in.sin_port);
    tasks.push_back(accept(this));
    tasks.back().resume();
  }
  [[nodiscard]] std::string url(std::string_view path = "/") const {
    return "http://127.0.0.1:" + std::to_string(port) + std::string(path);
  }

  static Task<void> accept(Script *s) {
    while (true) {
      auto c = co_await s->listener->accept();
      if (!c) co_return;
      ++s->connections;
      Task<void> t = serve(s, std::move(*c));
      t.resume();
      s->tasks.push_back(std::move(t));
    }
  }
  static Task<void> serve(Script *s, TcpStream stream) {
    TcpStream c = std::move(stream); // closed at co_return; a parameter lives as long as the task
    std::string in;
    std::array<std::byte, 4096> buffer{};
    while (true) {
      size_t size = 0;
      while (true) { // one request
        const size_t head = in.find("\r\n\r\n");
        if (head != std::string::npos) {
          const size_t at = in.find("Content-Length: ");
          size = head + 4 + (at < head ? std::stoul(in.substr(at + 16)) : 0);
          if (in.size() >= size) break;
        }
        const auto n = co_await c.read(buffer);
        if (!n || *n == 0) co_return;
        in.append(reinterpret_cast<const char *>(buffer.data()), *n);
      }
      s->requests.push_back(in.substr(0, size));
      in.erase(0, size);
      if (s->requests.size() > s->answers.size()) co_return;
      const std::string answer = s->answers[s->requests.size() - 1];
      if (answer.empty()) co_return;
      if (answer == "wait") co_await sleep(60'000);
      (void)co_await c.write_all(std::as_bytes(std::span(answer)));
      if (s->close_after_each) co_return;
    }
  }
};

std::string ok(std::string_view body) { return "HTTP/1.1 200 OK\r\nContent-Length: " + std::to_string(body.size()) + "\r\n\r\n" + std::string(body); }
std::string moved(int status, std::string_view to) {
  return "HTTP/1.1 " + std::to_string(status) + " Moved\r\nLocation: " + std::string(to) + "\r\nContent-Length: 0\r\n\r\n";
}

TEST_P(Fetch, WhatIsSent) {
  run([]() -> Task<void> {
    Script s({ok("a"), ok("b"), ok("c"), ok("d")});
    auto r = co_await fetch(s.url("/x?y=1")).header("Accept", "text/plain").header("accept", " */* ").send();
    CO_ASSERT(r);
    EXPECT_EQ(r->body(), "a");
    const std::string host = "127.0.0.1:" + std::to_string(s.port);
    EXPECT_EQ(s.requests[0], "GET /x?y=1 HTTP/1.1\r\nAccept: */*\r\nHost: " + host + "\r\nConnection: close\r\n\r\n");
    CO_ASSERT(co_await fetch(s.url()).post().body("12345").header("Host", "other").send());
    EXPECT_EQ(s.requests[1], "POST / HTTP/1.1\r\nHost: other\r\nContent-Length: 5\r\nConnection: close\r\n\r\n12345");
    CO_ASSERT(co_await fetch(s.url()).put().send());
    EXPECT_NE(s.requests[2].find("Content-Length: 0\r\n"), std::string::npos);
    r = co_await fetch(s.url()).head().send(); // the scripted server sends a body all the same
    CO_ASSERT(r);
    EXPECT_EQ(r->header("content-length"), "1");
    EXPECT_EQ(r->body(), "");
  }());
}

TEST_P(Fetch, NothingCanBeSmuggledIn) {
  run([]() -> Task<void> {
    Script s({});
    for (const auto &[name, value] : std::initializer_list<std::pair<std::string_view, std::string_view>>{
             {"X", "a\r\nEvil: 1"}, {"X\r\nEvil", "1"}, {"X:", "1"}, {"", "1"}, {"X", std::string_view("a\0b", 3)}, {"content-length", "7"},
             {"Transfer-Encoding", "chunked"}, {"Connection", "upgrade"}})
      EXPECT_EQ((co_await fetch(s.url()).header(name, value).send()).error(), std::errc::invalid_argument) << name;
    EXPECT_EQ((co_await fetch(s.url("/a\r\nEvil: 1")).send()).error(), std::errc::invalid_argument);
    EXPECT_EQ((co_await fetch(s.url()).method(Method::Unknown).send()).error(), std::errc::invalid_argument);
    EXPECT_EQ((co_await fetch("https://127.0.0.1/").send()).error(), std::errc::protocol_not_supported);
    EXPECT_EQ(s.connections, 0);
  }());
}

/// In place of TLS: the bytes as they are, over a connection that it owns.
struct Disguise final : PlainTransport {
  explicit Disguise(TcpStream s) : PlainTransport(s.fd()), stream(std::move(s)) {}
  Step<Result<void>> close() override {
    stream = TcpStream{-1};
    return Result<void>{};
  }
  void leave_reactor() noexcept override { stream.leave_reactor(); }
  TcpStream stream;
};

TEST_P(Fetch, HttpsOverWhateverIsGiven) {
  run([]() -> Task<void> {
    Script s({ok("a"), ok(std::string(100'000, 'b')), "", ok("c"), moved(302, "https://127.0.0.1:" + std::to_string(1) + "/x")});
    std::string asked;
    int connected = 0;
    FetchClient client;
    client.set_tls([&](std::string host, uint16_t port) -> Task<Result<std::unique_ptr<ITransport>>> {
      asked = host + ':' + std::to_string(port);
      if (port != 443) co_return std::unexpected(std::make_error_code(std::errc::permission_denied));
      ++connected;
      auto to = co_await TcpStream::connect(*SocketAddr::from_ipv4("127.0.0.1", s.port));
      if (!to) co_return std::unexpected(to.error());
      co_return std::make_unique<Disguise>(std::move(*to));
    });
    const auto a = co_await client.request("https://api.example/x").send();
    CO_ASSERT(a);
    EXPECT_EQ(a->body(), "a");
    EXPECT_EQ(asked, "api.example:443");
    EXPECT_NE(s.requests[0].find("Host: api.example\r\n"), std::string::npos);
    const auto b = co_await client.request("https://api.example/y").send();
    CO_ASSERT(b);
    EXPECT_EQ(b->body().size(), 100'000U);
    EXPECT_EQ(connected, 1) << "the connection is kept";
    // The server closes it instead of answering: once more, with a new one.
    const auto c = co_await client.request("https://api.example/z").send();
    CO_ASSERT(c);
    EXPECT_EQ(c->body(), "c");
    EXPECT_EQ(connected, 2);
    // Why there is no connection comes from the function, also behind a redirect.
    EXPECT_EQ((co_await client.request("https://api.example/r").send()).error(), std::errc::permission_denied);
    EXPECT_EQ(asked, "127.0.0.1:1");
  }());
}

TEST_P(Fetch, NotFromHttpsToHttp) {
  run([]() -> Task<void> {
    Script open({ok("read by all")});
    Script s({moved(307, open.url("/"))});
    FetchClient client;
    client.set_tls([&s](std::string, uint16_t) -> Task<Result<std::unique_ptr<ITransport>>> {
      auto to = co_await TcpStream::connect(*SocketAddr::from_ipv4("127.0.0.1", s.port));
      if (!to) co_return std::unexpected(to.error());
      co_return std::make_unique<Disguise>(std::move(*to));
    });
    auto r = co_await client.request("https://api.example/x").post().body("the password").send();
    CO_ASSERT(r);
    EXPECT_EQ(r->status(), 307);
    EXPECT_TRUE(open.requests.empty());
  }());
}

TEST_P(Fetch, Redirects) {
  run([]() -> Task<void> {
    Script other({ok("there"), ok("there")});
    Script s({moved(302, "next?x"), moved(307, "/a/../b"), moved(303, "c"), ok("end"), moved(301, other.url("/o")), moved(302, "/1"),
              moved(302, "/2"), moved(302, "https://127.0.0.1/"), moved(302, "http://u@h/"), "HTTP/1.1 302 Found\r\nContent-Length: 0\r\n\r\n"});
    auto r = co_await fetch(s.url("/dir/start")).put().body("abc").header("Content-Type", "x").header("Authorization", "secret").send();
    CO_ASSERT(r);
    EXPECT_EQ(r->body(), "end");
    EXPECT_TRUE(s.requests[1].starts_with("PUT /dir/next?x "));
    EXPECT_TRUE(s.requests[2].starts_with("PUT /b "));
    EXPECT_TRUE(s.requests[2].ends_with("\r\n\r\nabc"));
    EXPECT_TRUE(s.requests[3].starts_with("GET /c "));
    EXPECT_EQ(s.requests[3].find("Content-"), std::string::npos);
    EXPECT_NE(s.requests[3].find("Authorization: secret"), std::string::npos);

    r = co_await fetch(s.url()).post().body("abc").header("Authorization", "secret").header("Cookie", "a").header("X", "y").send();
    CO_ASSERT(r);
    EXPECT_EQ(r->body(), "there");
    EXPECT_TRUE(other.requests[0].starts_with("GET /o "));
    EXPECT_EQ(other.requests[0].find("secret"), std::string::npos) << "not for that host";
    EXPECT_EQ(other.requests[0].find("Cookie"), std::string::npos);
    EXPECT_NE(other.requests[0].find("X: y"), std::string::npos);

    r = co_await fetch(s.url()).max_redirects(1).send();
    CO_ASSERT(r);
    EXPECT_EQ(r->status(), 302);
    EXPECT_EQ(r->header("location"), "/2");
    EXPECT_EQ((co_await fetch(s.url()).send()).error(), std::errc::protocol_not_supported);
    EXPECT_EQ((co_await fetch(s.url()).send()).error(), std::errc::protocol_error);
    r = co_await fetch(s.url()).send();
    CO_ASSERT(r);
    EXPECT_EQ(r->status(), 302) << "it does not say where to";
  }());
}

TEST_P(Fetch, KeepsConnections) {
  run([]() -> Task<void> {
    Script s({ok("1"), ok("2"), "HTTP/1.1 200 OK\r\nConnection: close\r\nContent-Length: 1\r\n\r\n3", ok("4"), ok("5"), ok("6")});
    FetchClient client;
    for (int i = 1; i <= 4; ++i) {
      auto r = co_await client.request(s.url()).send();
      CO_ASSERT(r);
      EXPECT_EQ(r->body(), std::to_string(i));
      EXPECT_EQ(client.idle_count(), i == 3 ? 0U : 1U);
    }
    EXPECT_EQ(s.connections, 2);
    EXPECT_EQ(s.requests[0].find("Connection"), std::string::npos);
    client.set_idle_timeout(1ms);
    co_await sleep(5);
    CO_ASSERT(co_await client.request(s.url()).send());
    EXPECT_EQ(s.connections, 3) << "that one was too old";
    client.clear_pool();
    EXPECT_EQ(client.idle_count(), 0U);
    client.set_max_idle_per_host(0);
    CO_ASSERT(co_await client.request(s.url()).send());
    EXPECT_EQ(client.idle_count(), 0U);
  }());
}

TEST_P(Fetch, MethodsAndSettingsOfAClient) {
  run([]() -> Task<void> {
    Script s({ok("1"), ok("2"), ok("3"), ok("4"), "HTTP/1.1 302 Found\r\nLocation: /x\r\nContent-Length: 0\r\n\r\n"});
    FetchClient client;
    const auto url = s.url();
    CO_ASSERT(co_await client.request(url).put().body("x").get().send());
    CO_ASSERT(co_await client.request(url).put().body("x").send());
    CO_ASSERT(co_await client.request(url).del().send());
    CO_ASSERT(co_await client.request(url).patch().body("y").send());
    EXPECT_TRUE(s.requests[0].starts_with("GET /"));
    EXPECT_TRUE(s.requests[1].starts_with("PUT /"));
    EXPECT_TRUE(s.requests[2].starts_with("DELETE /"));
    EXPECT_TRUE(s.requests[3].starts_with("PATCH /"));
    client.set_max_redirects(0);
    const auto r = co_await client.request(url).send();
    EXPECT_TRUE(r ? r->status() == 302 : r.error() != std::error_code{}) << "not followed";
    client.set_idle_timeout(1ms);
    co_await sleep(1100); // it looks for old ones once a second
    EXPECT_LE(client.idle_count(), 1U);
  }());
}

TEST_P(Fetch, AClientHasATimeLimit) {
  run([]() -> Task<void> {
    const auto silent = TcpListener::bind(*SocketAddr::from_ipv4("127.0.0.1", 0));
    CO_ASSERT(silent);
    FetchClient client;
    client.set_timeout(30ms);
    const auto url = "http://127.0.0.1:" + std::to_string(silent->local_address()->port());
    EXPECT_EQ((co_await client.request(url).send()).error(), std::errc::timed_out);
  }());
}

TEST_P(Fetch, ConnectionsThatWereClosed) {
  run([]() -> Task<void> {
    Script s({ok("1"), ok("2"), "", ok("3"), "", "", ok("x")});
    FetchClient client;
    s.close_after_each = true;
    CO_ASSERT(co_await client.request(s.url()).send());
    co_await sleep(5);
    s.close_after_each = false;
    CO_ASSERT(co_await client.request(s.url()).post().send()); // seen before it is used
    EXPECT_EQ(s.requests.size(), 2U);
    // This one closes when it gets the request, which is as if it had done so on the way.
    auto r = co_await client.request(s.url()).send();
    CO_ASSERT(r);
    EXPECT_EQ(r->body(), "3");
    EXPECT_EQ(s.requests.size(), 4U);
    EXPECT_FALSE(co_await client.request(s.url()).post().send()) << "may have been executed";
    EXPECT_EQ(s.requests.size(), 5U);
    EXPECT_EQ((co_await client.request(s.url()).send()).error(), std::errc::connection_reset) << "a new one: no second attempt";
    EXPECT_EQ(s.requests.size(), 6U);
  }());
}

TEST_P(Fetch, GivesUp) {
  run([]() -> Task<void> {
    Script s({"wait", "wait", "wait", "HTTP/1.1 200 OK\r\nContent-Length: 10\r\n\r\nshort", ok("y")});
    // Long enough for the requests to arrive on a machine that has much else to do.
    FetchClient client({.timeout = 200ms});
    auto t0 = std::chrono::steady_clock::now();
    EXPECT_EQ((co_await client.request(s.url()).send()).error(), std::errc::timed_out);
    EXPECT_LT(std::chrono::steady_clock::now() - t0, 5s);
    EXPECT_EQ((co_await fetch(s.url()).timeout(150ms).send()).error(), std::errc::timed_out);

    std::stop_source stop;
    std::atomic<bool> has_arrived{false};
    std::jthread other([&] {
      has_arrived.wait(false);
      stop.request_stop();
    });
    const auto watch = [](Script &script, std::atomic<bool> &arrived) -> Task<void> {
      while (script.requests.size() < 3) co_await sleep(1);
      arrived = true;
      arrived.notify_all();
    }(s, has_arrived);
    (void)watch.resume();
    EXPECT_EQ((co_await fetch(s.url()).timeout(0ms).send(stop.get_token())).error(), std::errc::operation_canceled);
    EXPECT_EQ((co_await fetch(s.url()).send(stop.get_token())).error(), std::errc::operation_canceled);
    EXPECT_EQ(s.requests.size(), 3U) << "stopped before it began";
    s.close_after_each = true;
    EXPECT_EQ((co_await fetch(s.url()).send()).error(), std::errc::connection_reset);

    const std::string nobody = s.url();
    ::shutdown(s.listener->fd(), SHUT_RDWR);
    s.tasks.clear();
    s.listener.reset();
    EXPECT_EQ((co_await fetch(nobody).send()).error(), std::errc::connection_refused);
    // The client goes away first.
    auto gone = std::make_unique<FetchClient>();
    auto pending = gone->request(nobody).send();
    gone.reset();
    EXPECT_FALSE(co_await pending);
  }());
}

TEST_P(Fetch, FromAnApp) {
  App app(2, GetParam().second);
  const std::string large(3'000'000, 'z');
  app.set_max_body_size(4'000'000);
  app.get("/large", [&](const Request &, Response &r) { r.body(large); });
  app.post("/echo", [](const Request &q, Response &r) { r.body(std::string(q.body())); });
  app.post("/late", AsyncHandler([](const Request &q, Response &r) -> Task<void> {
    co_await sleep(100); // so that all requests are under way at the same time
    r.body(q.body());
  }));
  std::jthread server([&] { EXPECT_TRUE(app.listen(0)); });
  while (app.port() == 0) std::this_thread::sleep_for(1ms);
  run([](std::string base, const std::string *big) -> Task<void> {
    FetchClient client;
    auto r = co_await client.request(base + "/large").send();
    CO_ASSERT(r);
    EXPECT_TRUE(r->body() == *big);
    EXPECT_EQ((co_await client.request(base + "/large").max_body(1000).send()).error(), std::errc::message_size);
    r = co_await client.request(base + "/echo").post().body(*big).send();
    CO_ASSERT(r);
    EXPECT_TRUE(r->body() == *big);
    std::vector<Task<Result<FetchResponse>>> many;
    for (int i = 0; i < 50; ++i) {
      many.push_back(client.request(base + "/late").post().body("n" + std::to_string(i)).send());
      many.back().resume();
    }
    for (int i = 0; i < 50; ++i) {
      auto one = co_await many[static_cast<size_t>(i)];
      CO_ASSERT(one);
      EXPECT_EQ(one->body(), "n" + std::to_string(i));
    }
    EXPECT_EQ(client.idle_count(), 8U);
    r = co_await fetch("http://localhost:" + base.substr(base.rfind(':') + 1) + "/nothing").send();
    CO_ASSERT(r); // by name; the server has only IPv4, the name maybe IPv6, too
    EXPECT_EQ(r->status(), 404);
  }("http://127.0.0.1:" + std::to_string(app.port()), &large));
  app.stop();
}

TEST_P(Fetch, Names) {
  run([]() -> Task<void> {
    auto a = co_await DnsResolver::resolve("localhost", 7);
    CO_ASSERT(a);
    EXPECT_EQ(a->port(), 7);
    auto all = co_await DnsResolver::resolve_all("::1", 7);
    CO_ASSERT(all);
    EXPECT_EQ(all->size(), 1U);
    EXPECT_EQ((co_await DnsResolver::resolve("", 7)).error(), std::errc::invalid_argument);
    EXPECT_EQ((co_await DnsResolver::resolve(std::string("a\0b", 3), 7)).error(), std::errc::invalid_argument);
    const auto none = co_await with_timeout(DnsResolver::resolve("no-such-host.invalid", 7), 5s);
    EXPECT_FALSE(none);
    std::vector<Task<Result<SocketAddr>>> many; // more than there are threads
    for (int i = 0; i < 100; ++i) {
      many.push_back(DnsResolver::resolve("127.1", static_cast<uint16_t>(i + 1))); // only the system knows that
      many.back().resume();
    }
    for (int i = 0; i < 100; ++i) {
      if (i % 3 == 0) continue; // destroyed while it waits
      const auto r = co_await many[static_cast<size_t>(i)];
      EXPECT_TRUE(r && r->port() == i + 1);
    }
  }());
}

TEST_P(Fetch, NamesOfThisMachineAndNamesThatAreKept) {
  run([]() -> Task<void> {
    for (const auto *name : {"localhost", "LocalHost.", "a.b.localhost"}) {
      auto step = DnsResolver::resolve_all(name, 7);
      EXPECT_TRUE(step.await_ready()) << name;
      const auto all = co_await step;
      CO_ASSERT(all);
      EXPECT_EQ(all->size(), 2U);
      EXPECT_EQ(all->front().family(), SocketAddr::Family::IPv4);
      EXPECT_EQ(all->back().family(), SocketAddr::Family::IPv6);
      EXPECT_EQ(all->back().port(), 7);
    }
    EXPECT_FALSE(DnsResolver::resolve_all("notlocalhost", 7).await_ready());
    EXPECT_FALSE(DnsResolver::resolve_all("localhost.com", 7).await_ready());

    const auto is_kept = [](uint16_t port) -> Task<bool> {
      auto step = DnsResolver::resolve("127.1", port);
      const bool kept = step.await_ready();
      const auto a = co_await step;
      EXPECT_TRUE(a && a->port() == port && a->family() == SocketAddr::Family::IPv4);
      co_return kept;
    };
    EXPECT_FALSE(co_await is_kept(1));
    EXPECT_FALSE(co_await is_kept(2)) << "only if one asks for it";
    DnsResolver::keep_for(1h);
    EXPECT_FALSE(co_await is_kept(3));
    EXPECT_TRUE(co_await is_kept(4));
    EXPECT_TRUE(co_await is_kept(5)) << "for all ports";
    (void)co_await DnsResolver::resolve("no-such-host.invalid", 1);
    EXPECT_FALSE(DnsResolver::resolve("no-such-host.invalid", 1).await_ready()) << "failures are not kept";
    DnsResolver::keep_for(20ms);
    EXPECT_FALSE(co_await is_kept(6));
    co_await sleep(30);
    EXPECT_FALSE(co_await is_kept(7)) << "too old";
    DnsResolver::keep_for(std::chrono::nanoseconds::max());
    EXPECT_FALSE(co_await is_kept(8));
    EXPECT_TRUE(co_await is_kept(9));
    DnsResolver::keep_for(0s);
    EXPECT_FALSE(co_await is_kept(10));
  }());
}

TEST_P(Fetch, ConnectsToWhicheverAddressAnswers) {
  run([]() -> Task<void> {
    for (const bool six : {false, true}) {
      const auto listener = TcpListener::bind(six ? *SocketAddr::from_ipv6("::1", quiet_port()) : *SocketAddr::from_ipv4("127.0.0.1", quiet_port()));
      if (!listener) continue; // no IPv6 here
      sockaddr_storage in{};
      socklen_t n = sizeof(in);
      ::getsockname(listener->fd(), reinterpret_cast<sockaddr *>(&in), &n);
      const uint16_t port = SocketAddr::from_sockaddr(in).port();
      for (const auto *name : {"localhost", six ? "::1" : "127.0.0.1"}) {
        const auto s = co_await connect_tcp(name, port);
        EXPECT_TRUE(s.has_value()) << name << (six ? ", IPv6" : ", IPv4");
      }
      EXPECT_EQ((co_await connect_tcp(six ? "127.0.0.1" : "::1", port)).has_value(), false);
    }
    const uint16_t port = quiet_port(); // nobody there
    for (const auto *name : {"localhost", "127.0.0.1", "127.1"})
      EXPECT_EQ((co_await connect_tcp(name, port)).error(), std::errc::connection_refused) << name;
    // One that does not answer. (Or the network says at once that there is no way.)
    const auto start = std::chrono::steady_clock::now();
    EXPECT_FALSE(co_await with_timeout(connect_tcp("192.0.2.1", 9), 30ms));
    EXPECT_LT(std::chrono::steady_clock::now() - start, 5s);
  }());
}

namespace {
std::error_code error_of(const Result<TcpStream> &r) { return r ? std::error_code{} : r.error(); }
Task<Result<TcpStream>> connect_any(std::vector<SocketAddr> all, std::chrono::milliseconds patience) {
  auto first = TcpStream::connect(all.front());
  return qbuem::detail::ConnectRace::run(std::move(all), std::move(first), patience);
}
} // namespace

TEST_P(Fetch, OneAddressThatIsSilentDoesNotHoldUpTheOthers) {
  run([]() -> Task<void> {
    const Silent silent;
    const auto listener = TcpListener::bind(*SocketAddr::from_ipv4("127.0.0.1", 0));
    CO_ASSERT(listener);
    const SocketAddr good = *listener->local_address();
    const SocketAddr nobody = *SocketAddr::from_ipv4("127.0.0.1", quiet_port());
    auto began = std::chrono::steady_clock::now();
    const auto since = [&began] { return std::chrono::steady_clock::now() - std::exchange(began, std::chrono::steady_clock::now()); };
    EXPECT_TRUE(co_await connect_any({silent.address, good}, 60s));
    EXPECT_LT(since(), 5s) << "the next one is tried after 250 ms";
    EXPECT_TRUE(co_await connect_any({nobody, nobody, good}, 60s));
    EXPECT_LT(since(), 200ms) << "after a failure at once";
    EXPECT_EQ(error_of(co_await connect_any({silent.address, nobody}, 300ms)), std::errc::timed_out) << "the error of the first";
    EXPECT_EQ(error_of(co_await connect_any({nobody, silent.address, nobody}, 300ms)), std::errc::connection_refused);
    EXPECT_EQ(error_of(co_await with_timeout(connect_any({silent.address, silent.address, silent.address}, 60s), 300ms)), std::errc::timed_out) << "all are given up";
    (void)since();
    EXPECT_TRUE(co_await connect_any({silent.address, silent.address, silent.address, good}, 60s));
    EXPECT_LT(since(), 6s);
  }());
}

TEST(Names, Ipv6AndIpv4InTurn) {
  const auto kinds = [](const std::string &text) {
    std::vector<SocketAddr> all;
    uint16_t n = 1;
    for (const char c : text) all.push_back(c == '6' ? *SocketAddr::from_ipv6("::1", n++) : *SocketAddr::from_ipv4("127.0.0.1", n++));
    qbuem::detail::take_turns(all);
    std::string is;
    for (const auto &a : all) is += (is.empty() ? "" : " ") + std::string(a.family() == SocketAddr::Family::IPv6 ? "6:" : "4:") + std::to_string(a.port());
    return is;
  };
  EXPECT_EQ(kinds("6"), "6:1");
  EXPECT_EQ(kinds("64"), "6:1 4:2");
  EXPECT_EQ(kinds("666644"), "6:1 4:5 6:2 4:6 6:3 6:4");
  EXPECT_EQ(kinds("4466"), "4:1 6:3 4:2 6:4");
  EXPECT_EQ(kinds("666"), "6:1 6:2 6:3");
}

// The answer comes when nobody is there any more.
TEST(Names, ReactorGoesAwayFirst) {
  for (int i = 0; i < 20; ++i) {
    auto r = make_reactor();
    Reactor::set_current(r.get());
    Task<Result<SocketAddr>> t = DnsResolver::resolve("127.1", 1);
    t.resume();
    if (i % 2 == 0) std::this_thread::sleep_for(std::chrono::microseconds(100 * i));
    { const auto gone = std::move(t); }
    r.reset();
    Reactor::set_current(nullptr);
  }
}

INSTANTIATE_TEST_SUITE_P(, Fetch, testing::ValuesIn(kinds()), [](const auto &i) { return i.param.first; });

} // namespace
