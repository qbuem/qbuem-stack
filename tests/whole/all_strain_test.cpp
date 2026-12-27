/**
 * @file all_strain_test.cpp
 * @brief The same three questions for every part of the library.
 *
 * - An own callback throws: does everything else go on?
 * - A time limit is "for ever", so that now + limit does not fit into a number: does it never end, instead of at once?
 * - Work never runs out: do the timers and the other connections of the thread have their turn?
 *
 * tests/msg/msg_strain_test.cpp and tests/pipeline/pipeline_strain_test.cpp ask more about those two.
 */

#include "test.hpp"

#include <qbuem/core/logger.hpp>
#include <qbuem/core/micro_ticker.hpp>
#include <qbuem/core/tick_loop.hpp>
#include <qbuem/core/timer_wheel.hpp>
#include <qbuem/db/connection_pool.hpp>
#include <qbuem/db/smart_cache.hpp>
#include <qbuem/http/fetch.hpp>
#include <qbuem/io/async_file.hpp>
#include <qbuem/net/acceptor.hpp>
#include <qbuem/net/rudp_socket.hpp>
#include <qbuem/pipeline/batch_action.hpp>
#include <qbuem/pipeline/canary.hpp>
#include <qbuem/pipeline/checkpoint.hpp>
#include <qbuem/pipeline/circuit_breaker.hpp>
#include <qbuem/pipeline/dead_letter.hpp>
#include <qbuem/pipeline/dynamic_pipeline.hpp>
#include <qbuem/pipeline/event_actions.hpp>
#include <qbuem/pipeline/idempotency.hpp>
#include <qbuem/pipeline/message_bus.hpp>
#include <qbuem/pipeline/service_registry.hpp>
#include <qbuem/pipeline/static_pipeline.hpp>
#include <qbuem/qbuem_stack.hpp>
#include <qbuem/server/ws_server.hpp>
#include <qbuem/shm/shm_broadcast.hpp>
#include <qbuem/shm/shm_call.hpp>
#include <qbuem/shm/shm_channel.hpp>
#include <qbuem/tracing/otlp_exporter.hpp>

#include <arpa/inet.h>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <fcntl.h>
#include <memory>
#include <netinet/in.h>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <vector>

using namespace qbuem;
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

namespace {

constexpr auto kForEver = std::chrono::milliseconds::max();

struct Loop {
  Dispatcher d{1};
  std::stop_source over; ///< For what would never end.
  std::thread t{[this] { d.run(); }};
  ~Loop() {
    over.request_stop();
    d.drain(5s);
    d.stop();
    t.join();
  }
};

/// Counts what is reported, instead of a line on stderr.
struct Reports {
  std::shared_ptr<std::atomic<int>> n = std::make_shared<std::atomic<int>>(0);
  Reports() {
    set_unhandled_exception_handler([n = n](const std::exception_ptr &) { ++*n; });
  }
  Reports(const Reports &) = delete;
  Reports &operator=(const Reports &) = delete;
  ~Reports() { set_unhandled_exception_handler(nullptr); }
};

[[noreturn]] void mistake() { throw std::runtime_error("the program's own mistake"); }
std::error_code bad() { return std::make_error_code(std::errc::io_error); }

template <typename F>
bool until(F f, std::chrono::seconds limit = 30s) {
  for (const auto end = Clock::now() + limit; Clock::now() < end; std::this_thread::sleep_for(1ms))
    if (f()) return true;
  return f();
}
void burn(std::chrono::microseconds t) {
  for (const auto end = Clock::now() + t; Clock::now() < end;) {}
}
double cpu_seconds() { return static_cast<double>(std::clock()) / CLOCKS_PER_SEC; }

Result<int> only_even(int v) {
  if (v % 2 != 0) return std::unexpected(bad());
  return v;
}
template <typename Out>
int results(const Out &out, int wanted) {
  int got = 0;
  until([&] {
    while (out->try_recv()) ++got;
    return got >= wanted;
  });
  return got;
}

int dial(uint16_t port) {
  const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  sockaddr_in a{};
  a.sin_family = AF_INET;
  a.sin_port = htons(port);
  a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  if (::connect(fd, reinterpret_cast<sockaddr *>(&a), sizeof(a)) != 0) {
    ::close(fd);
    return -1;
  }
  net::no_sigpipe(fd);
  const timeval t{.tv_sec = 0, .tv_usec = 200'000};
  ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &t, sizeof(t));
  ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &t, sizeof(t));
  return fd;
}
bool put(int fd, std::string_view s) {
  while (!s.empty()) {
    const ssize_t n = ::send(fd, s.data(), s.size(), detail::kNoSignal);
    if (n < 0) return false;
    s.remove_prefix(static_cast<size_t>(n));
  }
  return true;
}
/// What comes until it holds `what`, or for five seconds.
std::string get(int fd, std::string_view what) {
  std::string all;
  std::array<char, 4096> b{};
  for (const auto end = Clock::now() + 5s; Clock::now() < end && !all.contains(what);) {
    const ssize_t n = ::recv(fd, b.data(), b.size(), 0);
    if (n == 0) break;
    if (n > 0) all.append(b.data(), static_cast<size_t>(n));
  }
  return all;
}
std::string times(std::string_view s, int n) {
  std::string all;
  for (int i = 0; i < n; ++i) all += s;
  return all;
}

constexpr std::string_view kGet = "GET / HTTP/1.1\r\nHost: a\r\n\r\n";
constexpr std::string_view kUpgrade = "GET /ws HTTP/1.1\r\nHost: a\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                                      "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n\r\n";
/// A text message "a".
constexpr std::string_view kFrame("\x81\x81\0\0\0\0a", 7);

struct Server {
  App app{1};
  std::thread t;
  template <typename F>
  explicit Server(F set) {
    app.get("/", [](const Request &, Response &r) { r.body("x"); });
    set(app);
    t = std::thread([this] { (void)app.listen(0); });
    EXPECT_TRUE(until([this] { return app.port() != 0; }));
  }
  Server(const Server &) = delete;
  Server &operator=(const Server &) = delete;
  ~Server() {
    app.stop();
    t.join();
  }
  /// Does it still answer?
  bool answers() {
    const int fd = dial(app.port());
    put(fd, kGet);
    const bool yes = get(fd, "\r\n\r\nx").starts_with("HTTP/1.1 200");
    ::close(fd);
    return yes;
  }
};

// ─── A callback that throws ──────────────────────────────────────────────────

TEST(Throwing, PipelinesGoOn) {
  const Reports reports;
  const auto on_error = [](std::error_code, const Context &) { mistake(); };
  Loop l;
  {
    auto p = PipelineBuilder<int, int>().add<int>(only_even, ActionConfig{.on_error = on_error}).build();
    p.start(l.d);
    for (int i = 0; i < 10; ++i) EXPECT_TRUE(p.try_push(i));
    EXPECT_EQ(results(p.output(), 5), 5);
  }
  {
    DynamicPipelineConfig c;
    c.on_error = on_error;
    DynamicPipeline<int> p(c);
    p.add_stage("a", only_even);
    p.start(l.d);
    for (int i = 0; i < 10; ++i) EXPECT_TRUE(p.try_push(i));
    EXPECT_EQ(results(p.output(), 5), 5);
  }
  EXPECT_EQ(*reports.n, 10);
}

TEST(Throwing, Observers) {
  struct Observer : PipelineObserver {
    void on_error(std::string_view, std::error_code) override { mistake(); }
    void on_item_start(std::string_view, uint64_t id) override {
      if (id == 3) mistake();
    }
  };
  const Reports reports;
  Loop l;
  auto p = PipelineBuilder<int, int>().add<int>(only_even, ActionConfig{.observer = std::make_shared<Observer>()}).build();
  p.start(l.d);
  for (int i = 0; i < 10; ++i) EXPECT_TRUE(p.try_push(i));
  EXPECT_EQ(results(p.output(), 5), 5);
}

TEST(Throwing, BatchesAndScatter) {
  const Reports reports;
  const auto on_error = [](std::error_code, const Context &) { mistake(); };
  Loop l;
  BatchAction<int, int> batches([n = 0](std::vector<int> v, ActionEnv) mutable -> Task<Result<std::vector<int>>> {
    if (n++ == 0) co_return std::unexpected(bad());
    co_return v;
  }, {.max_batch_size = 2, .max_wait_ms = 1000, .on_error = on_error});
  auto out = std::make_shared<AsyncChannel<ContextualItem<int>>>(64);
  batches.start(l.d, out);
  for (int i = 0; i < 4; ++i) EXPECT_TRUE(batches.try_push(i));
  EXPECT_EQ(results(out, 2), 2);

  ScatterGatherAction<int, int, int, int> scatter([](int v) { return std::vector<int>{v, v}; },
                                                  [](int v) -> Task<Result<int>> {
                                                    co_await sleep(1);
                                                    co_return only_even(v);
                                                  },
                                                  [](int v, const std::vector<int> &) { return v; }, {.on_error = on_error});
  auto whole = std::make_shared<AsyncChannel<ContextualItem<int>>>(64);
  scatter.start(l.d, whole);
  for (int i = 0; i < 4; ++i) EXPECT_TRUE(scatter.try_push(i));
  EXPECT_EQ(results(whole, 4), 4);
}

TEST(Throwing, BreakerCanaryRegistryAndLog) {
  const Reports reports;
  CircuitBreaker b({.failure_threshold = 1, .on_state_change = [](auto, auto) { mistake(); }});
  b.record_failure();
  EXPECT_TRUE(b.state() == CircuitBreakerState::Open);
  EXPECT_EQ(*reports.n, 1);

  Loop l;
  CanaryRouter<int> r;
  r.set_stable([](int) { return true; }).set_canary([](int) { return false; });
  CanaryRouter<int>::RolloutConfig c;
  c.steps.assign(1, 50); // GCC warns about = {50}, for nothing
  c.step_duration = 60s;
  c.min_samples = 5;
  c.on_rollback = [](std::string_view) { mistake(); };
  l.d.spawn(r.start_gradual_rollout(c));
  EXPECT_TRUE(until([&] {
    r.push(1);
    return *reports.n == 2;
  }));
  EXPECT_EQ(r.canary_percent(), 0U);

  struct Service {
    int x = 5;
  };
  ServiceRegistry services;
  services.register_factory<Service>([] { return std::shared_ptr<Service>(); });
  EXPECT_EQ(services.get_or_create<Service>().x, 5);

  std::atomic<int> written{0};
  Logger log({.write = [&](std::string_view) {
    if (++written == 1) mistake();
  }});
  log.info("a");
  log.flush();
  log.info("b");
  log.flush();
  EXPECT_EQ(written, 2);
}

TEST(Throwing, DeadLettersAreNotLost) {
  Loop l;
  DeadLetterQueue<int> q;
  for (int i = 0; i < 5; ++i) q.push(i, {}, bad());
  std::atomic<size_t> done{0};
  l.d.spawn([](DeadLetterQueue<int> &q, std::atomic<size_t> &done) -> Task<void> {
    done = co_await q.reprocess([](int i, Context) -> Task<Result<void>> {
      if (i == 2) mistake();
      co_return Result<void>{};
    });
  }(q, done));
  EXPECT_TRUE(until([&] { return done == 4; }));
  EXPECT_EQ(q.size(), 1U);

  // Given up while one is worked on: that one stays as well, and the order.
  q.clear();
  done = 0;
  for (int i = 0; i < 5; ++i) q.push(i, {}, bad());
  l.d.spawn([](DeadLetterQueue<int> &q, std::atomic<size_t> &done) -> Task<void> {
    (void)co_await with_timeout(q.reprocess([](int i, Context) -> Task<Result<void>> {
      if (i == 0) co_return std::unexpected(bad());
      if (i == 2) co_await sleep(60'000);
      co_return Result<void>{};
    }), 50ms);
    done = 1;
  }(q, done));
  EXPECT_TRUE(until([&] { return done == 1; }));
  std::vector<int> left;
  for (const auto &letter : q.drain()) left.push_back(letter.item);
  EXPECT_TRUE((left == std::vector<int>{0, 2, 3, 4}));
}

TEST(Throwing, MessageBus) {
  const Reports reports;
  Loop l;
  MessageBus bus;
  bus.start(l.d);
  auto s = bus.subscribe_accumulate<int, int>("sum", [](std::shared_ptr<AsyncChannel<int>> c) -> Task<Result<int>> {
    (void)co_await c->recv();
    mistake();
    co_return 0;
  });
  EXPECT_TRUE(bus.try_publish("sum", 1));
  EXPECT_TRUE(until([&] { return *reports.n == 1; }));

  // Not a mistake, but the same question: the receiver goes while the publisher waits for room.
  auto in = bus.subscribe_stream<int>("stream", 2);
  std::atomic<int> sent{0};
  l.d.spawn([](MessageBus &b, std::atomic<int> &sent) -> Task<void> {
    for (int i = 0; i < 8; ++i, ++sent) (void)co_await b.publish("stream", i);
  }(bus, sent));
  EXPECT_TRUE(until([&] { return sent == 2; }));
  in.reset();
  EXPECT_TRUE(until([&] { return sent == 8; }));

  EXPECT_EQ(bus.topics().size(), 2U);
  bus.forget_topic("stream");
  bus.forget_topic("never there");
  EXPECT_EQ(bus.topics().size(), 1U);
}

TEST(Throwing, WebSocketsEndAloneWith1011) {
  for (const int where : {0, 1, 2, 3}) {
    const Reports reports;
    std::atomic<int> closed{0};
    Server s([&](App &app) {
      WsHandlers<> h;
      h.on_request = [where](const Request &, std::string &) -> bool {
        if (where == 0) mistake();
        return true;
      };
      h.on_open = [where](const auto &) {
        if (where == 1) mistake();
      };
      h.on_message = [where](const auto &, const WsMessage &) {
        if (where == 2) mistake();
      };
      h.on_close = [where, &closed](const auto &, uint16_t) {
        ++closed;
        if (where == 3) mistake();
      };
      app.ws("/ws", std::move(h));
    });
    const int fd = dial(s.app.port());
    put(fd, kUpgrade);
    std::string all = get(fd, "\r\n\r\n");
    EXPECT_TRUE(all.starts_with(where == 0 ? "HTTP/1.1 500" : "HTTP/1.1 101"));
    if (where == 2) put(fd, kFrame);
    const std::string_view internal_error("\x03\xf3", 2);
    if (where == 1 || where == 2) {
      EXPECT_TRUE(all.contains(internal_error) || get(fd, internal_error).contains(internal_error));
    }
    ::close(fd);
    if (where != 0) {
      EXPECT_TRUE(until([&] { return closed == 1; }));
    }
    EXPECT_TRUE(until([&] { return *reports.n == 1; }));
    EXPECT_TRUE(s.answers());
  }
}

TEST(Throwing, ServerLogsStreamsAndAcceptors) {
  const Reports reports;
  Server s([](App &app) {
    app.set_access_logger([](std::string_view, std::string_view, int, long) { mistake(); });
    app.get("/stream", AsyncHandler([](const Request &, Response &r) -> Task<void> {
      r.chunk("a");
      co_await r.flush();
      mistake();
    }));
  });
  EXPECT_TRUE(s.answers());
  const int fd = dial(s.app.port());
  put(fd, "GET /stream HTTP/1.1\r\nHost: a\r\n\r\n");
  (void)get(fd, "never");
  ::close(fd);
  EXPECT_TRUE(s.answers());

  Loop l;
  Acceptor a;
  std::atomic<int> n{0};
  l.d.spawn([](Acceptor &a, std::atomic<int> &n) -> Task<void> {
    (void)co_await a.run(SocketAddr{}, [&n](int client, const SocketAddr &) {
      ::close(client);
      if (n++ == 0) mistake();
    });
    n = -1;
  }(a, n));
  EXPECT_TRUE(until([&] { return a.port() != 0; }));
  for (int i = 0; i < 3; ++i) ::close(dial(a.port()));
  EXPECT_TRUE(until([&] { return n == 3; }));
  a.stop();
  EXPECT_TRUE(until([&] { return n == -1; }));
}

// ─── For ever ────────────────────────────────────────────────────────────────

TEST(ForEver, KeptThings) {
  InMemoryIdempotencyStore keys;
  EXPECT_TRUE(keys.set_if_absent("k", std::chrono::seconds::max()).await_resume());
  EXPECT_FALSE(keys.set_if_absent("k", std::chrono::seconds::max()).await_resume());

  SmartCache<int> cache;
  cache.put("k", 7, std::numeric_limits<uint64_t>::max());
  EXPECT_TRUE(cache.get("k").has_value());

  CircuitBreaker b({.failure_threshold = 1, .timeout = kForEver});
  b.record_failure();
  EXPECT_FALSE(b.allow_request());

  TimerWheel w;
  w.tick(1000);
  int ran = 0;
  (void)w.schedule(std::numeric_limits<uint64_t>::max(), [&] { ran += 100; });
  (void)w.schedule(10, [&] { ++ran; });
  EXPECT_EQ(w.next_expiry_ms(), 10U);
  w.tick(20);
  EXPECT_EQ(ran, 1);
}

TEST(ForEver, NothingRunsWildMeanwhile) {
  std::atomic<int> written{0};
  Logger log({.write = [&](std::string_view) { ++written; }, .interval = std::chrono::microseconds::max()});
  tracing::OtlpHttpExporter exporter([](std::string_view) {}, {.flush_interval = kForEver});
  TickLoop ticks({.interval = std::chrono::nanoseconds::max()});
  std::atomic<int> ticked{0};
  std::thread t([&] { ticks.run_pinned([&](TickInfo) { ++ticked; }); });
  std::atomic<bool> woke{false};
  Loop l;
  l.d.spawn([](std::atomic<bool> &woke, std::stop_token over) -> Task<void> {
    woke = (co_await with_stop(AsyncSleep(std::chrono::nanoseconds::max()), over)).has_value();
  }(woke, l.over.get_token()));
  log.info("a");
  std::this_thread::sleep_for(100ms);
  const double before = cpu_seconds();
  std::this_thread::sleep_for(400ms);
  EXPECT_LT(cpu_seconds() - before, 0.2);
  EXPECT_EQ(ticked, 0);
  EXPECT_FALSE(woke);
  log.flush();
  EXPECT_EQ(written, 1);
  ticks.stop();
  t.join();

  MicroTicker ticker(std::chrono::nanoseconds::max());
  std::thread other([&] { ticker.run([&](uint64_t) { ++ticked; }); });
  std::this_thread::sleep_for(50ms);
  ticker.stop();
  other.join();
  EXPECT_EQ(ticked, 0);
}

TEST(ForEver, PipelinesAndPools) {
  Loop l;
  CanaryRouter<int> r;
  r.set_stable([](int) { return true; }).set_canary([](int) { return true; });
  CanaryRouter<int>::RolloutConfig c;
  c.steps = {1, 100};
  c.step_duration = std::chrono::seconds::max();
  l.d.spawn([](Task<void> rollout, std::stop_token over) -> Task<void> {
    (void)co_await with_stop(std::move(rollout), over);
  }(r.start_gradual_rollout(c), l.over.get_token()));

  DebounceAction<int> debounce({.gap = kForEver});
  auto quiet = std::make_shared<AsyncChannel<ContextualItem<int>>>(64);
  debounce.start(l.d, quiet);
  EXPECT_TRUE(debounce.try_push(1));

  BatchAction<int, int> batches([](std::vector<int> v, ActionEnv) -> Task<Result<std::vector<int>>> {
    co_return std::vector<int>{static_cast<int>(v.size())};
  }, {.max_batch_size = 4, .max_wait_ms = std::numeric_limits<decltype(BatchActionConfig{}.max_wait_ms)>::max()});
  auto out = std::make_shared<AsyncChannel<ContextualItem<int>>>(64);
  batches.start(l.d, out);
  for (int i = 0; i < 4; ++i) {
    EXPECT_TRUE(batches.try_push(i));
    std::this_thread::sleep_for(5ms);
  }
  std::optional<ContextualItem<int>> batch;
  EXPECT_TRUE(until([&] { return (batch = out->try_recv()).has_value(); }));
  if (batch) {
    EXPECT_EQ(batch->value, 4);
  }

  // One is under way and takes long, the other waits for its place.
  db::ConnectionPool pool([]() -> Task<Result<std::unique_ptr<db::IConnection>>> {
    co_await sleep(300);
    co_return std::unexpected(bad());
  }, {.min_size = 0, .max_size = 1, .acquire_timeout_ms = std::numeric_limits<uint32_t>::max()});
  std::atomic<int> ended{0}, too_late{0};
  for (int i = 0; i < 2; ++i)
    l.d.spawn([](db::ConnectionPool &p, std::atomic<int> &ended, std::atomic<int> &too_late) -> Task<void> {
      const auto got = co_await p.acquire();
      if (!got && got.error() == std::errc::timed_out) ++too_late;
      ++ended;
    }(pool, ended, too_late));
  EXPECT_TRUE(until([&] { return ended == 2; }));
  EXPECT_EQ(too_late, 0);

  EXPECT_EQ(r.canary_percent(), 1U);
  EXPECT_FALSE(quiet->try_recv().has_value());
  debounce.stop();
}

TEST(ForEver, Network) {
  Server s([](App &) {});
  Loop l;
  FetchClient client;
  client.set_idle_timeout(kForEver);
  std::atomic<int> answers{0}, state{0};
  const std::string url = "http://127.0.0.1:" + std::to_string(s.app.port()) + "/";
  l.d.spawn([](FetchClient &c, std::string url, std::atomic<int> &answers) -> Task<void> {
    for (int i = 0; i < 3; ++i) {
      const auto r = co_await c.request(url).timeout(kForEver).send();
      answers += r && r->status() == 200 ? 1 : 100;
    }
    c.clear_pool();
  }(client, url, answers));
  EXPECT_TRUE(until([&] { return answers >= 3; }));
  EXPECT_EQ(answers, 3);

  RudpConfig c;
  c.idle_timeout = c.keep_alive = c.connect_timeout = kForEver;
  l.d.spawn([](RudpConfig c, std::atomic<int> &state) -> Task<void> {
    auto server = RudpListener::bind(SocketAddr::from_ipv4("127.0.0.1", 0).value(), c);
    auto one = co_await RudpSocket::connect(*server->local_address(), c);
    auto other = co_await server->accept();
    if (!one || !other) co_return void(state = -1);
    (void)co_await one->send(std::array<std::byte, 4>{});
    co_await sleep(100);
    state = co_await other->recv() ? 1 : -2;
  }(c, state));
  EXPECT_TRUE(until([&] { return state != 0; }));
  EXPECT_EQ(state, 1);

  std::atomic<bool> done{false};
  l.d.spawn([](std::atomic<bool> &done) -> Task<void> {
    co_await sleep(50);
    done = true;
  }(done));
  EXPECT_EQ(l.d.drain(kForEver), 0U);
  EXPECT_TRUE(done);
}

// ─── Work without end ────────────────────────────────────────────────────────

constexpr auto kLong = 500ms;
/// Of the timer of 1 ms, in kLong. Without a turn for the others there were at most 3.
constexpr int kEnough = 15;

struct Ticking {
  std::atomic<bool> stop{false};
  std::atomic<int> ticks{0};
  Loop l;
  Ticking() {
    l.d.spawn([](Ticking &t) -> Task<void> {
      while (!t.stop) {
        co_await sleep(1);
        ++t.ticks;
      }
    }(*this));
  }
  /// `work` runs on the same thread, `feed` on another.
  template <typename Work, typename Feed>
  void with(Work work, Feed feed) {
    l.d.spawn(work());
    std::thread t([&] {
      while (!stop) feed();
    });
    std::this_thread::sleep_for(kLong);
    EXPECT_GE(ticks, kEnough);
    stop = true;
    t.join();
    std::this_thread::sleep_for(20ms);
  }
};
std::string own(const char *name) { return std::string(name) + std::to_string(::getpid()); }

TEST(Endless, SharedMemory) {
  {
    const std::string name = own("esc");
    auto a = std::move(*shm::SHMChannel<int>::create(name, 1024));
    auto b = std::move(*shm::SHMChannel<int>::open(name));
    Ticking t;
    t.with([&]() -> Task<void> {
      while (co_await b->recv()) {
        if (t.stop) break;
        burn(100us);
      }
    }, [&] { (void)a->try_send(1); });
    a->close();
    std::this_thread::sleep_for(20ms);
    (void)shm::SHMChannel<int>::unlink(name);
  }
  {
    const std::string name = own("esb");
    auto a = std::move(*shm::SHMPublisher<int>::create(name, 1024));
    auto b = std::move(*shm::SHMSubscriber<int>::open(name));
    Ticking t;
    t.with([&]() -> Task<void> {
      while (co_await b->recv()) {
        if (t.stop) break;
        burn(100us);
      }
    }, [&] { a->publish(1); });
    a->publish(1);
    std::this_thread::sleep_for(20ms);
    (void)shm::SHMPublisher<int>::unlink(name);
  }
}

TEST(Endless, SocketsAndFiles) {
  std::array<int, 2> p{};
  ASSERT_EQ(::socketpair(AF_UNIX, SOCK_STREAM, 0, p.data()), 0);
  ::fcntl(p[0], F_SETFL, O_NONBLOCK);
  const timeval limit{.tv_sec = 0, .tv_usec = 50'000};
  ::setsockopt(p[1], SOL_SOCKET, SO_SNDTIMEO, &limit, sizeof(limit));
  {
    Ticking t;
    t.with([&]() -> Task<void> {
      std::array<char, 64> b{};
      while ((co_await async_recv(p[0], b.data(), b.size())).value > 0) {
        if (t.stop) break;
        burn(100us);
      }
    }, [&] {
      const std::array<char, 4096> b{};
      (void)::send(p[1], b.data(), b.size(), detail::kNoSignal);
    });
  }
  ::close(p[0]);
  ::close(p[1]);

  const std::string path = "/tmp/" + own("qbuem_endless");
  if (FILE *f = std::fopen(path.c_str(), "w")) {
    std::fputs(std::string(65'536, 'x').c_str(), f);
    std::fclose(f);
  }
  {
    Ticking t;
    t.with([&]() -> Task<void> {
      auto f = co_await AsyncFile::open(path, O_RDONLY);
      std::array<std::byte, 4096> b{};
      if (!f) co_return;
      while (co_await f->read_at(b, 0)) {
        if (t.stop) break;
        burn(100us);
      }
    }, [] { std::this_thread::sleep_for(1ms); });
  }
  ::unlink(path.c_str());
  {
    Ticking t;
    t.with([&]() -> Task<void> {
      while (!t.stop) co_await sleep(0);
    }, [] { std::this_thread::sleep_for(1ms); });
  }
}

/// The only thread of a server has a timer of 1 ms while a client sends `first` and then `again` without end.
void flood(const char *what, const std::function<void(App &)> &set, std::string_view first, const std::string &again) {
  std::atomic<int> ticks{0};
  std::atomic<bool> over{false};
  Server s([&](App &app) {
    set(app);
    app.get("/ticks", AsyncHandler([&](const Request &, Response &) -> Task<void> {
      while (!over) {
        co_await sleep(1);
        ++ticks;
      }
    }));
  });
  const int watch = dial(s.app.port());
  put(watch, "GET /ticks HTTP/1.1\r\nHost: a\r\n\r\n");
  EXPECT_TRUE(until([&] { return ticks > 0; }));
  const int fd = dial(s.app.port());
  put(fd, first);
  ticks = 0;
  const auto end = Clock::now() + kLong;
  std::thread reader([&] {
    std::vector<char> b(size_t{1} << 20U);
    while (Clock::now() < end && ::recv(fd, b.data(), b.size(), 0) != 0) {}
  });
  while (Clock::now() < end && !again.empty())
    if (::send(fd, again.data(), again.size(), detail::kNoSignal) < 0 && !detail::would_block(errno)) break;
  reader.join();
  EXPECT_GE(ticks, kEnough) << what;
  over = true;
  ::shutdown(fd, SHUT_RDWR);
  ::close(fd);
  ::shutdown(watch, SHUT_RDWR);
  ::close(watch);
}

TEST(Endless, WebServer) {
  flood("requests at once", [](App &app) { app.get("/slow", [](const Request &, Response &r) {
    burn(50us);
    r.body("x");
  }); }, "", times("GET /slow HTTP/1.1\r\nHost: a\r\n\r\n", 2000));
  flood("messages at once", [](App &app) {
    app.ws("/ws", {.on_message = [](const auto &, const WsMessage &) { burn(20us); }});
  }, kUpgrade, times(kFrame, 9000));

  const auto stream = [](App &app) {
    app.get("/s", AsyncHandler([](const Request &, Response &r) -> Task<void> {
      const std::string part(1024, 'x');
      do {
        r.chunk(part);
        co_await r.flush();
        burn(20us);
      } while (r.is_stream_open());
    }));
  };
  flood("stream", stream, "GET /s HTTP/1.1\r\nHost: a\r\n\r\n", "");
  const auto h2 = [](std::string_view type, char flags, char id, std::string_view payload) {
    std::string f{'\0', '\0', static_cast<char>(payload.size())};
    ((f += type) += flags) += std::string{'\0', '\0', '\0', id};
    return f += payload;
  };
  const std::string window("\x7f\xff\0\0", 4);
  flood("stream, HTTP/2", stream,
        "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n" + h2("\x04", 0, 0, std::string("\0\4\x7f\xff\xff\xff", 6)) + h2("\x08", 0, 0, window) +
            h2("\x01", 5, 1, "\x82\x86\x04\x02/s\x01\x01"
                             "a"),
        "");
}

// To pause must not mean to forget: there is no other event for what has already been told.

TEST(Endless, NothingIsLeftBehind) {
  std::atomic<int> got{0};
  const std::string big = [] {
    std::string s(size_t{48} << 20U, '\0');
    for (size_t i = 0; i < s.size(); ++i) s[i] = static_cast<char>(i * 7 + (i >> 12U));
    return s;
  }();
  Server s([&](App &app) {
    app.ws("/ws", {.on_message = [&got](const auto &c, const WsMessage &) {
      burn(5us);
      if (++got == 5000) c->send_text(std::string(size_t{4} << 20U, 'z'));
    }});
    app.get("/big", [&big](const Request &, Response &r) { r.body(big); });
  });
  // All messages in one go, and nothing after them.
  const int fd = dial(s.app.port());
  put(fd, kUpgrade);
  (void)get(fd, "\r\n\r\n");
  put(fd, times(kFrame, 5000));
  EXPECT_TRUE(until([&] { return got == 5000; }));
  size_t answer = 0;
  std::vector<char> b(size_t{1} << 20U);
  for (const auto end = Clock::now() + 30s; answer < (size_t{4} << 20U) && Clock::now() < end;)
    if (const ssize_t n = ::recv(fd, b.data(), b.size(), 0); n > 0) answer += static_cast<size_t>(n);
  EXPECT_GE(answer, size_t{4} << 20U);
  ::close(fd);

  // Large answers to clients that are fast, then slow, then fast.
  std::vector<std::thread> clients;
  std::atomic<int> whole{0};
  for (int i = 0; i < 4; ++i)
    clients.emplace_back([&, i] {
      const int c = dial(s.app.port());
      put(c, "GET /big HTTP/1.1\r\nHost: a\r\nConnection: close\r\n\r\n");
      std::string all;
      std::vector<char> part(size_t{1} << 18U);
      const auto end = Clock::now() + 60s;
      for (int n = 0; Clock::now() < end; ++n) {
        const ssize_t r = ::recv(c, part.data(), part.size(), 0);
        if (r == 0) break;
        if (r > 0) all.append(part.data(), static_cast<size_t>(r));
        if (n % 64 == i) std::this_thread::sleep_for(2ms);
      }
      ::close(c);
      const size_t at = all.find("\r\n\r\n");
      if (at != std::string::npos && std::string_view(all).substr(at + 4) == big) ++whole;
    });
  for (auto &t : clients) t.join();
  EXPECT_EQ(whole, 4);

  // And SendAll, on its own.
  std::array<int, 2> p{};
  ASSERT_EQ(::socketpair(AF_UNIX, SOCK_STREAM, 0, p.data()), 0);
  ::fcntl(p[0], F_SETFL, O_NONBLOCK);
  std::string all;
  std::thread reader([&] {
    std::vector<char> part(size_t{1} << 18U);
    for (ssize_t n = 0; (n = ::read(p[1], part.data(), part.size())) > 0;) all.append(part.data(), static_cast<size_t>(n));
  });
  std::atomic<int> sent{0};
  {
    Loop l;
    l.d.spawn([](int to, const std::string &big, std::atomic<int> &sent) -> Task<void> {
      const bool ok = co_await SendAll(to, big.data(), big.size());
      ::shutdown(to, SHUT_WR);
      sent = ok ? 1 : -1;
    }(p[0], big, sent));
    EXPECT_TRUE(until([&] { return sent != 0; }));
  }
  reader.join();
  EXPECT_EQ(sent, 1);
  EXPECT_TRUE(all == big);
  ::close(p[0]);
  ::close(p[1]);
}

} // namespace
