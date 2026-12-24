/**
 * @file bench/bench_web.cpp
 * @brief `bench_web [uring] [busy]`: TCP and Unix sockets, `FetchClient`, HTTP/2, gRPC, server-sent events, there and back.
 *
 * Client and server have a thread each, so half of the time and of the allocations may be the client's.
 */
#include "bench_loop.hpp"

#include <qbuem/grpc/grpc.hpp>
#include <qbuem/http/fetch.hpp>
#include <qbuem/http/hpack.hpp>
#include <qbuem/http/http2.hpp>
#include <qbuem/middleware/sse.hpp>
#include <qbuem/net/tcp_listener.hpp>
#include <qbuem/net/unix_socket.hpp>
#include <qbuem/qbuem_stack.hpp>

#include <netinet/tcp.h>
#include <sys/socket.h>

using namespace qbuem;

namespace {

constexpr size_t kRounds = 20'000;
std::chrono::nanoseconds g_busy{0}; // for all threads with a reactor

/// `round` is called again and again on the dispatcher.
template <typename F>
Task<void> measure(const char *name, F round) {
  for (size_t i = 0; i < kRounds / 10; ++i)
    if (!co_await round()) co_return std::println("  {}: failed", name);
  std::vector<uint64_t> ns;
  ns.reserve(kRounds);
  const uint64_t before = g_allocations;
  for (size_t i = 0; i < kRounds; ++i) {
    const uint64_t t = bench::now_ns();
    if (!co_await round()) co_return std::println("  {}: failed", name);
    ns.push_back(bench::now_ns() - t);
  }
  report(name, ns, g_allocations - before);
}

template <typename Stream>
Task<void> echo(Stream s) {
  std::array<std::byte, 4096> buffer;
  for (;;) {
    const auto n = co_await s.read(buffer);
    if (!n || *n == 0) co_return;
    if (!co_await s.write(std::span(buffer).first(*n))) co_return;
  }
}

template <typename Stream>
Task<void> ping(const char *name, Stream &s) {
  std::array<std::byte, 64> message{};
  co_await measure(name, [&]() -> Task<bool> {
    if (!co_await s.write(message)) co_return false;
    for (size_t got = 0; got < message.size();) {
      const auto n = co_await s.read(message);
      if (!n || *n == 0) co_return false;
      got += *n;
    }
    co_return true;
  });
}

void sockets() {
  bench::section("Streams of bytes, 64 there and back");
  Loop server(1, g_busy);
  Loop client(1, g_busy);
  auto tcp = TcpListener::bind(*SocketAddr::from_ipv4("127.0.0.1", 0));
  const std::string path = "/tmp/qbuem_bench_web_" + std::to_string(getpid());
  auto local = UnixSocket::bind(path);
  if (!tcp || !local) return std::println("  no socket");
  const uint16_t port = tcp->local_address()->port();
  server.dispatcher.spawn([](TcpListener &l) -> Task<void> { if (auto s = co_await l.accept()) co_await echo(std::move(*s)); }(*tcp));
  server.dispatcher.spawn([](UnixSocket &l) -> Task<void> { if (auto s = co_await l.accept()) co_await echo(std::move(*s)); }(*local));
  run_on(client.dispatcher, [](uint16_t p, std::string name) -> Task<void> {
    auto a = co_await TcpStream::connect(*SocketAddr::from_ipv4("127.0.0.1", p));
    if (a) {
      (void)a->set_nodelay(true);
      co_await ping("TcpStream", *a);
    }
    auto b = co_await UnixSocket::connect(name);
    if (b) co_await ping("UnixSocket", *b);
  }(port, path));
  unlink(path.c_str());
}

/// A client that knows as much of HTTP/2 as it needs.
class Http2Client {
public:
  explicit Http2Client(uint16_t port) : fd_(socket(AF_INET, SOCK_STREAM, 0)) {
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    const int on = 1;
    setsockopt(fd_, IPPROTO_TCP, TCP_NODELAY, &on, sizeof on);
    ok_ = connect(fd_, reinterpret_cast<const sockaddr *>(&a), sizeof a) == 0;
    out_ = Http2Session::kPreface;
    frame(4, 0, 0, "");
    frame(8, 0, 0, std::string_view("\x3f\xff\x00\x00", 4)); // room for all answers
  }
  ~Http2Client() { close(fd_); }
  Http2Client(const Http2Client &) = delete;
  Http2Client &operator=(const Http2Client &) = delete;

  bool ask(std::string_view fields, std::string_view body) {
    frame(1, body.empty() ? 5 : 4, stream_, fields);
    if (!body.empty()) frame(0, 1, stream_, body);
    if (!ok_ || write(fd_, out_.data(), out_.size()) != static_cast<ssize_t>(out_.size())) return false;
    out_.clear();
    for (;;) {
      while (end_ - begin_ >= 9) {
        const auto *h = in_.data() + begin_;
        const size_t n = size_t{h[0]} << 16U | size_t{h[1]} << 8U | h[2];
        if (end_ - begin_ < 9 + n) break;
        begin_ += 9 + n;
        if (h[3] == 7 || h[3] == 3) return false;
        if (h[3] <= 1 && (h[4] & 1) != 0) {
          stream_ += 2;
          return true;
        }
      }
      if (begin_ == end_) begin_ = end_ = 0;
      const ssize_t r = read(fd_, in_.data() + end_, in_.size() - end_);
      if (r <= 0) return false;
      end_ += static_cast<size_t>(r);
    }
  }

private:
  void frame(uint8_t type, uint8_t flags, uint32_t stream, std::string_view payload) {
    const auto n = payload.size();
    for (const size_t b : {n >> 16U, n >> 8U, n, size_t{type}, size_t{flags}, size_t{stream >> 24U}, size_t{stream >> 16U},
                           size_t{stream >> 8U}, size_t{stream}})
      out_ += static_cast<char>(b);
    out_ += payload;
  }
  int fd_;
  bool ok_ = false;
  uint32_t stream_ = 1;
  std::string out_;
  std::array<uint8_t, 65536> in_{};
  size_t begin_ = 0;
  size_t end_ = 0;
};

std::string fields(std::string_view method, std::string_view path, std::string_view type) {
  std::string b;
  HpackEncoder::field(b, ":method", method);
  HpackEncoder::field(b, ":scheme", "http");
  HpackEncoder::field(b, ":path", path);
  HpackEncoder::field(b, ":authority", "localhost");
  if (!type.empty()) {
    HpackEncoder::field(b, "content-type", type);
    HpackEncoder::field(b, "te", "trailers");
  }
  return b;
}

void http2(const char *name, uint16_t port, const std::string &head, std::string_view body) {
  Http2Client c(port);
  for (size_t i = 0; i < kRounds / 10; ++i)
    if (!c.ask(head, body)) return std::println("  {}: failed", name);
  std::vector<uint64_t> ns;
  ns.reserve(kRounds);
  const uint64_t before = g_allocations;
  for (size_t i = 0; i < kRounds; ++i) {
    const uint64_t t = bench::now_ns();
    if (!c.ask(head, body)) return std::println("  {}: failed", name);
    ns.push_back(bench::now_ns() - t);
  }
  report(name, ns, g_allocations - before);
}

void web() {
  bench::section("HTTP");
  App app(1, g_kind);
  app.set_busy_poll(g_busy);
  app.get("/hello", [](const Request &, Response &res) { res.body("hello"); });
  app.get("/later", [](const Request &, Response &res) -> Task<void> {
    res.body("hello");
    co_return;
  });
  app.get("/events", [](const Request &, Response &res) -> Task<void> {
    SseStream events(res);
    for (int i = 0; i < 10; ++i) co_await events.send_async("a message of a few words", "update");
    co_await events.close_async();
  });
  grpc::Service service(app, "bench.Echo");
  service.unary<std::string, std::string>("Say", [](const std::string &m, grpc::Call &) -> Task<grpc::Outcome<std::string>> { co_return m; });
  service.unary<std::string, std::string>("Now", [](const std::string &m, grpc::Call &) -> grpc::Outcome<std::string> { return m; });
  service.server_stream<std::string, std::string>("Ten", [](const std::string &m, grpc::Writer<std::string> &out) -> Task<grpc::Status> {
    for (int i = 0; i < 10; ++i) co_await out.write(m);
    co_return grpc::Status{};
  });
  service.client_stream<std::string, std::string>("Count", [](grpc::Reader<std::string> &in) -> Task<grpc::Outcome<std::string>> {
    size_t n = 0;
    while (const auto m = co_await in.read()) n += m->size();
    co_return std::to_string(n);
  });
  app.post("/whole", [](const Request &req, Response &res) { res.body(std::to_string(req.body().size())); });
  app.stream(Method::Post, "/parts", [](const Request &req, Response &res) -> Task<void> {
    size_t n = 0;
    for (auto part = co_await req.read(); !part.empty(); part = co_await req.read()) n += part.size();
    res.body(std::to_string(n));
  });
  // It has one worker. A thread hands its CPUs down to those it starts.
  std::thread server([&] {
    take_next_cpu();
    (void)app.listen(0);
  });
  while (app.port() == 0) std::this_thread::yield();
  const std::string base = "http://127.0.0.1:" + std::to_string(app.port());

  std::thread([&] {
    take_next_cpu();
    http2("HTTP/2, a function", app.port(), fields("GET", "/hello", ""), "");
    http2("HTTP/2, a coroutine", app.port(), fields("GET", "/later", ""), "");
    const std::string message = std::string("\0\0\0\0\x40", 5) + std::string(64, 'x');
    http2("gRPC, unary, 64 bytes", app.port(), fields("POST", "/bench.Echo/Say", "application/grpc"), message);
    http2("gRPC, the same from a function", app.port(), fields("POST", "/bench.Echo/Now", "application/grpc"), message);
    http2("gRPC, 10 messages from the server", app.port(), fields("POST", "/bench.Echo/Ten", "application/grpc"), message);
    std::string ten;
    for (int i = 0; i < 10; ++i) ten += message;
    http2("gRPC, 10 messages from the client", app.port(), fields("POST", "/bench.Echo/Count", "application/grpc"), ten);
  }).join();
  {
    (void)next_cpu(); // that of the server
    Loop client(1, g_busy);
    run_on(client.dispatcher, [](const std::string &url) -> Task<void> {
      FetchClient http;
      const auto get = [&](std::string path) {
        return [&http, address = url + std::move(path)]() -> Task<bool> {
          const auto r = co_await http.request(address).get().send();
          co_return r && r->ok();
        };
      };
      co_await measure("FetchClient, GET", get("/hello"));
      co_await measure("FetchClient, GET from a coroutine", get("/later"));
      const std::string body(65'536, 'x');
      const auto post = [&](std::string path) {
        return [&http, &body, address = url + std::move(path)]() -> Task<bool> {
          const auto r = co_await http.request(address).post().body(body).send();
          co_return r && r->ok() && r->body() == "65536";
        };
      };
      co_await measure("FetchClient, POST of 64 KiB, read as a whole", post("/whole"));
      co_await measure("FetchClient, POST of 64 KiB, read in parts", post("/parts"));
      co_await measure("SseStream: 10 events and the end, with FetchClient", get("/events"));
    }(base));
  }
  app.stop();
  server.join();
}

void middlewares() {
  bench::section("HTTP/2 through two asynchronous middlewares");
  App app(1, g_kind);
  app.set_busy_poll(g_busy);
  for (int i = 0; i < 2; ++i)
    app.use_async([](const Request &, Response &res, NextFn next) -> Task<bool> {
      co_await next();
      co_return res.status_code() == 200;
    });
  app.get("/hello", [](const Request &, Response &res) { res.body("hello"); });
  app.get("/later", [](const Request &, Response &res) -> Task<void> {
    res.body("hello");
    co_return;
  });
  std::thread server([&] {
    take_next_cpu();
    (void)app.listen(0);
  });
  while (app.port() == 0) std::this_thread::yield();
  std::thread([&] {
    take_next_cpu();
    http2("a function", app.port(), fields("GET", "/hello", ""), "");
    http2("a coroutine", app.port(), fields("GET", "/later", ""), "");
  }).join();
  app.stop();
  server.join();
}

} // namespace

int main(int argc, char **argv) {
  const auto has = [&](std::string_view word) { return std::find(argv + 1, argv + argc, word) != argv + argc; };
  if (has("uring")) g_kind = ReactorKind::IoUring;
  if (has("busy")) g_busy = std::chrono::milliseconds(1);
  sockets();
  web();
  middlewares();
}
