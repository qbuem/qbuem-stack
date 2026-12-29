// Small parts of the interface that no larger test comes by: defaults for own classes, accessors, moves, and what happens
// only when two things coincide.

#include "test.hpp"

#include "reactor_kinds.hpp"

#include <qbuem/accel/engine.hpp>
#include <qbuem/buf/simd_erasure.hpp>
#include <qbuem/codec/length_prefix_codec.hpp>
#include <qbuem/core/async_logger.hpp>
#include <qbuem/core/awaiters.hpp>
#include <qbuem/core/dispatcher.hpp>
#include <qbuem/core/logger.hpp>
#include <qbuem/core/platform_reactor.hpp>
#include <qbuem/core/reactor_base.hpp>
#include <qbuem/core/ticks.hpp>
#include <qbuem/core/transport.hpp>
#include <qbuem/crypto/chacha20.hpp>
#include <qbuem/crypto/sha256.hpp>
#include <qbuem/db/driver.hpp>
#include <qbuem/http/backoff.hpp>
#include <qbuem/http/parser.hpp>
#include <qbuem/http/request.hpp>
#include <qbuem/http/template_engine.hpp>
#include <qbuem/io/async_file.hpp>
#include <qbuem/middleware/body_encoder.hpp>
#include <qbuem/middleware/client_key.hpp>
#include <qbuem/middleware/rs256_verifier.hpp>
#include <qbuem/middleware/static_files.hpp>
#include <qbuem/net/tcp_stream.hpp>
#include <qbuem/channel/async_channel.hpp>
#include <qbuem/pipeline/context.hpp>
#include <qbuem/pipeline/dynamic_pipeline.hpp>
#include <qbuem/pipeline/event_actions.hpp>
#include <qbuem/pipeline/pipeline_graph.hpp>
#include <qbuem/pipeline/slo.hpp>
#include <qbuem/pipeline/stage.hpp>
#include <qbuem/server/connection_handler.hpp>
#include <qbuem/shm/shm_broadcast.hpp>
#include <qbuem/shm/shm_byte_channel.hpp>
#include <qbuem/shm/shm_call.hpp>
#include <qbuem/shm/shm_channel.hpp>
#include <qbuem/tracing/exporter.hpp>
#include <qbuem/tracing/metrics_exporter.hpp>
#include <qbuem/tracing/otlp_exporter.hpp>
#include <qbuem/tracing/span.hpp>
#include <qbuem/tracing/trace_logger.hpp>

#include <array>
#include <cstdio>
#include <cstring>
#include <future>
#include <memory>
#include <numeric>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <vector>

using namespace qbuem;
using namespace std::chrono_literals;

namespace {

struct Name {
  std::string s = "qs" + std::to_string(::getpid()) + "." + std::to_string(++count);
  ~Name() {
    (void)shm::SHMSegment::unlink(s);
    (void)shm::SHMServer::unlink(s);
    (void)shm::SHMPublisher<int>::unlink(s);
  }
  operator std::string_view() const { return s; } // NOLINT(google-explicit-constructor)
  static inline int count = 0;
};
std::span<const std::byte> bytes(std::string_view s) { return std::as_bytes(std::span(s)); }

struct Loop {
  Dispatcher d;
  std::jthread t;
  explicit Loop(size_t n = 1, std::chrono::nanoseconds busy = 0ns) : d(n) {
    d.set_busy_poll(busy);
    t = std::jthread([this] { d.run(); });
  }
  ~Loop() { d.stop(); }
};
template <typename Pred>
bool eventually(Pred p) {
  for (const auto end = std::chrono::steady_clock::now() + 20s; std::chrono::steady_clock::now() < end;) {
    if (p()) return true;
    std::this_thread::sleep_for(100us);
  }
  return p();
}
struct Ends {
  int a = -1;
  int b = -1;
  Ends() {
    std::array<int, 2> e{};
    EXPECT_EQ(::socketpair(AF_UNIX, SOCK_STREAM, 0, e.data()), 0);
    a = e[0];
    b = e[1];
    for (const int fd : e) EXPECT_EQ(net::set_nonblock_cloexec(fd), 0);
  }
  Ends(const Ends &) = delete;
  Ends &operator=(const Ends &) = delete;
  ~Ends() {
    ::close(a);
    ::close(b);
  }
};

} // namespace

// ─── What own classes need not have ──────────────────────────────────────────

TEST(OwnClasses, AReactorThatOnlyPosts) {
  struct Own final : Reactor {
    std::vector<PostCallback> posted;
    int removed = 0;
    Result<void> register_event(int, EventType, EventCallback) override { return {}; }
    Result<void> unregister_event(int, EventType) override { return ++removed, Result<void>(); }
    Result<int> register_timer(int, EventCallback) override { return 1; }
    Result<void> unregister_timer(int) override { return {}; }
    Result<void> register_signal(int, EventCallback) override { return {}; }
    Result<void> unregister_signal(int) override { return {}; }
    Result<int> poll(int) override {
      for (auto &f : std::exchange(posted, {})) f();
      return 0;
    }
    void stop() override {}
    [[nodiscard]] bool is_running() const override { return true; }
    void post(PostCallback f) override { posted.push_back(std::move(f)); }
    void set_busy_poll(std::chrono::nanoseconds) noexcept override {}
    void add_poller(Poller *) noexcept override {}
    void remove_poller(Poller *) noexcept override {}
  } own;
  struct Note : Reactor::Soon {
    int ran = 0;
    Note() {
      run_ = [](Soon *s) { ++static_cast<Note *>(s)->ran; };
    }
  };
  std::array<Note, 4> n;
  own.run_soon(&n[0]);
  own.run_next_turn(&n[1]);
  own.run_soon_from_any(&n[2]);
  own.run_soon(&n[3]);
  own.cancel_soon(&n[3]);
  (void)own.poll(0);
  EXPECT_EQ(n[0].ran, 1);
  EXPECT_EQ(n[1].ran, 1);
  EXPECT_EQ(n[2].ran, 1);
  EXPECT_EQ(n[3].ran, 0);
  Reactor &r = own;
  EXPECT_EQ(r.last_look(), 0U);
  EXPECT_FALSE(r.prefers_to_look());
  r.forget(5);
  EXPECT_EQ(own.removed, 2);
}

TEST(OwnClasses, AReactorOfThisPlatform) {
  const PlatformReactor mine;
#ifdef __linux__
  EXPECT_EQ(mine.name(), "epoll");
#else
  EXPECT_EQ(mine.name(), "kqueue");
#endif
}

TEST(OwnClasses, AReactorOnTheCommonBase) {
  struct Mine final : ReactorBase {
    Mine() : ReactorBase(true) { has_finished_ = true; }
    ~Mine() override { shutdown(); }
    std::error_code arm(const Request &, uint8_t &) override { return {}; }
    void disarm(int, Side, uint8_t, uint32_t) override {}
    int wait(int64_t) override { return 0; }
    void wake() noexcept override {}
  } mine;
  int ran = 0;
  mine.post([&] { ++ran; });
  EXPECT_TRUE(mine.poll(0));
  EXPECT_EQ(ran, 1);
}

TEST(OwnClasses, ATransport) {
  struct Own final : ITransport {
    Step<Result<size_t>> read(std::span<std::byte>) override { return Result<size_t>(0); }
    Step<Result<size_t>> write(std::span<const std::byte> b) override { return Result<size_t>(b.size()); }
    Step<Result<void>> handshake() override { return Result<void>(); }
    Step<Result<void>> close() override { return Result<void>(); }
  } own;
  ITransport &t = own;
  EXPECT_EQ(t.try_read({}).error(), std::errc::operation_not_supported);
  EXPECT_TRUE(t.is_quiet());
  t.leave_reactor();
  EXPECT_EQ(t.negotiated_protocol(), "");
  EXPECT_EQ(t.peer_certificate_fingerprint(), "");
}

TEST(OwnClasses, ADatabase) {
  using namespace db;
  struct Rows final : IResultSet {
    Step<const IRow *> next() override { return nullptr; }
    [[nodiscard]] uint64_t affected_rows() const noexcept override { return 0; }
    [[nodiscard]] uint64_t last_insert_id() const noexcept override { return 0; }
  };
  struct Session final : IConnection {
    [[nodiscard]] ConnectionState state() const noexcept override { return ConnectionState::Idle; }
    Step<Result<std::unique_ptr<IStatement>>> prepare(std::string_view) override { return std::unexpected(std::error_code()); }
    Step<Result<std::unique_ptr<IResultSet>>> query(std::string_view, std::span<const Value>) override { return std::unexpected(std::error_code()); }
    Step<Result<std::unique_ptr<ITransaction>>> begin(IsolationLevel) override { return std::unexpected(std::error_code()); }
    Step<Result<void>> close() override { return Result<void>(); }
    Step<bool> ping() override { return true; }
  };
  struct Pool final : IConnectionPool {
    Step<Result<std::unique_ptr<IConnection>>> acquire() override { return std::unexpected(std::error_code()); }
    [[nodiscard]] size_t active_count() const noexcept override { return 0; }
    [[nodiscard]] size_t idle_count() const noexcept override { return 0; }
    [[nodiscard]] size_t max_size() const noexcept override { return 0; }
    Task<void> drain() override { co_return; }
  };
  struct Driver final : IDBDriver {
    [[nodiscard]] std::string_view driver_name() const noexcept override { return "own"; }
    Step<Result<std::unique_ptr<IConnectionPool>>> pool(std::string_view, PoolConfig) override { return Result<std::unique_ptr<IConnectionPool>>(std::make_unique<Pool>()); }
    [[nodiscard]] bool accepts(std::string_view) const noexcept override { return true; }
  };
  const std::unique_ptr<IDBDriver> d = std::make_unique<Driver>();
  auto pool = d->pool("own:", {});
  ASSERT_TRUE(pool.await_ready());
  const auto p = pool.await_resume();
  ASSERT_TRUE(p);
  std::unique_ptr<IConnection> s = std::make_unique<Session>();
  EXPECT_EQ(s->error_message(), "");
  s->rest();
  (*p)->return_connection(std::move(s));
  const std::unique_ptr<IResultSet> r = std::make_unique<Rows>();
  EXPECT_FALSE(r->error());
  EXPECT_TRUE(Null{} == Null{});
}

TEST(OwnClasses, Exporters) {
  struct Metrics final : tracing::IMetricsExporter {
    void gauge(std::string_view, double, std::string_view) override {}
    void counter(std::string_view, double, std::string_view) override {}
    void histogram(std::string_view, double, std::string_view) override {}
  } metrics;
  metrics.flush();
  struct Sink final : tracing::ILogSink {
    void write(const tracing::TraceLogRecord &) noexcept override {}
  } sink;
  sink.flush();
  tracing::NoopSpanExporter nobody;
  nobody.take_span({});
  std::string sent;
  {
    tracing::OtlpHttpExporter to([&](std::string_view body) { sent = body; });
    to.export_span({});
  }
  EXPECT_NE(sent.find("qbuem-service"), std::string::npos);
}

TEST(OwnClasses, AnEncoderAndAStream) {
  struct Same final : middleware::IBodyEncoder {
    bool encode(std::string_view s, std::string &d) noexcept override { return d = s, true; }
    [[nodiscard]] std::string_view encoding_name() const noexcept override { return "same"; }
    [[nodiscard]] std::string_view accept_token() const noexcept override { return "same"; }
  };
  const std::unique_ptr<middleware::IBodyEncoder> e = std::make_unique<Same>();
  EXPECT_EQ(e->accept_token(), "same");
  struct Body final : RequestStream {
    bool complete = false;
    Step<std::string_view> read() override { return std::string_view(); }
    [[nodiscard]] bool is_complete() const noexcept override { return complete; }
  } body;
  RequestStream &b = body;
  EXPECT_FALSE(b.has_arrived());
  body.complete = true;
  EXPECT_TRUE(b.has_arrived());
}

// ─── Accessors ───────────────────────────────────────────────────────────────

TEST(Accessors, OfAllKinds) {
  const ErasureCoder c(5, 3);
  EXPECT_EQ(c.k(), 5);
  EXPECT_EQ(c.m(), 3);
  EXPECT_EQ(backoff::fixed(7ms)(3), 7ms);
  EXPECT_EQ(accel::Budget(1000).limit(), 1000U);
  EXPECT_TRUE(Context().empty());
  EXPECT_FALSE(Context().put(1).empty());
  EXPECT_EQ(http::TemplateEngine().compile("a {{b}} c").segment_count(), 3U);
  EXPECT_EQ(std::string(no_result().error().category().name()), "qbuem.no_result");
  EXPECT_EQ(no_result().error().message(), "nothing to pass on");
  const uint64_t before = detail::Ticks::of_steady_clock();
  EXPECT_LE(before, detail::Ticks::of_steady_clock());
  ErrorBudgetTracker slo(SloConfig{}, "action");
  slo.record_success(5us);
  const auto counts = slo.histogram().bucket_counts();
  EXPECT_EQ(std::accumulate(counts.begin(), counts.end(), uint64_t{0}), 1U);
}

TEST(Accessors, OfAParser) {
  HttpParser p;
  Request r;
  EXPECT_EQ(p.state(), HttpParser::State::Head);
  ASSERT_TRUE(p.parse("POST / HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n3\r\nabc\r\n0\r\n\r\n", r));
  EXPECT_EQ(p.state(), HttpParser::State::Complete);
  EXPECT_EQ(p.take_chunked_body(), "abc");
}

TEST(Accessors, OfASpan) {
  const tracing::SpanAttributes a{{"one", "1"}, {"two", "2"}};
  auto at = a.begin();
  EXPECT_EQ((*at++).key, "one");
  EXPECT_EQ((*at).key, "two");
}

TEST(Accessors, AttributesOfARequestAreReplaced) {
  const Request r;
  r.set_attribute("User", "a");
  r.set_attribute("uSER", "b");
  EXPECT_EQ(r.attribute("user"), "b");
}

TEST(Accessors, HashesAndCiphers) {
  crypto::Sha256Context h(crypto::Sha256Context::Variant::SHA224);
  h.update("something else");
  h.reset();
  h.update("abc");
  EXPECT_EQ(h.finalize(), crypto::sha256("abc"));
  // More than a block at a time, after a part of one.
  crypto::ChaCha20Key key{};
  crypto::ChaCha20Nonce nonce{};
  key[3] = 9;
  std::vector<uint8_t> all(1000);
  for (size_t i = 0; i < all.size(); ++i) all[i] = static_cast<uint8_t>(i);
  auto parts = all;
  crypto::chacha20_xor(key, nonce, 0, all);
  crypto::ChaCha20 c(key, nonce);
  size_t at = 0;
  for (const size_t n : {10U, 300U, 64U, 1U, 625U}) {
    c.xor_into(std::span(parts).subspan(at, n));
    at += n;
  }
  ASSERT_EQ(at, all.size());
  EXPECT_EQ(parts, all);
}

TEST(Accessors, KeysMoveWithTheirVerifier) {
  std::vector<uint8_t> n(256, 0xAB);
  middleware::Rs256JwtVerifier a(n, {1, 0, 1});
  middleware::Rs256JwtVerifier b(std::move(a));
  EXPECT_FALSE(b.verify("a.b.c"));
}

TEST(Accessors, FramesInPlace) {
  codec::LengthPrefixedViewCodec c;
  std::array<iovec, 2> v{};
  ASSERT_EQ(c.encode({.payload = bytes("text")}, v.data(), 2, nullptr), 2U);
  EXPECT_EQ(static_cast<uint8_t *>(v[0].iov_base)[3], 4);
  EXPECT_EQ(v[1].iov_len, 4U);
  c.reset();
}

TEST(Accessors, APathOfAnyLength) {
  Response r;
  middleware::serve_file("/" + std::string(5000, 'x'), r);
  EXPECT_EQ(r.status_code(), 404);
}

// ─── Logs ────────────────────────────────────────────────────────────────────

TEST(Logs, IntoAFile) {
  std::FILE *f = std::tmpfile();
  ASSERT_NE(f, nullptr);
  {
    Logger log({.out = f});
    log.info("text {}", 5);
  }
  std::rewind(f);
  std::array<char, 200> line{};
  ASSERT_NE(std::fgets(line.data(), line.size(), f), nullptr);
  EXPECT_NE(std::string(line.data()).find("text 5"), std::string::npos);
  std::fclose(f);
  testing::capture_stderr();
  {
    Logger log;
    log.warn("to stderr");
  }
  EXPECT_NE(testing::captured_stderr().find("to stderr"), std::string::npos);
}

TEST(Logs, OfAnApp) {
  std::FILE *f = std::tmpfile();
  ASSERT_NE(f, nullptr);
  {
    AsyncLogger log(16, f);
    log.start();
    const auto each = log.make_callback();
    each("GET", "/path", 200, 12);
  }
  std::rewind(f);
  std::array<char, 200> line{};
  ASSERT_NE(std::fgets(line.data(), line.size(), f), nullptr);
  EXPECT_NE(std::string(line.data()).find("/path"), std::string::npos);
  std::fclose(f);
}

// ─── Without a reactor ───────────────────────────────────────────────────────

TEST(WithoutAReactor, CallsAreMadeAtOnce) {
  const Ends e;
  std::array<char, 8> in{};
  bool done = false;
  auto t = [](const Ends &s, std::array<char, 8> &to, bool &d) -> Task<void> {
    // More often than is done in a row on a reactor.
    for (int i = 0; i < 3 * detail::kMaxImmediateIo; ++i) {
      if (const IoResult sent = co_await async_send(s.a, "ab", 2); sent.value != 2) co_return;
      if (const IoResult got = co_await async_recv(s.b, to.data(), to.size()); got.value != 2) co_return;
    }
    if (co_await AsyncWrite{s.a, "cd", 2} != 2) co_return;
    if (co_await AsyncRead{s.b, to.data(), to.size()} != 2) co_return;
    (void)co_await async_send(s.a, "e", 1);
    const IoResult one = co_await async_when_ready<EventType::Read>(s.b, [&](int fd) { return ::read(fd, to.data() + 2, 1); });
    d = one.value == 1;
  }(e, in, done);
  (void)t.resume();
  EXPECT_TRUE(done);
  EXPECT_EQ(std::string(in.data(), 3), "cde");
  detail::t_immediate_io = 0;
}

TEST(WithoutAReactor, StreamsAndFiles) {
  std::array<int, 2> ends{};
  ASSERT_EQ(::socketpair(AF_UNIX, SOCK_STREAM, 0, ends.data()), 0);
  for (const int fd : ends) ASSERT_EQ(net::set_nonblock_cloexec(fd), 0);
  int rounds = 0;
  auto t = [](TcpStream a, TcpStream b, int &n) -> Task<void> {
    std::array<std::byte, 4> to{};
    for (; n < 3 * detail::kMaxImmediateIo; ++n) {
      const auto sent = co_await a.write(bytes("xy"));
      const auto got = co_await b.read(to);
      if (!sent || !got || *got != 2) co_return;
    }
    a.leave_reactor();
  }(TcpStream(ends[0]), TcpStream(ends[1]), rounds);
  (void)t.resume();
  EXPECT_EQ(rounds, 3 * detail::kMaxImmediateIo);
  detail::t_immediate_io = 0;

  std::string got;
  const std::string path = testing::TempDir() + "seldom" + std::to_string(::getpid());
  std::atomic<bool> over{false}; // it ends in a thread of the pool
  auto file = [](const std::string &p, std::string &to, std::atomic<bool> &end) -> Task<void> {
    struct AtTheEnd {
      std::atomic<bool> &flag;
      ~AtTheEnd() { flag = true; }
    } const at_the_end{end};
    auto f = co_await AsyncFile::open(p, O_RDWR | O_CREAT | O_TRUNC);
    if (!f) co_return;
    (void)co_await f->write_at(bytes("in a file"), 0);
    std::array<std::byte, 20> in{};
    const auto n = co_await f->read_at(in, 0);
    if (n) to.assign(reinterpret_cast<const char *>(in.data()), *n);
  }(path, got, over);
  const auto handle = file.handle;
  file.detach(); // it goes with its end, in that thread
  handle.resume();
  EXPECT_TRUE(eventually([&] { return over.load(); }));
  EXPECT_EQ(got, "in a file");
  ::unlink(path.c_str());
}

TEST(WithoutAReactor, AStreamLeavesTheOneItHad) {
  Loop l;
  std::atomic<int> got{0};
  std::array<int, 2> ends{};
  ASSERT_EQ(::socketpair(AF_UNIX, SOCK_STREAM, 0, ends.data()), 0);
  for (const int fd : ends) ASSERT_EQ(net::set_nonblock_cloexec(fd), 0);
  l.d.spawn([](TcpStream a, TcpStream b, std::atomic<int> &n) -> Task<void> {
    std::array<std::byte, 4> to{};
    for (int i = 0; i < 2; ++i) {
      (void)co_await a.write(bytes("xy"));
      (void)co_await b.read(to);
      b.leave_reactor();
    }
    n = 1;
  }(TcpStream(ends[0]), TcpStream(ends[1]), got));
  EXPECT_TRUE(eventually([&] { return got == 1; }));
}

TEST(WithoutAReactor, AllWhoWaitForAChannelGoOnWhenItCloses) {
  AsyncChannel<int> c(4);
  int ended = 0;
  std::vector<Task<void>> all;
  for (int i = 0; i < 5; ++i) {
    all.push_back([](AsyncChannel<int> &from, int &n) -> Task<void> {
      while (co_await from.recv()) {}
      ++n;
    }(c, ended));
    (void)all.back().resume();
  }
  EXPECT_EQ(ended, 0);
  c.close();
  EXPECT_EQ(ended, 5);
}

// ─── Shared memory ───────────────────────────────────────────────────────────

TEST(SharedMemory, MessagesAndAnswersAreReplaced) {
  const Name name;
  auto out = *shm::SHMSender::create(name, 256);
  auto in = *shm::SHMReceiver::open(name);
  ASSERT_TRUE(out->try_send("one"));
  auto m = in->try_recv();
  ASSERT_TRUE(m);
  shm::SHMReceiver::Message other(std::move(*m));
  *m = std::move(other);
  EXPECT_EQ(m->text(), "one");
  m.reset();
  EXPECT_FALSE(in->try_recv());

  const Name calls;
  auto s = *shm::SHMServer::create(calls, {.calls = 3, .max_request = 32, .max_response = 32});
  auto c = *shm::SHMClient::open(calls);
  std::jthread serves([&] {
    // Writes where the answer will lie, or refuses.
    auto t = s->serve([](std::string_view q, std::span<std::byte> to) -> Result<size_t> {
      if (q == "no") return std::unexpected(std::make_error_code(std::errc::permission_denied));
      std::memcpy(to.data(), q.data(), q.size());
      return q.size();
    });
    (void)t.resume();
  });
  auto asks = [](shm::SHMClient &from) -> Task<void> {
    auto a = co_await from.call("a");
    auto b = co_await from.call("bb");
    EXPECT_TRUE(a && b);
    if (!a || !b) co_return;
    *a = std::move(*b);
    EXPECT_EQ(a->text(), "bb");
    const auto no = co_await from.call("no");
    EXPECT_FALSE(no);
    if (!no) EXPECT_EQ(no.error(), std::errc::permission_denied);
  }(*c);
  (void)asks.resume();
  EXPECT_TRUE(asks.handle.done());
  s->stop();
}

// The one before was killed after it wrote a message, and before it counted it.
TEST(SharedMemory, ASenderGoesOnBehindTheLastMessage) {
  const Name name;
  auto in = [&] {
    auto first = *shm::SHMSender::create(name, 256);
    return *shm::SHMReceiver::open(name);
  }();
  const auto seg = *shm::SHMSegment::open(name);
  auto &h = *static_cast<shm::SHMBytesHeader *>(seg.base());
  const std::string text(60, 'x');
  for (int i = 0; i < 40; ++i) { // so it happens in every place, also at the end of the memory
    const uint64_t before = h.tail;
    {
      auto dies = *shm::SHMSender::create(name, 256);
      ASSERT_TRUE(dies->try_send(text));
    }
    h.tail = before;
    auto next = *shm::SHMSender::create(name, 256);
    ASSERT_TRUE(next->try_send("next"));
    auto m = in->try_recv();
    ASSERT_TRUE(m);
    EXPECT_EQ(m->text(), text);
    m.reset();
    m = in->try_recv();
    ASSERT_TRUE(m);
    EXPECT_EQ(m->text(), "next");
  }
}

TEST(SharedMemory, SlotsAreCopiedWordByWordToo) { // as they are under ThreadSanitizer
  struct Large {
    std::array<char, 101> text{};
  } in;
  for (size_t i = 0; i < in.text.size(); ++i) in.text[i] = static_cast<char>(i);
  const auto slot = std::make_unique<shm::detail::BroadcastSlot<Large, false>>();
  slot->write(in);
  Large out;
  slot->read(out);
  EXPECT_EQ(in.text, out.text);
}

TEST(SharedMemory, TheLatestWhileMoreArrive) {
  const Name name;
  auto p = *shm::SHMPublisher<int>::create(name, 1024);
  auto s = *shm::SHMSubscriber<int>::open(name);
  std::jthread sends([&](const std::stop_token &stop) {
    for (int i = 1; !stop.stop_requested(); ++i) p->publish(i);
  });
  int last = 0;
  for (const auto end = std::chrono::steady_clock::now() + 200ms; std::chrono::steady_clock::now() < end;)
    if (const auto v = s->try_recv_latest()) {
      ASSERT_GT(*v, last);
      last = *v;
    }
  EXPECT_GT(last, 0);
}

TEST(SharedMemory, WaitersThatAreDestroyedWhenTheyAreAboutToGoOn) {
  const Name one;
  const Name two;
  auto a = *shm::SHMChannel<int>::open_or_create(one, 4);
  auto b = *shm::SHMChannel<int>::open_or_create(two, 4);
  const auto r = make_reactor();
  Reactor::set_current(r.get());
  std::array<std::unique_ptr<Task<void>>, 2> t;
  int went_on = 0;
  const auto waits = [](shm::SHMChannel<int> &c, std::unique_ptr<Task<void>> &other, int &n) -> Task<void> {
    (void)co_await c.recv();
    ++n;
    other.reset();
  };
  t[0] = std::make_unique<Task<void>>(waits(*a, t[1], went_on));
  t[1] = std::make_unique<Task<void>>(waits(*b, t[0], went_on));
  for (auto &x : t) x->handle.resume();
  // Both see their message in the same turn, and the first one ends the other.
  ASSERT_TRUE(a->try_send(1));
  ASSERT_TRUE(b->try_send(1));
  for (int i = 0; i < 5; ++i) (void)r->poll(0);
  EXPECT_EQ(went_on, 1);
  for (auto &x : t) x.reset();

  // One that has had its turn, and lets others have theirs.
  detail::t_immediate_io = detail::kMaxImmediateIo;
  t[0] = std::make_unique<Task<void>>(waits(*a, t[1], went_on));
  t[0]->handle.resume();
  t[0].reset();
  detail::t_immediate_io = 0;
  (void)r->poll(0);
  EXPECT_EQ(went_on, 1);
  Reactor::set_current(nullptr);
}

// ─── At the same time ────────────────────────────────────────────────────────

// There are four places. Four keys have to be counted exactly, however they begin; with more it only has to end well.
TEST(AtTheSameTime, KeysThatTakeEachOthersPlace) {
  const auto worth = [](uint64_t v) { return v; };
  for (const int keys : {4, 64}) {
    for (int round = 0; round < (keys == 4 ? 300 : 3); ++round) {
      const int each = keys == 4 ? 25 : 5000;
      middleware::detail::CounterTable table(1);
      std::atomic<int> ready{0};
      {
        std::vector<std::jthread> threads;
        for (int t = 0; t < 4; ++t)
          threads.emplace_back([&, t] {
            for (++ready; ready < 4;) std::this_thread::yield();
            for (int i = 0; i < each; ++i)
              for (int k = 0; k < keys; ++k) table.update("key" + std::to_string((k + t) % keys), [](uint64_t old) { return old + 1; }, worth);
          });
      }
      if (keys != 4) continue;
      for (int k = 0; k < keys; ++k) {
        uint64_t n = 0;
        table.update("key" + std::to_string(k), [&](uint64_t old) { return n = old; }, worth);
        ASSERT_EQ(n, 4U * static_cast<uint64_t>(each)) << "key" << k << " in round " << round;
      }
    }
  }
}

TEST(AtTheSameTime, ManyTakeSeveralFromAChannel) {
  AsyncChannel<int> c(4);
  constexpr int kMost = 200'000;
  // With many more threads than processors each four items can take some milliseconds. So it ends after a time as well.
  const auto end = std::chrono::steady_clock::now() + 2s;
  std::atomic<int64_t> sum{0};
  std::atomic<int> got{0};
  std::atomic<bool> over{false};
  int sent = 0;
  {
    std::vector<std::jthread> threads;
    for (int k = 0; k < 4; ++k)
      threads.emplace_back([&] {
        while (!over) {
          int n = 0;
          c.try_recv_each(3, [&](int &&v) {
            sum += v;
            ++n;
          });
          got += n;
          if (n == 0) std::this_thread::yield();
        }
      });
    while (sent < kMost && std::chrono::steady_clock::now() < end) {
      if (c.try_send(sent + 1)) ++sent;
      else std::this_thread::yield();
    }
    EXPECT_TRUE(eventually([&] { return got.load() >= sent; })) << got << " of " << sent << " have arrived";
    over = true;
  }
  EXPECT_GT(sent, 0);
  EXPECT_EQ(got, sent);
  EXPECT_EQ(sum, int64_t{sent} * (sent + 1) / 2);
}

TEST(AtTheSameTime, TheLastWorkerLeavesWhileSomebodyLooks) {
  Loop l(1, 1ms);
  for (int i = 0; i < 200; ++i) {
    detail::WorkerCount count;
    count.enter();
    std::atomic<bool> done{false};
    std::atomic<bool> waits{false};
    l.d.spawn([](detail::WorkerCount &c, std::atomic<bool> &w, std::atomic<bool> &d) -> Task<void> {
      c.enter(); // the first time shows it that others wake it
      c.leave();
      w = true;
      co_await c.idle();
      c.enter();
      std::thread([&c] { c.leave(); }).join();
      co_await c.idle();
      d = true;
    }(count, waits, done));
    while (!waits) std::this_thread::yield();
    count.leave();
    ASSERT_TRUE(eventually([&] { return done.load(); }));
    // Again, by the same list.
    count.enter();
    done = false;
    l.d.spawn([](detail::WorkerCount &c, std::atomic<bool> &d) -> Task<void> {
      co_await c.idle();
      d = true;
    }(count, done));
    std::this_thread::sleep_for(100us);
    count.leave();
    ASSERT_TRUE(eventually([&] { return done.load(); }));
    bool settled = false; // nobody is in `count` any more
    std::promise<void> p;
    l.d.post([&] { settled = true, p.set_value(); });
    p.get_future().wait();
    ASSERT_TRUE(settled);
  }
}

// ─── Exceptions ──────────────────────────────────────────────────────────────

TEST(Exceptions, OfStagesThatAreCoroutines) {
  Loop l;
  std::atomic<int> errors{0};
  const auto note = [&](std::error_code e, const Context &) { errors += e == std::errc::state_not_recoverable ? 1 : 100; };
  const auto throws = [](int, ActionEnv) -> Task<Result<int>> {
    co_await sleep(1);
    throw 42; // NOLINT(misc-throw-by-value-catch-by-reference,hicpp-exception-baseclass)
  };
  DynamicPipeline<int> d({.on_error = note});
  d.add_stage("throws", throws);
  d.start(l.d);
  EXPECT_TRUE(d.try_push(1));
  EXPECT_TRUE(eventually([&] { return errors == 1; }));

  PipelineGraph<int> g;
  g.node("throws", throws).source("throws").sink("throws").on_error(note);
  ASSERT_TRUE(g.start(l.d));
  EXPECT_TRUE(g.try_push(1));
  EXPECT_TRUE(eventually([&] { return errors == 2; }));

  ScatterGatherAction<int, int, int, int> s([](int) -> std::vector<int> { throw 42; }, // NOLINT(hicpp-exception-baseclass)
                                            [](int v, ActionEnv) -> Task<Result<int>> { co_return v; },
                                            [](int v, const std::vector<int> &) { return v; }, {.on_error = note});
  s.start(l.d);
  EXPECT_TRUE(s.try_push(1));
  EXPECT_TRUE(eventually([&] { return errors == 3; }));
  d.stop();
  g.stop();
  s.stop();
  l.d.stop();
}

TEST(Exceptions, OfAHandlerThatCannotBeMade) {
  static std::atomic<int> told{0};
  told = 0;
  set_unhandled_exception_handler([](const std::exception_ptr &) { ++told; });
  using Frame = codec::LengthPrefixedFrame;
  const auto factory = []() -> std::unique_ptr<IConnectionHandler<Frame>> { throw std::runtime_error("no"); };
  AcceptLoop<Frame, decltype(factory)> loop({.addr = *SocketAddr::from_ipv4("127.0.0.1", 0),
                                             .factory = factory,
                                             .codec = [] { return std::make_unique<codec::LengthPrefixedCodec>(); }});
  Loop l;
  std::atomic<bool> ended{false};
  l.d.spawn([](decltype(loop) &a, std::atomic<bool> &e) -> Task<void> {
    (void)co_await a.run();
    e = true;
  }(loop, ended));
  ASSERT_TRUE(eventually([&] { return loop.port() != 0; }));
  const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  sockaddr_storage to{};
  socklen_t n{};
  ASSERT_TRUE(SocketAddr::from_ipv4("127.0.0.1", loop.port())->to_sockaddr(to, n));
  ASSERT_EQ(::connect(fd, reinterpret_cast<sockaddr *>(&to), n), 0);
  char c = 0;
  EXPECT_LE(::read(fd, &c, 1), 0) << "it is closed";
  ::close(fd);
  EXPECT_EQ(told, 1);
  loop.stop();
  EXPECT_TRUE(eventually([&] { return ended.load(); }));
  set_unhandled_exception_handler(nullptr);
}
