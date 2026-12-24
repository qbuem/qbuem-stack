/**
 * @file bench/bench_parts.cpp
 * @brief One call of the parts that a service is made of, besides channels, pipelines and the server.
 *
 *     bench_parts [uring]
 *
 * First what only computes: nanoseconds and allocations per call. Then what waits for a thread or
 * the disk: percentiles of single calls.
 */
#include "bench_loop.hpp"

#include <qbuem/buf/concurrent_hash_map.hpp>
#include <qbuem/buf/generation_pool.hpp>
#include <qbuem/buf/simd_erasure.hpp>
#include <qbuem/codec/http1_codec.hpp>
#include <qbuem/codec/length_prefix_codec.hpp>
#include <qbuem/codec/line_codec.hpp>
#include <qbuem/config/config_manager.hpp>
#include <qbuem/core/background_queue.hpp>
#include <qbuem/core/cancel.hpp>
#include <qbuem/core/offload_pool.hpp>
#include <qbuem/core/perf_counters.hpp>
#include <qbuem/core/session_store.hpp>
#include <qbuem/core/tick_scheduler.hpp>
#include <qbuem/crypto/secretbox.hpp>
#include <qbuem/db/connection_pool.hpp>
#include <qbuem/db/smart_cache.hpp>
#include <qbuem/http/hpack.hpp>
#include <qbuem/http/response_parser.hpp>
#include <qbuem/http/template_engine.hpp>
#include <qbuem/http/trace_middleware.hpp>
#include <qbuem/http/url.hpp>
#include <qbuem/io/async_file.hpp>
#include <qbuem/io/buffer_pool.hpp>
#include <qbuem/io/zero_copy.hpp>
#include <qbuem/middleware/static_files.hpp>
#include <qbuem/net/udp_socket.hpp>
#include <qbuem/net/unix_socket.hpp>
#include <qbuem/tracing/metrics_exporter.hpp>
#include <qbuem/tracing/trace_logger.hpp>

#include <algorithm>
#include <array>
#include <filesystem>
#include <string>
#include <sys/socket.h>
#include <unistd.h>

using namespace qbuem;
using namespace qbuem::codec;
using namespace qbuem::http;
using namespace std::chrono_literals;

namespace {

template <typename F>
void each(const char *name, F f, int n = 300'000) {
  for (int i = 0; i < n / 10; ++i) f(i);
  const uint64_t a = g_allocations.load();
  const uint64_t t = bench::now_ns();
  for (int i = 0; i < n; ++i) f(i);
  const uint64_t ns = bench::now_ns() - t;
  std::println("  {:<56} {:9.1f} ns  {:5.2f} allocations", name, static_cast<double>(ns) / n,
               static_cast<double>(g_allocations.load() - a) / n);
}

template <typename F>
Task<void> waits(const char *name, F f, int n = 20'000) {
  std::vector<uint64_t> ns(static_cast<size_t>(n));
  for (int i = 0; i < n / 10; ++i) co_await f(i);
  const uint64_t a = g_allocations.load();
  for (auto &x : ns) {
    const uint64_t t = bench::now_ns();
    co_await f(static_cast<int>(&x - ns.data()));
    x = bench::now_ns() - t;
  }
  report(name, ns, g_allocations.load() - a);
}

struct Quiet final : tracing::SpanExporter {
  void export_span(const tracing::SpanData &) override {}
};
struct NoLog final : tracing::ILogSink {
  void write(const tracing::TraceLogRecord &) noexcept override {}
};

std::span<const std::byte> bytes(std::string_view s) { return std::as_bytes(std::span(s)); }

void codecs() {
  bench::section("Codecs");
  iovec v[4];
  const std::string payload(64, 'x');
  std::string framed;
  LengthPrefixedViewCodec views;
  for (size_t i = 0, n = views.encode({bytes(payload)}, v, 4, nullptr); i < n; ++i)
    framed.append(static_cast<const char *>(v[i].iov_base), v[i].iov_len);
  each("LengthPrefixedViewCodec: encode, 64 bytes", [&](int) { bench::do_not_optimize(views.encode({bytes(payload)}, v, 4, nullptr)); });
  each("LengthPrefixedViewCodec: decode", [&](int) {
    BufferView in{reinterpret_cast<const uint8_t *>(framed.data()), framed.size()};
    LengthPrefixedView out;
    bench::do_not_optimize(views.decode(in, out));
  });
  LengthPrefixedCodec owning;
  LengthPrefixedFrame frame;
  each("LengthPrefixedCodec: decode", [&](int) {
    BufferView in{reinterpret_cast<const uint8_t *>(framed.data()), framed.size()};
    bench::do_not_optimize(owning.decode(in, frame));
  });
  LineCodec lines;
  const std::string line = payload + "\r\n";
  each("LineCodec: decode, 64 characters", [&](int) {
    BufferView in{reinterpret_cast<const uint8_t *>(line.data()), line.size()};
    Line out;
    bench::do_not_optimize(lines.decode(in, out));
  });
  const std::string request = "GET /api/users/42?x=1 HTTP/1.1\r\nHost: example.com\r\nAccept: application/json\r\nUser-Agent: bench\r\n\r\n";
  Http1Codec http;
  Request req;
  each("Http1Codec: decode a request with 3 headers", [&](int) {
    BufferView in{reinterpret_cast<const uint8_t *>(request.data()), request.size()};
    bench::do_not_optimize(http.decode(in, req));
    http.reset();
  });
  ErasureCoder coder(4, 2);
  std::vector<std::vector<std::byte>> memory(6, std::vector<std::byte>(1024));
  std::vector<std::span<std::byte>> shards(memory.begin(), memory.end());
  each("ErasureCoder(4, 2): encode 4 KB", [&](int) { bench::do_not_optimize(coder.encode(shards)); });
}

void web() {
  bench::section("HTTP");
  const std::string answer = "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: 13\r\nDate: x\r\n\r\n{\"id\":123456}";
  each("ResponseParser: a small response", [&](int) {
    FetchResponse into;
    ResponseParser p(into, false, 1024);
    bench::do_not_optimize(p.feed(answer));
  });
  each("ParsedUrl::parse", [&](int) { bench::do_not_optimize(ParsedUrl::parse("https://api.example.com:8443/v1/users?id=1")); });
  std::string block;
  HpackEncoder::field(block, ":method", "GET");
  HpackEncoder::field(block, ":path", "/api/users/42");
  HpackEncoder::field(block, "user-agent", "bench/1.0");
  HpackEncoder::field(block, "accept", "application/json");
  HpackDecoder decoder;
  each("HpackDecoder: 4 fields", [&](int) {
    decoder.start({reinterpret_cast<const uint8_t *>(block.data()), block.size()});
    std::string_view name;
    std::string_view value;
    while (decoder.next(name, value) == HpackDecoder::Step::Field) bench::do_not_optimize(value);
  });
  std::string out;
  each("HpackEncoder: 4 fields", [&](int) {
    out.clear();
    HpackEncoder::field(out, ":method", "GET");
    HpackEncoder::field(out, ":path", "/api/users/42");
    HpackEncoder::field(out, "user-agent", "bench/1.0");
    HpackEncoder::field(out, "accept", "application/json");
  });
  const auto page = TemplateEngine().compile("<h1>{{title}}</h1>{{#each items}}<li>{{.}}</li>{{/each}}");
  TemplateContext ctx;
  ctx.set("title", "Fish & chips");
  ctx.set_list("items", std::vector<std::string>(10, "an item"));
  each("CompiledTemplate: a title and a list of 10", [&](int) {
    out.clear();
    page.render(ctx, out);
  });
  const std::string path = std::filesystem::temp_directory_path() / "qbuem_bench_parts.txt";
  { AsyncFile f(::open(path.c_str(), O_CREAT | O_WRONLY | O_TRUNC, 0644)); if (::write(f.fd(), "hello", 5) != 5) return; }
  Response res;
  each("serve_file", [&](int) {
    res.clear();
    middleware::serve_file(path, res);
  }, 30'000);
}

void data() {
  bench::section("Data structures, one thread");
  std::vector<std::string> keys;
  for (int i = 0; i < 1024; ++i) keys.push_back("user:session:" + std::to_string(100'000 + i));
  const auto key = [&](int i) -> const std::string & { return keys[static_cast<size_t>(i) & 1023]; };
  ConcurrentHashMap<uint64_t, uint64_t> map(1024);
  each("ConcurrentHashMap::put, known key", [&](int i) { map.put(static_cast<uint64_t>(i) & 1023, 1); });
  each("ConcurrentHashMap::get", [&](int i) { bench::do_not_optimize(map.get(static_cast<uint64_t>(i) & 1023)); });
  auto cache = std::make_unique<SmartCache<uint64_t, 4096>>();
  each("SmartCache::put", [&](int i) { cache->put(key(i), 1, 1'000'000'000); });
  each("SmartCache::get, expires in 1 s", [&](int i) { bench::do_not_optimize(cache->get(key(i))); });
  for (int i = 0; i < 1024; ++i) cache->put(key(i), 1);
  each("SmartCache::get, does not expire", [&](int i) { bench::do_not_optimize(cache->get(key(i))); });
  GenerationPool<uint64_t> pool(1024);
  each("GenerationPool: emplace, resolve, release", [&](int) {
    auto r = pool.emplace(1U);
    bench::do_not_optimize(pool.resolve(r->handle));
    pool.release(r->handle);
  });
  auto buffers = std::make_unique<BufferPool<4096, 64>>();
  each("BufferPool: acquire and return", [&](int) { buffers->return_buffer(buffers->acquire()); });
  qbuem::detail::BackgroundQueue<uint64_t> queue(1 << 20);
  queue.start([](const uint64_t &x) { bench::do_not_optimize(x); }, [] {});
  each("BackgroundQueue::push", [&](int) { queue.push([](uint64_t &x) { x = 1; }); });
  queue.stop([] {});
  TickScheduler ticks({.interval = 1ms});
  int runs = 0;
  for (int i = 0; i < 8; ++i) ticks.add_system({}, [&runs](const TickContext &) { ++runs; });
  auto now = TickLoop::Clock::now();
  each("TickScheduler: a tick with 8 systems", [&](int) { ticks.advance(now += 1ms); });
}

void traces() {
  bench::section("Tracing and metrics");
  using namespace tracing;
  const std::string text = TraceContext::generate().to_traceparent();
  each("TraceContext::from_traceparent", [&](int) { bench::do_not_optimize(TraceContext::from_traceparent(text)); });
  each("TraceContext: child and to_traceparent", [&, c = TraceContext::generate()](int) { bench::do_not_optimize(c.child_span().to_traceparent()); });
  Tracer tracer(std::make_shared<Quiet>());
  each("Span with 2 attributes, recorded", [&](int) {
    auto span = tracer.start_span("GET", "http", "request");
    span.set_attribute("http.request.method", "GET");
    span.set_attribute("url.path", "/api/users/42");
  });
  tracer.set_sampler(std::make_shared<NeverSampler>());
  each("Span with 2 attributes, not recorded", [&](int) {
    auto span = tracer.start_span("GET", "http", "request");
    span.set_attribute("http.request.method", "GET");
    span.set_attribute("url.path", "/api/users/42");
  });
  PrometheusTextExporter metrics;
  each("PrometheusTextExporter::counter", [&](int) { metrics.counter("requests_total", 1, "route=\"/api\""); });
  each("PrometheusTextExporter::histogram", [&](int) { metrics.histogram("request_seconds", 0.003, "route=\"/api\""); });
  NoLog sink;
  TraceLogger logger("bench", &sink);
  logger.start();
  each("TraceLogger::log", [&, c = TraceContext::generate()](int) { logger.log(LogLevel::Info, c, "a message of some length"); });
  logger.stop();
}

/// 32 datagrams or one: what the calls to the system cost.
void between_sockets() {
  bench::section("Between two sockets of one thread");
  Loop loop;
  run_on(loop.dispatcher, []() -> Task<void> {
    auto a = UdpSocket::bind(*SocketAddr::from_ipv4("127.0.0.1", 0));
    auto b = UdpSocket::bind(*SocketAddr::from_ipv4("127.0.0.1", 0));
    if (!a || !b) co_return std::println("  no socket");
    const SocketAddr to = *b->local_address();
    const std::array<std::byte, 64> data{};
    std::array<std::byte, 128> into{};
    co_await waits("UDP: 32 datagrams, one at a time", [&](int) -> Task<void> {
      for (int i = 0; i < 32; ++i) (void)co_await a->send_to(data, to);
      for (int i = 0; i < 32; ++i) (void)co_await b->recv_from(into);
    });
    UdpSendBatch<32> out;
    const auto in = std::make_unique<UdpRecvBatch<32, 128>>();
    co_await waits("UDP: 32 datagrams, send_batch() and recv_batch()", [&](int) -> Task<void> {
      out.clear();
      for (int i = 0; i < 32; ++i) out.add(data, to);
      (void)co_await a->send_batch(out);
      for (size_t n = 0; n < 32; n += in->size())
        if (!co_await b->recv_batch(*in)) co_return;
    });

    const std::string path = std::filesystem::temp_directory_path() / ("qbuem_bench_" + std::to_string(::getpid()) + ".sock");
    auto listener = UnixSocket::bind(path);
    if (!listener) co_return std::println("  no unix socket");
    auto x = co_await UnixSocket::connect(path);
    auto y = co_await listener->accept();
    if (!x || !y) co_return std::println("  no connection");
    co_await waits("UnixSocket: hand over a file, send_fds() and recv_fds()", [&](int) -> Task<void> {
      const int file = STDIN_FILENO;
      (void)co_await x->send_fds({&file, 1}, std::span(data).first(1));
      std::array<int, 1> got{-1};
      if (const auto r = co_await y->recv_fds(got, into); r && r->fds == 1) ::close(got[0]);
    });
#if defined(__linux__)
    const std::vector<std::byte> block(65'536);
    std::vector<std::byte> back(block.size());
    std::array<int, 2> from{};
    std::array<int, 2> onto{};
    if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, from.data()) != 0 ||
        ::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, onto.data()) != 0)
      co_return std::println("  no sockets");
    for (const size_t size : {size_t{1024}, block.size()}) {
      const auto pass_on = [&](auto how) {
        return [&, how](int) -> Task<void> {
          (void)!::write(from[0], block.data(), size);
          for (size_t n = 0; n < size;) n += co_await how(size - n);
          for (size_t n = 0; n < size;) n += static_cast<size_t>(std::max<ssize_t>(::read(onto[1], back.data(), size - n), 0));
        };
      };
      const std::string what = std::to_string(size / 1024) + " KB from a socket to another, ";
      co_await waits((what + "zero_copy::splice()").c_str(), pass_on([&](size_t n) -> Task<size_t> {
        co_return (co_await zero_copy::splice(from[1], onto[0], n)).value_or(0);
      }));
      co_await waits((what + "read() and write()").c_str(), pass_on([&](size_t n) -> Task<size_t> {
        const ssize_t got = ::read(from[1], back.data(), n);
        co_return static_cast<size_t>(std::max<ssize_t>(got > 0 ? ::write(onto[0], back.data(), static_cast<size_t>(got)) : 0, 0));
      }));
    }
    for (const int fd : {from[0], from[1], onto[0], onto[1]}) ::close(fd);
#endif
  }());
}

void passwords() {
  bench::section("Passwords, slow on purpose");
  const std::string stored = crypto::password_hash("correct horse").value_or("");
  using Clock = std::chrono::steady_clock;
  std::array<double, 5> ms{};
  for (double &m : ms) {
    const auto start = Clock::now();
    if (!crypto::verify_password("correct horse", stored)) std::println("  wrong");
    m = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
  }
  std::ranges::sort(ms);
  std::println("  verify_password(), 600,000 rounds                       {:.1f} ms", ms[2]);
}

void counters() {
  bench::section("PerfCounters");
  PerfCounters c;
  std::println("  available here: {}", c.available());
  if (c.available())
    each("start() and stop()", [&](int) {
      c.start();
      bench::do_not_optimize(c.stop());
    });
}

} // namespace

int main(int argc, char **argv) {
  for (int i = 1; i < argc; ++i)
    if (std::string_view(argv[i]) == "uring") g_kind = ReactorKind::IoUring;
  codecs();
  web();
  data();
  traces();

  bench::section("What waits for a thread or the disk");
  {
    Loop busy(1, 1ms);
    run_on(busy.dispatcher, []() -> Task<void> {
      OffloadPool pool(1);
      pool.set_busy_poll(1ms);
      co_await waits("OffloadPool::run, both sides set_busy_poll(1 ms)", [&](int) -> Task<void> { (void)co_await pool.run([] { return 1; }); });
    }());
  }
  Loop loop;
  run_on(loop.dispatcher, []() -> Task<void> {
    OffloadPool pool(2);
    co_await waits("OffloadPool::run, there and back", [&](int) -> Task<void> { (void)co_await pool.run([] { return 1; }); });
    const std::string path = std::filesystem::temp_directory_path() / "qbuem_bench_parts.bin";
    auto file = co_await AsyncFile::open(path, O_RDWR | O_CREAT | O_TRUNC);
    std::vector<std::byte> block(4096);
    for (int i = 0; i < 256; ++i) (void)co_await file->write_at(block, i * 4096);
    co_await waits("AsyncFile::read_at, 4 KB that the system has in memory", [&](int i) -> Task<void> { (void)co_await file->read_at(block, (i & 255) * 4096); });
    co_await waits("AsyncFile::write_at, 4 KB, not synced", [&](int i) -> Task<void> { (void)co_await file->write_at(block, (i & 255) * 4096); });
    co_await waits("AsyncFile::open and close", [&](int) -> Task<void> {
      auto f = co_await AsyncFile::open(path, O_RDONLY);
      (void)co_await f->close();
    }, 5'000);
    co_await waits("with_timeout() around a task that is done", [&](int) -> Task<void> {
      (void)co_await with_timeout([]() -> Task<Result<int>> { co_return 1; }(), 1s);
    });
    std::filesystem::remove(path);
  }());
  between_sockets();
  passwords();
  counters();
  std::filesystem::remove(std::filesystem::temp_directory_path() / "qbuem_bench_parts.txt");
}
