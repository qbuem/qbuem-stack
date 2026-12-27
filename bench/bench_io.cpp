/**
 * @file bench/bench_io.cpp
 * @brief `bench_io [uring]`: frames, new connections, names, files into sockets, records in files, tracing, clocks.
 */
#include "bench_loop.hpp"

#include <qbuem/codec/length_prefix_codec.hpp>
#include <qbuem/core/micro_ticker.hpp>
#include <qbuem/http/fetch.hpp>
#include <qbuem/http/trace_middleware.hpp>
#include <qbuem/io/file_stream.hpp>
#include <qbuem/io/zero_copy.hpp>
#include <qbuem/net/dns.hpp>
#include <qbuem/net/tcp_listener.hpp>
#include <qbuem/qbuem_stack.hpp>
#include <qbuem/server/connection_handler.hpp>
#include <qbuem/tracing/otlp_exporter.hpp>
#include <qbuem/transport/plain_transport.hpp>

#include <netinet/tcp.h>
#include <sys/socket.h>
#include <sys/uio.h>

using namespace qbuem;
using namespace std::chrono_literals;

namespace {

constexpr size_t kRounds = 20'000;

SocketAddr localhost(uint16_t port) { return *SocketAddr::from_ipv4("127.0.0.1", port); }

/// False if it cannot listen. Several runs in a row use up the ports of macOS for half a minute.
bool wait_for(const App &app, const std::atomic<bool> &ended) {
  while (app.port() == 0 && !ended) std::this_thread::yield();
  if (ended) std::println("  the server cannot listen");
  return !ended;
}

/// `round` is called again and again on the dispatcher.
template <typename F>
Task<void> measure(const char *name, size_t rounds, F round) {
  for (size_t i = 0; i < rounds / 10; ++i)
    if (!co_await round()) co_return std::println("  {}: failed", name);
  std::vector<uint64_t> ns;
  ns.reserve(rounds);
  const uint64_t before = g_allocations;
  for (size_t i = 0; i < rounds; ++i) {
    const uint64_t t = bench::now_ns();
    if (!co_await round()) co_return std::println("  {}: failed", name);
    ns.push_back(bench::now_ns() - t);
  }
  report(name, ns, g_allocations - before);
}

/// A client with a blocking socket: what it takes is that of the system.
class Client {
public:
  explicit Client(uint16_t port) : fd_(socket(AF_INET, SOCK_STREAM, 0)) {
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    const int on = 1;
    setsockopt(fd_, IPPROTO_TCP, TCP_NODELAY, &on, sizeof on);
    ok_ = connect(fd_, reinterpret_cast<const sockaddr *>(&a), sizeof a) == 0;
  }
  ~Client() { close(fd_); }
  Client(const Client &) = delete;
  Client &operator=(const Client &) = delete;

  /// The answer is over after so many bytes.
  bool ask(std::string_view request, size_t answer) {
    if (!ok_ || write(fd_, request.data(), request.size()) != static_cast<ssize_t>(request.size())) return false;
    for (size_t got = 0; got < answer;) {
      const ssize_t n = read(fd_, in_.data(), in_.size());
      if (n <= 0) return false;
      got += static_cast<size_t>(n);
    }
    return true;
  }
  /// How long an answer to it is.
  size_t length(std::string_view request) {
    if (!ok_ || write(fd_, request.data(), request.size()) < 0) return 0;
    std::this_thread::sleep_for(100ms);
    return static_cast<size_t>(std::max<ssize_t>(0, read(fd_, in_.data(), in_.size())));
  }

private:
  int fd_;
  bool ok_ = false;
  std::array<char, 65536> in_{};
};

void ask(const char *name, uint16_t port, std::string_view request, size_t answer) {
  Client c(port);
  if (answer == 0) answer = c.length(request);
  std::vector<uint64_t> ns;
  ns.reserve(kRounds);
  for (size_t i = 0; i < kRounds / 10; ++i)
    if (!c.ask(request, answer)) return std::println("  {}: failed", name);
  const uint64_t before = g_allocations;
  for (size_t i = 0; i < kRounds; ++i) {
    const uint64_t t = bench::now_ns();
    if (!c.ask(request, answer)) return std::println("  {}: failed", name);
    ns.push_back(bench::now_ns() - t);
  }
  report(name, ns, g_allocations - before);
}

// ─── Frames ───────────────────────────────────────────────────────────────────

struct Echo final : IConnectionHandler<codec::LengthPrefixedView> {
  int fd = -1;
  codec::LengthPrefixedViewCodec codec;

  Step<void> on_connect(int s, SocketAddr) override {
    fd = s;
    return {};
  }
  Step<Result<void>> on_frame(codec::LengthPrefixedView frame) override {
    std::array<iovec, 2> parts{};
    const size_t n = codec.encode(frame, parts.data(), parts.size(), nullptr);
    if (::writev(fd, parts.data(), static_cast<int>(n)) < 0) return std::unexpected(std::make_error_code(std::errc::io_error));
    return Result<void>{};
  }
  Step<void> on_disconnect(std::error_code) override { return {}; }
};

void frames() {
  bench::section("AcceptLoop: a frame of 64 bytes there and back");
  Loop server;
  auto factory = [] { return std::make_unique<Echo>(); };
  AcceptLoop<codec::LengthPrefixedView, decltype(factory)> loop(
      {.addr = localhost(0), .factory = factory, .codec = [] { return std::make_unique<codec::LengthPrefixedViewCodec>(); }});
  std::latch ended(1);
  server.dispatcher.spawn([](auto &l, std::latch &e) -> Task<void> {
    (void)co_await l.run();
    e.count_down();
  }(loop, ended));
  while (loop.port() == 0) std::this_thread::yield();
  std::thread([&] {
    take_next_cpu();
    ask("a kept connection", loop.port(), std::string("\0\0\0\x40", 4) + std::string(64, 'x'), 68);
  }).join();
  loop.stop();
  ended.wait();
}

// ─── Connections ──────────────────────────────────────────────────────────────

void connections() {
  bench::section("Connections and names");
  Loop server;
  Loop client;
  auto listener = TcpListener::bind(localhost(0));
  if (!listener) return std::println("  no socket");
  server.dispatcher.spawn([](TcpListener &l) -> Task<void> {
    for (;;) {
      const auto s = co_await l.accept();
      if (!s) co_return;
      std::byte b{};
      (void)::send(s->fd(), &b, 1, 0);
    }
  }(*listener));
  App app(1, g_kind);
  app.get("/", [](const Request &, Response &res) { res.body("hello"); });
  std::atomic<bool> ended{false};
  std::thread web([&] {
    take_next_cpu();
    if (!app.listen(0)) ended = true;
  });
  if (!wait_for(app, ended)) return web.join();

  run_on(client.dispatcher, [](uint16_t port, uint16_t http) -> Task<void> {
    co_await measure("TcpStream: connect, accept, one byte, close", 5000, [port]() -> Task<bool> {
      auto s = co_await TcpStream::connect(localhost(port));
      std::array<std::byte, 1> b{};
      if (!s) co_return false;
      co_return (co_await s->read_exact(b)).has_value();
    });
    co_await measure("FetchClient, a new connection for each request", 5000, [http]() -> Task<bool> {
      FetchClient f;
      const auto r = co_await f.request("http://127.0.0.1:" + std::to_string(http) + "/").get().send();
      co_return r && r->ok();
    });
    co_await measure("DnsResolver: 127.0.0.1", kRounds, []() -> Task<bool> {
      co_return (co_await DnsResolver::resolve("127.0.0.1", 80)).has_value();
    });
    co_await measure("DnsResolver: localhost", 5000, []() -> Task<bool> {
      co_return (co_await DnsResolver::resolve("localhost", 80)).has_value();
    });
  }(listener->local_address()->port(), app.port()));
  app.stop();
  web.join();
}

// ─── Files into sockets ───────────────────────────────────────────────────────

void sending() {
  constexpr size_t kSize = 1 << 20;
  bench::section("1 MiB into a socket, read by a thread");
  std::array<char, 32> path{"/tmp/qbuem_bench_XXXXXX"};
  const int file = mkstemp(path.data());
  const std::string data(kSize, 'x');
  if (write(file, data.data(), data.size()) != static_cast<ssize_t>(kSize)) return std::println("  no file");

  Loop loop;
  auto listener = TcpListener::bind(localhost(0));
  if (!listener) return std::println("  no socket");
  const uint16_t port = listener->local_address()->port();
  std::thread reader([port] {
    take_next_cpu();
    const int fd = socket(AF_INET, SOCK_STREAM, 0);
    const SocketAddr to = localhost(port);
    sockaddr_storage a{};
    socklen_t n = 0;
    if (to.to_sockaddr(a, n), connect(fd, reinterpret_cast<const sockaddr *>(&a), n) != 0) return;
    std::vector<char> in(1 << 20);
    while (read(fd, in.data(), in.size()) > 0) {}
    close(fd);
  });
  run_on(loop.dispatcher, [](TcpListener &l, int f, const std::string &text) -> Task<void> {
    auto s = co_await l.accept();
    if (!s) co_return;
    co_await measure("zero_copy::sendfile", 2000, [&]() -> Task<bool> {
      for (size_t at = 0; at < kSize;) {
        const auto n = co_await zero_copy::sendfile(s->fd(), f, static_cast<off_t>(at), kSize - at);
        if (!n || *n == 0) co_return false;
        at += *n;
      }
      co_return true;
    });
    const AsyncFile in(::dup(f));
    std::vector<std::byte> buffer(256 * 1024);
    co_await measure("AsyncFile::read_at and write_all, 256 KiB at once", 2000, [&]() -> Task<bool> {
      for (size_t at = 0; at < kSize;) {
        const auto n = co_await in.read_at(buffer, static_cast<off_t>(at));
        if (!n || *n == 0 || !co_await s->write_all(std::span(buffer).first(*n))) co_return false;
        at += *n;
      }
      co_return true;
    });
    co_await measure("TcpStream::write_all, from memory", 2000,
                     [&]() -> Task<bool> { co_return (co_await s->write_all(std::as_bytes(std::span(text)))).has_value(); });
#if defined(__linux__)
    const int on = 1;
    if (::setsockopt(s->fd(), SOL_SOCKET, SO_ZEROCOPY, &on, sizeof on) == 0)
      co_await measure("zero_copy::send_zerocopy, loopback copies after all", 2000, [&]() -> Task<bool> {
        for (size_t at = 0; at < kSize;) {
          const auto n = co_await zero_copy::send_zerocopy(s->fd(), text.data() + at, kSize - at);
          if (!n) co_return false;
          at += *n;
          if (!co_await zero_copy::wait_zerocopy(s->fd())) co_return false;
        }
        co_return true;
      });
#endif
  }(*listener, file, data));
  reader.join();
  close(file);
  unlink(path.data());
}

// ─── Records in files ─────────────────────────────────────────────────────────

void records() {
  bench::section("Records of 64 bytes in a file");
  struct Record {
    std::array<uint64_t, 8> v;
  };
  constexpr uint64_t kItems = 1'000'000;
  const std::string path = "/tmp/qbuem_bench_records_" + std::to_string(getpid());
  Loop loop;
  run_on(loop.dispatcher, [](const std::string &name) -> Task<void> {
    FileSink<Record> sink(name);
    if (!sink.init()) co_return;
    uint64_t t = bench::now_ns();
    uint64_t before = g_allocations;
    for (uint64_t i = 0; i < kItems; ++i) (void)co_await sink.sink(Record{{i}});
    (void)co_await sink.finish();
    report_stream("FileSink::sink", bench::now_ns() - t, kItems, g_allocations - before);
    FileSource<Record> source(name);
    if (!source.init()) co_return;
    t = bench::now_ns();
    before = g_allocations;
    uint64_t sum = 0;
    while (const auto r = co_await source.next()) {
      if (*r == nullptr) break;
      sum += (*r)->v[0];
    }
    bench::do_not_optimize(sum);
    report_stream("FileSource::next", bench::now_ns() - t, kItems, g_allocations - before);
  }(path));
  unlink(path.c_str());
}

// ─── Tracing ──────────────────────────────────────────────────────────────────

void tracing_requests() {
  bench::section("HTTP/1.1 with make_trace_middleware()");
  for (const int mode : {0, 1, 2, 3}) {
    App app(1, g_kind);
    tracing::Tracer tracer;
    if (mode == 3) tracer.set_exporter(std::make_shared<tracing::NoopSpanExporter>());
    if (mode > 0) app.use_async(http::make_trace_middleware({.add_traceresponse = mode > 1, .tracer = &tracer}));
    app.get("/orders/latest", [](const Request &, Response &res) { res.body("hello"); });
    std::atomic<bool> ended{false};
    std::thread server([&] {
      take_next_cpu();
      if (!app.listen(0)) ended = true;
    });
    if (!wait_for(app, ended)) return server.join();
    std::thread([&] {
      take_next_cpu();
      constexpr std::array kNames{"without it", "nobody records, no traceresponse", "nobody records", "recorded"};
      ask(kNames[static_cast<size_t>(mode)], app.port(),
          "GET /orders/latest HTTP/1.1\r\nHost: x\r\n"
          "traceparent: 00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01\r\n\r\n", 0);
    }).join();
    app.stop();
    server.join();
  }
}

// ─── Clocks ───────────────────────────────────────────────────────────────────

void clocks() {
  bench::section("How late: 1000 times every millisecond");
  const auto print = [](const char *name, std::vector<uint64_t> &late) { report(name, late, 0); };
  for (const auto spin : {0us, 60us}) {
    std::vector<uint64_t> late;
    MicroTicker ticker(1ms, spin);
    auto next = MicroTicker::Clock::now() + 1ms;
    ticker.run([&](uint64_t n) {
      const auto now = MicroTicker::Clock::now();
      late.push_back(static_cast<uint64_t>(std::max<int64_t>(0, (now - next).count())));
      next = next + 1ms < now ? now + 1ms : next + 1ms; // as the ticker does
      if (n == 999) ticker.stop();
    });
    print(spin == 0us ? "MicroTicker, without spinning" : "MicroTicker, awake 60 us before", late);
  }
  for (const auto busy : {0ns, 2'000'000ns}) {
    Loop loop(1, busy);
    std::vector<uint64_t> late;
    run_on(loop.dispatcher, [](std::vector<uint64_t> &l) -> Task<void> {
      for (int i = 0; i < 1000; ++i) {
        const uint64_t t = bench::now_ns();
        co_await sleep(1);
        l.push_back(bench::now_ns() - t - std::min<uint64_t>(bench::now_ns() - t, 1'000'000));
      }
    }(late));
    print(busy == 0ns ? "sleep(1) on a reactor" : "sleep(1), set_busy_poll(2 ms)", late);
  }
}

// ─── Spans for an exporter ────────────────────────────────────────────────────

void spans() {
  bench::section("OtlpHttpExporter: what handing over a span takes");
  tracing::OtlpHttpExporter exporter([](std::string_view body) { bench::do_not_optimize(body); },
                                     {.service_name = "bench", .flush_interval = 20ms, .max_queue = 100'000, .max_batch = 512});
  tracing::Tracer tracer(std::shared_ptr<tracing::SpanExporter>(&exporter, [](auto *) {}));
  std::vector<uint64_t> ns;
  ns.reserve(200'000);
  const uint64_t before = g_allocations;
  for (int i = 0; i < 200'000; ++i) {
    tracing::Span span = tracer.start_span("GET", "http", "request");
    const uint64_t t = bench::now_ns();
    span.end();
    ns.push_back(bench::now_ns() - t);
    if (i % 100 == 0) std::this_thread::sleep_for(100us); // a million a second would be too many
  }
  std::ranges::sort(ns);
  const auto at = [&](double q) { return ns[static_cast<size_t>(q * static_cast<double>(ns.size() - 1))]; };
  std::println("  p50 {} ns  p99 {} ns  p99.9 {} ns  p99.99 {} ns  most {} ns  {:.3f} allocations, {} lost", at(0.5), at(0.99), at(0.999),
               at(0.9999), ns.back(), static_cast<double>(g_allocations - before) / static_cast<double>(ns.size()), exporter.dropped());
}

} // namespace

int main(int argc, char **argv) {
  const auto has = [&](std::string_view word) { return std::find(argv + 1, argv + argc, word) != argv + argc; };
  if (has("uring")) g_kind = ReactorKind::IoUring;
  if (has("tracing")) return tracing_requests(), 0; // only this
  frames();
  connections();
  sending();
  records();
  tracing_requests();
  spans();
  clocks();
}
