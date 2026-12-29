/**
 * @file run_ahead_test.cpp
 * @brief Whatever wraps something that seldom waits: at once and without memory if it does not have
 *        to wait, and right if it has to, also when it goes on in another thread, fails or throws.
 */
#include "test.hpp"

#include "elsewhere.hpp"
#include <qbuem/core/awaiters.hpp>
#include <qbuem/core/dispatcher.hpp>
#include <qbuem/db/connection_pool.hpp>
#include <qbuem/io/buffered_reader.hpp>
#include <qbuem/net/tcp_stream.hpp>
#include <qbuem/pipeline/circuit_breaker.hpp>
#include <qbuem/pipeline/dead_letter.hpp>
#include <qbuem/pipeline/dynamic_router.hpp>
#include <qbuem/pipeline/message_bus.hpp>
#include <qbuem/pipeline/pipeline_graph.hpp>
#include <qbuem/pipeline/retry_policy.hpp>
#include <qbuem/shm/shm_bus.hpp>
#include <qbuem/transport/plain_transport.hpp>

#include <atomic>
#include <cstdlib>
#include <future>
#include <new>
#include <random>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

using namespace qbuem;
using namespace std::chrono_literals;

namespace {
thread_local uint64_t t_allocations = 0;
}
void *operator new(size_t n) {
  ++t_allocations;
  if (void *p = std::malloc(n)) return p;
  throw std::bad_alloc();
}
void *operator new(size_t n, const std::nothrow_t &) noexcept {
  ++t_allocations;
  return std::malloc(n);
}
void operator delete(void *p, const std::nothrow_t &) noexcept { std::free(p); }
void operator delete(void *p) noexcept { std::free(p); }
void operator delete(void *p, size_t) noexcept { std::free(p); }

namespace {

struct InAnotherThread {
  bool await_ready() const noexcept { return false; }
  void await_suspend(std::coroutine_handle<> h) const {
    resume_in_another_thread(h);
  }
  void await_resume() const noexcept {}
};

class RunAhead : public testing::Test {
protected:
  Dispatcher dispatcher{1};
  std::thread thread{[this] { dispatcher.run(); }};
  ~RunAhead() override {
    EXPECT_EQ(dispatcher.drain(), 0U); // some end in another thread
    thread.join();
  }
  template <typename F>
  void run(F f) {
    std::promise<void> done;
    dispatcher.spawn([](F body, std::promise<void> &d) -> Task<void> {
      try {
        co_await body();
        d.set_value();
      } catch (...) {
        d.set_exception(std::current_exception());
      }
    }(std::move(f), done));
    auto end = done.get_future();
    ASSERT_EQ(end.wait_for(60s), std::future_status::ready);
    end.get();
  }
};

/// Allocations of this thread while `f` is called `n` times.
template <typename F>
uint64_t allocations(int n, F f) {
  const uint64_t before = t_allocations;
  for (int i = 0; i < n; ++i) f(i);
  return t_allocations - before;
}

/// What the Step that `f()` makes gives. If that is there at once no memory was needed for it. When the turn of this thread is over,
/// which on a slow machine may be at any time, it lets the others go first, and that is no mistake.
template <typename F>
auto at_once(F f, int &well) -> Task<decltype(f().await_resume())> {
  co_await yield(); // a new turn
  const uint64_t before = t_allocations;
  auto step = f();
  const bool is_there = step.start();
  const uint64_t made = t_allocations - before;
  if (!is_there) co_return co_await step;
  EXPECT_EQ(made, 0U);
  ++well;
  co_return step.await_resume();
}

std::error_code io_error() { return std::make_error_code(std::errc::io_error); }

/// Does for an item what the item says: one letter for each try.
///   v value, e error, x throws. In capitals after a while: V E X. From another thread: 1 2 3.
struct Moody {
  std::shared_ptr<std::atomic<int>> calls = std::make_shared<std::atomic<int>>(0);
  StageStep<int> operator()(std::string how) const {
    const auto n = static_cast<size_t>(calls->fetch_add(1));
    const char c = how.at(std::min(n, how.size() - 1));
    if (c == 'v') return Result<int>(static_cast<int>(n));
    if (c == 'e') return unexpected(io_error());
    if (c == 'x') throw std::system_error(io_error());
    return later(c, static_cast<int>(n));
  }
  static Task<Result<int>> later(char c, int n) {
    if (c >= '1' && c <= '3') co_await InAnotherThread{};
    else if (c != 'w') co_await sleep(0);
    if (c == 'X' || c == '3') throw std::system_error(io_error());
    if (c == 'E' || c == '2') co_return unexpected(io_error());
    co_return n; // V, 1, and w: a coroutine that does not wait
  }
};
bool good(char c) { return c == 'v' || c == 'V' || c == '1' || c == 'w'; }

std::vector<std::string> moods() {
  constexpr std::string_view kAll = "vexVEX123w";
  std::vector<std::string> out;
  for (const char a : kAll)
    for (const char b : kAll)
      for (const char c : kAll) out.push_back({a, b, c});
  return out;
}

TEST_F(RunAhead, RetryAndDeadLetters) {
  run([]() -> Task<void> {
    for (const std::string &how : moods()) {
      const size_t first = static_cast<size_t>(std::ranges::find_if(how, good) - how.begin()); // 3: none
      ActionEnv env;
      Moody fn;
      RetryAction<std::string, int> retry(fn, {.max_attempts = 3, .base_delay = 0ms});
      const auto r = co_await retry(how, env);
      EXPECT_EQ(r.has_value(), first < 3) << how;
      EXPECT_EQ(*fn.calls, static_cast<int>(std::min<size_t>(first + 1, 3))) << how;
      if (r) { EXPECT_EQ(*r, static_cast<int>(first)) << how; }
      else { EXPECT_EQ(r.error(), io_error()) << how; }

      Moody again;
      const auto dlq = std::make_shared<DeadLetterQueue<std::string>>();
      DlqAction<std::string, int> kept(again, dlq, 2);
      const auto k = co_await kept(how, env);
      EXPECT_EQ(k.has_value(), first < 2) << how;
      const auto letters = dlq->drain();
      EXPECT_EQ(letters.size(), first < 2 ? 0U : 1U) << how << ": what fails is kept, however it fails";
      if (!letters.empty()) {
        EXPECT_EQ(letters[0].item, how);
        EXPECT_EQ(letters[0].error, io_error());
        EXPECT_EQ(letters[0].attempt_count, 2U);
      }
    }
  });
}

TEST_F(RunAhead, CircuitBreakerCountsOnce) {
  run([]() -> Task<void> {
    for (const std::string &how : moods()) {
      const auto breaker = std::make_shared<CircuitBreaker>(CircuitBreakerConfig{.failure_threshold = 2, .timeout = 1h});
      Moody fn;
      CircuitBreakerAction<std::string, int> guarded(breaker, fn);
      ActionEnv env;
      size_t in_a_row = 0;
      for (int i = 0; i < 3; ++i) {
        const bool open = in_a_row >= 2;
        std::optional<Result<int>> r;
        bool threw = false;
        try {
          r.emplace(co_await guarded(how, env));
        } catch (const std::system_error &) {
          threw = true;
        }
        if (open) {
          EXPECT_EQ(r->error(), std::errc::connection_refused) << how;
          continue;
        }
        const char c = how[static_cast<size_t>(i)];
        EXPECT_EQ(threw, c == 'x' || c == 'X' || c == '3') << how;
        if (!threw) { EXPECT_EQ(r->has_value(), good(c)) << how; }
        in_a_row = good(c) ? 0 : in_a_row + 1;
        EXPECT_EQ(breaker->state() == CircuitBreakerState::Open, in_a_row >= 2) << how;
      }
    }
  });
}

TEST_F(RunAhead, Chains) {
  run([]() -> Task<void> {
    const auto plus = [](int x) { return x + 100; };
    for (const std::string &how : moods()) {
      Moody a;
      Moody b;
      Moody c;
      auto chained = chain([a, how](int) { return a(how.substr(0, 1)); }, plus,
                           [b, how](int x) -> Task<Result<int>> {
                             const auto r = co_await b(how.substr(1, 1));
                             co_return r ? Result<int>(x + *r) : r;
                           },
                           [c, how](int x) { return c(how.substr(2, 1) + std::string(x == 100 ? "" : "?")); }, plus);
      ActionEnv env;
      std::optional<Result<int>> r;
      bool threw = false;
      try {
        r.emplace(co_await chained(1, env));
      } catch (const std::system_error &) {
        threw = true;
      }
      const size_t bad = static_cast<size_t>(std::ranges::find_if_not(how, good) - how.begin());
      const auto throws = [](char x) { return x == 'x' || x == 'X' || x == '3'; };
      EXPECT_EQ(threw, bad < 3 && throws(how[bad])) << how;
      if (!threw) { EXPECT_EQ(r->has_value(), bad == 3) << how; }
      if (!threw && *r) { EXPECT_EQ(**r, 100) << how; }
      EXPECT_EQ(*a.calls + *b.calls + *c.calls, static_cast<int>(std::min<size_t>(bad + 1, 3))) << how;
    }
  });
}

TEST_F(RunAhead, StopBetweenTries) {
  run([]() -> Task<void> {
    std::stop_source stop;
    int calls = 0;
    const auto fails = [&](int) -> Result<int> {
      if (++calls == 2) stop.request_stop();
      return unexpected(io_error());
    };
    ActionEnv env;
    env.stop = stop.get_token();
    RetryAction<int, int> retry(fails, {.max_attempts = 10, .base_delay = 1ms});
    EXPECT_EQ((co_await retry(1, env)).error(), std::errc::operation_canceled);
    EXPECT_EQ(calls, 2);
    EXPECT_EQ((co_await retry(1, env)).error(), std::errc::operation_canceled);
    EXPECT_EQ(calls, 2);
    const auto dlq = std::make_shared<DeadLetterQueue<int>>();
    DlqAction<int, int> kept(fails, dlq, 3);
    EXPECT_EQ((co_await kept(1, env)).error(), std::errc::operation_canceled);
    EXPECT_TRUE(dlq->empty());
    env.stop = {};
    RetryAction<int, int> never(fails, {.max_attempts = 0});
    EXPECT_EQ((co_await never(1, env)).error(), std::errc::operation_not_permitted);
    RetryAction<int, int> once(fails, {.max_attempts = 5, .base_delay = 0ms, .is_retriable = [](const std::error_code &e) { return e != std::errc::io_error; }});
    calls = 10;
    EXPECT_EQ((co_await once(1, env)).error(), io_error());
    EXPECT_EQ(calls, 11);
  });
}

TEST_F(RunAhead, NothingIsAllocatedUnlessItWaits) {
  run([]() -> Task<void> {
    ActionEnv env;
    const auto twice = [](int x) { return 2 * x; };
    RetryAction<int, int> retry(twice);
    CircuitBreakerAction<int, int> guarded(std::make_shared<CircuitBreaker>(), twice);
    DlqAction<int, int> kept(twice, std::make_shared<DeadLetterQueue<int>>());
    auto chained = chain(twice, [](int x) -> StageStep<int> { return Result<int>(x); }, twice);
    EXPECT_EQ(allocations(100, [&](int i) { EXPECT_EQ(*retry(i, env).await_resume(), 2 * i); }), 0U);
    EXPECT_EQ(allocations(100, [&](int i) { EXPECT_EQ(*guarded(i, env).await_resume(), 2 * i); }), 0U);
    EXPECT_EQ(allocations(100, [&](int i) { EXPECT_EQ(*kept(i, env).await_resume(), 2 * i); }), 0U);
    EXPECT_EQ(allocations(100, [&](int i) { EXPECT_EQ(*chained(i, env).await_resume(), 4 * i); }), 0U);

    AsyncChannel<int> a(256);
    AsyncChannel<int> b(256);
    DynamicRouter<int> router;
    router.add_route("a", a);
    router.add_route("b", b, nullptr, false);
    EXPECT_EQ(allocations(200, [&](int i) { EXPECT_EQ(router.route(i).await_resume(), 2U); }), 0U);

    shm::SHMBus bus;
    EXPECT_TRUE(bus.declare<int>("local", shm::TopicScope::LOCAL_ONLY, 16));
    const std::string shared = "qbuem.ahead." + std::to_string(::getpid());
    EXPECT_TRUE(bus.declare<int>(shared, shm::TopicScope::SYSTEM_WIDE, 16));
    for (const std::string &topic : {std::string("local"), shared}) {
      const auto sub = bus.subscribe<int>(topic);
      int well = 0;
      for (int i = 0; i < 100; ++i) {
        EXPECT_TRUE(co_await at_once([&] { return bus.publish(topic, i); }, well));
        EXPECT_EQ(**co_await at_once([&] { return sub->recv(); }, well), i);
      }
      EXPECT_GT(well, 0) << topic;
    }
    (void)shm::SHMChannel<int>::unlink(shared);
    co_return;
  });
}

// ─── Coroutines that return a Step ────────────────────────────────────────────

struct Answers {
  virtual ~Answers() = default;
  virtual Step<Result<int>> ask(int x) = 0;
  virtual Step<void> tell(int x) = 0;
};
struct AsCoroutine final : Answers {
  int told = 0;
  Step<Result<int>> ask(int x) override {
    if (x == 0) co_return unexpected(io_error());
    if (x == 1) throw std::system_error(io_error());
    if (x == 2) co_await sleep(1);
    if (x == 3) co_await InAnotherThread{};
    co_return x;
  }
  Step<void> tell(int x) override {
    if (x == 2) co_await sleep(1);
    if (x == 1) throw std::system_error(io_error());
    told += x;
  }
};
struct AsFunction final : Answers {
  AsCoroutine other;
  Step<Result<int>> ask(int x) override {
    if (x > 3) return Result<int>(x);
    return other.ask(x);
  }
  Step<void> tell(int x) override {
    if (x > 2) return {};
    return other.tell(x);
  }
};

TEST_F(RunAhead, ACoroutineCanReturnAStep) {
  run([]() -> Task<void> {
    AsCoroutine a;
    AsFunction b;
    for (Answers *const who : std::initializer_list<Answers *>{&a, &b}) {
      EXPECT_EQ((co_await who->ask(0)).error(), io_error());
      EXPECT_THROW(co_await who->ask(1), std::system_error);
      for (const int x : {2, 3, 4}) EXPECT_EQ(*co_await who->ask(x), x);
      EXPECT_THROW(co_await who->tell(1), std::system_error);
      for (const int x : {2, 3}) co_await who->tell(x);
      auto begun = who->ask(4);
      EXPECT_TRUE(begun.start());
      EXPECT_EQ(*co_await begun, 4);
      { const auto dropped = who->ask(2); }
      Task<Result<int>> as_task = who->ask(3);
      EXPECT_EQ(*co_await as_task, 3);
    }
    EXPECT_EQ(a.told, 5);
    EXPECT_EQ(b.other.told, 2);
    ActionEnv env;
    const auto stage = [](int x) -> StageStep<int> { co_return x + 1; };
    auto chained = chain(stage, stage);
    EXPECT_EQ(*co_await chained(1, env), 3);
  });
}

// ─── Routes ───────────────────────────────────────────────────────────────────

TEST_F(RunAhead, RoutesThatAreFullOrClosed) {
  for (const auto mode : {RoutingMode::FirstMatch, RoutingMode::AllMatch, RoutingMode::LoadBalance}) {
    run([this, mode]() -> Task<void> {
      std::mt19937 rng(static_cast<unsigned>(mode) + 1);
      for (int round = 0; round < 60; ++round) {
        const size_t n = 1 + rng() % 4;
        std::vector<std::shared_ptr<AsyncChannel<std::string>>> channels;
        std::vector<std::vector<int>> got(n + 1);
        std::vector<bool> blocks;
        DynamicRouter<std::string> router(mode);
        for (size_t i = 0; i < n; ++i) {
          channels.push_back(std::make_shared<AsyncChannel<std::string>>(2));
          blocks.push_back(rng() % 4 != 0);
          router.add_route(std::to_string(i), *channels[i],
                           [i, k = 1 + rng() % 3](const std::string &s) { return static_cast<size_t>(std::stoi(s)) % (i + k) == 0; }, blocks[i]);
        }
        channels.push_back(std::make_shared<AsyncChannel<std::string>>(2));
        const bool has_default = rng() % 2 == 0;
        if (has_default) router.set_default(*channels[n], true);
        const size_t closed = rng() % 3 == 0 ? rng() % n : n + 1;
        if (closed < n) channels[closed]->close();

        auto readers = std::make_shared<std::atomic<size_t>>(channels.size());
        for (size_t i = 0; i < channels.size(); ++i)
          dispatcher.spawn([](std::shared_ptr<AsyncChannel<std::string>> c, std::vector<int> &out, auto left, unsigned pause) -> Task<void> {
            while (auto s = co_await c->recv()) {
              out.push_back(std::stoi(*s));
              if (pause != 0 && out.size() % pause == 0) co_await sleep(1);
            }
            --*left;
          }(channels[i], got[i], readers, rng() % 5));

        size_t taken = 0;
        for (int x = 0; x < 40; ++x) taken += co_await router.route(std::to_string(x));
        for (const auto &c : channels) c->close();
        while (*readers != 0) co_await sleep(1);

        size_t received = 0;
        for (size_t i = 0; i <= n; ++i) {
          received += got[i].size();
          EXPECT_TRUE(std::ranges::is_sorted(got[i])) << "in order";
          if (i == n) break;
          const auto [routed, dropped] = router.stats(std::to_string(i));
          EXPECT_EQ(routed, got[i].size());
          if (blocks[i] && i != closed) { EXPECT_EQ(dropped, 0U); }
          if (i == closed) { EXPECT_EQ(routed, 0U); }
        }
        EXPECT_EQ(taken, received);
        if (mode == RoutingMode::LoadBalance) {
          for (size_t i = 0; i < n; ++i) {
            const auto [routed, dropped] = router.stats(std::to_string(i));
            EXPECT_GE(routed + dropped, 40 / n);
          }
        }
      }
    });
  }
}

// ─── Streams of bytes ─────────────────────────────────────────────────────────

/// Gives a text in pieces, sometimes only after a while.
struct Pieces {
  std::string text;
  std::mt19937 rng;
  size_t at = 0;
  size_t reads = 0;
  Step<Result<size_t>> read(std::span<std::byte> to) {
    ++reads;
    const size_t n = std::min({to.size(), text.size() - at, size_t{1 + rng() % 40}});
    std::memcpy(to.data(), text.data() + at, n);
    at += n;
    if (rng() % 2 == 0) return Result<size_t>(n);
    return [](size_t k, bool elsewhere) -> Task<Result<size_t>> {
      if (elsewhere) co_await InAnotherThread{};
      else co_await sleep(0);
      co_return k;
    }(n, rng() % 8 == 0);
  }
};

TEST_F(RunAhead, BufferedReaderFindsEverything) {
  run([]() -> Task<void> {
    std::mt19937 rng(5);
    for (int round = 0; round < 300; ++round) {
      Pieces in{.rng = std::mt19937(static_cast<unsigned>(round))};
      std::vector<std::pair<bool, std::string>> parts; // a line, or so many bytes
      for (size_t n = rng() % 30; n-- > 0;) {
        std::string s(rng() % 100, 'a');
        const bool line = rng() % 2 == 0;
        for (char &c : s) c = static_cast<char>(line ? 'a' + rng() % 26 : rng() % 256);
        if (line) s += '\n';
        in.text += s;
        parts.emplace_back(line, std::move(s));
      }
      in.text += "rest";
      BufferedReader reader(in, 1 + rng() % 64);
      for (const auto &[line, s] : parts) {
        Result<std::string_view> got;
        if (line) got = co_await reader.read_line();
        else got = co_await reader.read_exact(s.size());
        EXPECT_TRUE(got);
        if (!got) co_return;
        EXPECT_EQ(*got, s);
      }
      const auto end = co_await reader.read_line();
      EXPECT_EQ(end.error(), std::errc::connection_reset);
      EXPECT_EQ(reader.buffered().size(), 4U);
    }
    Pieces endless{.text = std::string(1000, 'x'), .rng = std::mt19937(1)};
    BufferedReader reader(endless, 10);
    EXPECT_EQ((co_await reader.read_line(100)).error(), std::errc::message_size);
    EXPECT_EQ((co_await reader.read_line(100)).error(), std::errc::message_size) << "still";
    EXPECT_LE(endless.at, 200U);
  });
}

TEST_F(RunAhead, AllOfItThroughASmallSocket) {
  run([this]() -> Task<void> {
    int fd[2]; // NOLINT(modernize-avoid-c-arrays)
    EXPECT_EQ(::socketpair(AF_UNIX, SOCK_STREAM, 0, fd), 0);
    for (const int f : fd) {
      (void)net::set_nonblock_cloexec(f);
      const int small = 4096;
      (void)::setsockopt(f, SOL_SOCKET, SO_SNDBUF, &small, sizeof small);
    }
    TcpStream a(fd[0]);
    TcpStream b(fd[1]);
    std::vector<std::byte> text(1'000'000);
    for (size_t i = 0; i < text.size(); ++i) text[i] = static_cast<std::byte>(i * 7 % 251);
    bool sent = false;
    dispatcher.spawn([](TcpStream &s, std::span<const std::byte> all, bool &done) -> Task<void> {
      EXPECT_TRUE(co_await s.write_all(all.first(10)));
      EXPECT_TRUE(co_await s.write_all({}));
      EXPECT_TRUE(co_await s.write_all(all.subspan(10)));
      done = true;
    }(a, text, sent));
    std::vector<std::byte> got(text.size());
    EXPECT_TRUE(co_await b.read_exact({}));
    for (size_t at = 0, n = 1; at < got.size(); at += n, n = std::min(n * 3, got.size() - at)) EXPECT_TRUE(co_await b.read_exact(std::span(got).subspan(at, n)));
    EXPECT_TRUE(got == text);
    while (!sent) co_await sleep(1);

    PlainTransport over(a.fd());
    std::array<std::byte, 16> small{};
    int well = 0;
    for (int i = 0; i < 100; ++i) {
      EXPECT_EQ(co_await at_once([&] { return over.write(small); }, well), 16U);
      EXPECT_TRUE(co_await at_once([&] { return b.read_exact(small); }, well));
    }
    EXPECT_GT(well, 0);
    EXPECT_TRUE(co_await b.write_all(std::span(small).first(3)));
    { const TcpStream gone = std::move(b); }
    EXPECT_EQ((co_await a.read_exact(small)).error(), std::errc::connection_reset);
    EXPECT_FALSE(co_await a.write_all(text));
  });
}

// ─── Buses and graphs ─────────────────────────────────────────────────────────

TEST_F(RunAhead, BusesWithSlowReaders) {
  run([this]() -> Task<void> {
    const std::string shared = "qbuem.slow." + std::to_string(::getpid());
    shm::SHMBus bus;
    EXPECT_TRUE(bus.declare<int>("local", shm::TopicScope::LOCAL_ONLY, 2));
    EXPECT_TRUE(bus.declare<int>(shared, shm::TopicScope::SYSTEM_WIDE, 2));
    for (const std::string &topic : {std::string("local"), shared}) {
      bool done = false;
      const auto sub = bus.subscribe<int>(topic);
      dispatcher.spawn([](shm::ISubscription<int> &s, bool &end) -> Task<void> {
        int next = 0;
        while (const auto m = co_await s.recv()) {
          EXPECT_EQ(**m, next++);
          if (next % 7 == 0) co_await sleep(1);
        }
        EXPECT_EQ(next, 200);
        end = true;
      }(*sub, done));
      for (int i = 0; i < 200; ++i) EXPECT_TRUE(co_await bus.publish(topic, i));
      bus.close<int>(topic);
      while (!done) co_await sleep(1);
      EXPECT_FALSE(co_await bus.publish(topic, 1)) << "closed";
      EXPECT_EQ((co_await bus.publish(topic, 1.0)).error(), std::errc::invalid_argument);
    }
    EXPECT_EQ((co_await bus.publish("nobody", 1)).error(), std::errc::no_such_file_or_directory);
    (void)shm::SHMChannel<int>::unlink(shared);
  });
}

TEST_F(RunAhead, GraphWithSeveralSmallSources) {
  run([this]() -> Task<void> {
    PipelineGraph<int> graph(2);
    EXPECT_EQ((co_await graph.push(1)).error(), std::errc::not_connected);
    std::atomic<int> sum{0};
    const auto slow = [&](int x) -> Task<Result<int>> {
      if (x % 5 == 0) co_await sleep(1);
      sum += x;
      co_return x;
    };
    graph.node("a", slow).node("b", slow).node("c", slow).node("end", [](int x) { return x; });
    graph.edge("a", "end").edge("b", "end").edge("c", "end").source("a").source("b").source("c").sink("end");
    EXPECT_TRUE(graph.start(dispatcher));
    int got = 0;
    dispatcher.spawn([](auto out, int &n) -> Task<void> { while (co_await out->recv()) ++n; }(graph.output(), got));
    for (int i = 1; i <= 100; ++i) EXPECT_TRUE(co_await graph.push(i));
    co_await graph.drain();
    EXPECT_EQ(sum, 3 * 5050);
    while (got < 300) co_await sleep(1);
    EXPECT_FALSE(co_await graph.push(1));
  });
}

// ─── A pool that goes away ────────────────────────────────────────────────────

struct Fake final : db::IConnection {
  explicit Fake(bool &p) : pinging(p) {}
  [[nodiscard]] db::ConnectionState state() const noexcept override { return db::ConnectionState::Idle; }
  Step<Result<std::unique_ptr<db::IStatement>>> prepare(std::string_view) override { co_return nullptr; }
  Step<Result<std::unique_ptr<db::IResultSet>>> query(std::string_view, std::span<const db::Value>) override { co_return nullptr; }
  Step<Result<std::unique_ptr<db::ITransaction>>> begin(db::IsolationLevel) override { co_return nullptr; }
  Step<Result<void>> close() override { co_return Result<void>{}; }
  Step<bool> ping() override {
    pinging = true;
    co_await sleep(5);
    co_return false; // so another has to be made
  }
  bool &pinging;
};

TEST_F(RunAhead, PoolGoesAwayWhileItMakesAConnection) {
  run([this]() -> Task<void> {
    bool pinging = false;
    int made = 0;
    auto pool = std::make_unique<db::ConnectionPool>(
        [&, big = std::string(100, 'x')]() -> Task<Result<std::unique_ptr<db::IConnection>>> {
          EXPECT_EQ(big.size(), 100U) << "the function is still there";
          ++made;
          co_return std::make_unique<Fake>(pinging);
        },
        db::PoolConfig{.min_size = 0, .max_size = 1, .check_after_ms = 0});
    { const auto c = co_await pool->acquire(); EXPECT_TRUE(c); }
    bool done = false;
    dispatcher.spawn([](Step<Result<std::unique_ptr<db::IConnection>>> s, bool &end) -> Task<void> {
      EXPECT_TRUE(co_await s);
      end = true;
    }(pool->acquire(), done));
    while (!pinging) co_await sleep(1);
    pool.reset();
    while (!done) co_await sleep(1);
    EXPECT_EQ(made, 2);
  });
}

TEST_F(RunAhead, PlacesInAPoolAreNotLost) {
  run([]() -> Task<void> {
    bool pinging = false;
    db::ConnectionPool pool([&]() -> Task<Result<std::unique_ptr<db::IConnection>>> { co_return std::make_unique<Fake>(pinging); },
                            {.min_size = 0, .max_size = 1, .acquire_timeout_ms = 20});
    for (int i = 0; i < 5; ++i) { const auto dropped = pool.acquire(); } // nobody awaits it
    EXPECT_EQ(pool.active_count(), 0U);
    auto one = co_await db::PooledConnection::acquire(pool);
    EXPECT_TRUE(one);
    { const auto dropped = pool.acquire(); } // would have to wait
    EXPECT_EQ((co_await pool.acquire()).error(), std::errc::timed_out);
    one->release();
    EXPECT_EQ(pool.idle_count(), 1U);
    for (int i = 0; i < 5; ++i) { const auto dropped = pool.acquire(); } // is there, and goes back
    EXPECT_EQ(pool.idle_count(), 1U);
    EXPECT_TRUE(co_await pool.acquire());
  });
}

} // namespace
