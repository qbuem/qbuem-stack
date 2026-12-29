/**
 * @file shm_call_test.cpp
 * @brief SHMServer and SHMClient: every kind of handler, clients that give up, processes that are killed.
 */

#include "test.hpp"

#include "reactor_kinds.hpp"

#include <qbuem/core/awaiters.hpp>
#include <qbuem/core/cancel.hpp>
#include <qbuem/core/dispatcher.hpp>
#include <qbuem/shm/shm_call.hpp>

#include <atomic>
#include <chrono>
#include <csignal>
#include <future>
#include <random>
#include <stdexcept>
#include <string>
#include <sys/wait.h>
#include <thread>

using namespace qbuem;
using namespace qbuem::shm;
using namespace std::chrono_literals;

namespace {

struct Name {
  std::string s = "qc" + std::to_string(::getpid()) + "." + std::to_string(++count);
  ~Name() { (void)SHMServer::unlink(s); }
  operator std::string_view() const { return s; } // NOLINT
  static inline int count = 0;
};
SHMServer::Ptr server(const Name &n, SHMCallOptions o = {}) {
  auto r = SHMServer::create(n, o);
  EXPECT_TRUE(r) << r.error().message();
  return r ? std::move(*r) : nullptr;
}
SHMClient::Ptr client(const Name &n) {
  auto r = SHMClient::open(n);
  EXPECT_TRUE(r) << r.error().message();
  return r ? std::move(*r) : nullptr;
}
template <typename Pred>
bool eventually(Pred p) {
  for (const auto end = std::chrono::steady_clock::now() + 20s; std::chrono::steady_clock::now() < end;) {
    if (p()) return true;
    std::this_thread::sleep_for(200us);
  }
  return p();
}
struct Loop {
  Dispatcher d;
  std::jthread t;
  explicit Loop(ReactorKind kind = ReactorKind::Default) : d(2, kind), t([this] { d.run(); }) {}
  ~Loop() { d.stop(); }
};
/// Run `f` on a thread of the loop, and give back what it returns.
template <typename F>
auto on(Loop &l, size_t thread, F f) {
  using R = typename decltype(f())::value_type;
  auto result = std::make_shared<std::promise<R>>();
  l.d.spawn_on(thread, [](F g, std::shared_ptr<std::promise<R>> p) -> Task<void> { p->set_value(co_await g()); }(std::move(f), result));
  auto future = result->get_future();
  if (future.wait_for(30s) != std::future_status::ready) {
    ADD_FAILURE() << "hangs";
    ::abort();
  }
  return future.get();
}
/// A server that answers in the background until this ends.
template <typename Start>
struct Serving {
  Loop &loop;
  SHMServer &s;
  std::atomic<bool> ended{false};
  Serving(Loop &l, SHMServer &server, Start start) : loop(l), s(server) {
    loop.d.spawn_on(0, [](Start f, SHMServer &srv, std::atomic<bool> &e) -> Task<void> {
      co_await f(srv);
      e = true;
    }(std::move(start), s, ended));
  }
  ~Serving() {
    s.stop();
    EXPECT_TRUE(eventually([&] { return ended.load(); }));
  }
};

struct Order {
  uint64_t id;
  double price;
};
template <typename F>
pid_t in_child(F f) {
  const pid_t p = ::fork();
  if (p == 0) {
    f();
    ::_exit(0);
  }
  return p;
}
void kill_child(pid_t p) {
  ::kill(p, SIGKILL);
  int status = 0;
  ::waitpid(p, &status, 0);
  EXPECT_TRUE(WIFSIGNALED(status)) << WEXITSTATUS(status);
}
/// Run a coroutine in a thread without a reactor: every wait blocks.
template <typename T>
T blocking(Task<T> t) {
  std::optional<T> v;
  auto all = [](Task<T> inner, std::optional<T> &out) -> Task<void> { out = co_await std::move(inner); }(std::move(t), v);
  (void)all.resume();
  return std::move(*v);
}
Task<std::string> ask(SHMClient &c, std::string text) {
  const auto r = co_await c.call(text);
  co_return r ? std::string(r->text()) : "error: " + r.error().message();
}

} // namespace

class SHMCalls : public ::testing::TestWithParam<NamedReactor> {};
INSTANTIATE_TEST_SUITE_P(Reactors, SHMCalls, ::testing::ValuesIn(kinds()), [](const auto &i) { return i.param.first; });

TEST_P(SHMCalls, EveryKindOfHandler) {
  Loop loop(GetParam().second);
  const auto with = [&](auto start, auto check) {
    const Name name;
    auto s = server(name, {.calls = 4, .max_request = 100, .max_response = 200});
    auto c = client(name);
    const Serving serving(loop, *s, start);
    EXPECT_TRUE(on(loop, 1, [&]() -> Task<bool> { co_return co_await check(*c); }));
  };
  // text to text
  with([](SHMServer &s) { return s.serve([](std::string_view t) { return std::string(t) + "!"; }); },
       [](SHMClient &c) -> Task<bool> {
         for (size_t n = 0; n <= 100; ++n) {
           const std::string t(n, 'x');
           const auto r = co_await c.call(t);
           if (!r || r->text() != t + "!") co_return false;
         }
         const auto r = co_await c.call(std::string(101, 'x'));
         co_return !r && r.error() == std::errc::message_size;
       });
  // too long, an error, an exception, an error of its own
  with([](SHMServer &s) {
         return s.serve([](std::string_view t) -> Result<std::string> {
           if (t == "long") return std::string(201, 'x');
           if (t == "throw") throw std::runtime_error("no");
           if (t == "future") return std::unexpected(std::make_error_code(std::future_errc::no_state));
           if (t == "none") return std::unexpected(std::make_error_code(std::errc::no_such_file_or_directory));
           return std::string(200, 'x');
         });
       },
       [](SHMClient &c) -> Task<bool> {
         const auto fails = [&](std::string_view t, std::errc e) -> Task<bool> {
           const auto r = co_await c.call(t);
           co_return !r && r.error() == e;
         };
         bool all = co_await fails("long", std::errc::message_size);
         if (!co_await fails("throw", std::errc::io_error)) all = false;
         if (!co_await fails("future", std::errc::io_error)) all = false;
         if (!co_await fails("none", std::errc::no_such_file_or_directory)) all = false;
         const auto r = co_await c.call("ok");
         co_return all && r && r->size() == 200;
       });
  // values
  with([](SHMServer &s) { return s.serve<Order>([](const Order &o) { return Order{.id = o.id + 1, .price = o.price * 2}; }); },
       [](SHMClient &c) -> Task<bool> {
         const Result<Order> r = co_await c.call<Order>(Order{.id = 1, .price = 2.5});
         const auto wrong_request = co_await c.call<Order>("abc");
         const auto wrong_answer = co_await c.call<int>(Order{});
         const auto ignored = co_await c.call<void>(Order{});
         co_return r && r->id == 2 && r->price == 5 && !wrong_request && wrong_request.error() == std::errc::bad_message &&
             !wrong_answer && wrong_answer.error() == std::errc::bad_message && ignored;
       });
  // bytes, written where they lie
  with([](SHMServer &s) {
         return s.serve([](std::span<const std::byte> in, std::span<std::byte> out) -> size_t {
           std::ranges::reverse_copy(in, out.begin());
           return in.size() == 7 ? 1000 : in.size();
         });
       },
       [](SHMClient &c) -> Task<bool> {
         const std::array<std::byte, 3> b{std::byte{1}, std::byte{2}, std::byte{3}};
         const auto r = co_await c.call(b);
         const auto too_long = co_await c.call("1234567");
         co_return r && r->size() == 3 && r->bytes()[0] == std::byte{3} && !too_long && too_long.error() == std::errc::message_size;
       });
  // nothing, and tasks that wait
  with([](SHMServer &s) { return s.serve([](std::string_view) {}); },
       [](SHMClient &c) -> Task<bool> { co_return (co_await c.call("a"))->size() == 0; });
  with([](SHMServer &s) {
         return s.serve([](std::string_view t) -> Task<Result<std::string>> {
           co_await AsyncSleep(1);
           if (t.empty()) throw std::runtime_error("no");
           co_return std::string(t);
         });
       },
       [](SHMClient &c) -> Task<bool> {
         const auto r = co_await c.call("later");
         const auto e = co_await c.call("");
         co_return r && r->text() == "later" && !e && e.error() == std::errc::io_error;
       });
  with([](SHMServer &s) { return s.serve([](std::string_view) -> Task<void> { co_await AsyncSleep(1); }); },
       [](SHMClient &c) -> Task<bool> { co_return (co_await c.call<void>("a")).has_value(); });
}

// Many coroutines of many clients: each gets its own answer, also when both sides sleep in between.
TEST_P(SHMCalls, ManyAtTheSameTime) {
  const Name name;
  auto s = server(name, {.calls = 100, .max_request = 64, .max_response = 64});
  Loop loop(GetParam().second);
  const Serving serving(loop, *s, [](SHMServer &srv) {
    return srv.serve<uint64_t>([](uint64_t n) -> Task<uint64_t> {
      if (n % 7 == 0) co_await AsyncSleep(std::chrono::microseconds(n % 300));
      co_return n * n;
    });
  });
  std::vector<SHMClient::Ptr> clients;
  for (int i = 0; i < 4; ++i) clients.push_back(client(name));
  std::atomic<int> running{0};
  std::atomic<int> bad{0};
  constexpr uint64_t kEach = 400;
  for (uint64_t k = 0; k < 80; ++k) {
    ++running;
    loop.d.spawn_on(1, [](SHMClient &c, uint64_t k, std::atomic<int> &r, std::atomic<int> &b) -> Task<void> {
      for (uint64_t i = 0; i < kEach; ++i) {
        const uint64_t n = k * 100'000 + i;
        const auto a = co_await c.call<uint64_t>(n);
        if (!a || *a != n * n) ++b;
        if (i % 100 == k) co_await AsyncSleep(2);
      }
      --r;
    }(*clients[k % 4], k, running, bad));
  }
  EXPECT_TRUE(eventually([&] { return running == 0; }));
  EXPECT_EQ(bad, 0);
}

TEST_P(SHMCalls, ClientsThatGiveUp) {
  const Name name;
  auto s = server(name, {.calls = 2});
  auto c = client(name);
  Loop loop(GetParam().second);
  std::atomic<int> begun{0};
  std::atomic<bool> go_on{false};
  {
    const Serving serving(loop, *s, [&](SHMServer &srv) {
      return srv.serve([&](std::string_view t) -> Task<std::string> {
        ++begun;
        while (t == "slow" && !go_on) co_await AsyncSleep(1);
        co_return std::string(t);
      });
    });
    // Both places are busy with calls nobody waits for any more, then they are free again.
    EXPECT_TRUE(on(loop, 1, [&]() -> Task<bool> {
      for (int i = 0; i < 2; ++i) {
        const auto r = co_await with_timeout([](SHMClient &cl) -> Task<int> { co_return (co_await cl.call("slow")) ? 1 : 2; }(*c), 200ms); // long enough that it has begun
        if (r) co_return false;
      }
      const auto none = co_await c->call("a");
      if (none || none.error() != std::errc::resource_unavailable_try_again) co_return false;
      go_on = true;
      for (const std::string_view text : {"b", "c"}) {
        auto r = co_await c->call(text);
        for (int i = 0; !r && i < 5000; ++i) { // until a place is free
          co_await AsyncSleep(1);
          r = co_await c->call(text);
        }
        if (!r || r->text() != text) co_return false;
      }
      co_return true;
    }));
    EXPECT_EQ(begun, 4);
  }
  // Nobody serves: what is given up in time is never done.
  EXPECT_TRUE(on(loop, 1, [&]() -> Task<bool> {
    const auto r = co_await with_timeout([](SHMClient &cl) -> Task<int> { co_return (co_await cl.call("never")) ? 1 : 2; }(*c), 5ms);
    co_return !r;
  }));
  s.reset();
  EXPECT_EQ(on(loop, 1, [&]() -> Task<std::error_code> { co_return (co_await c->call("x")).error(); }), std::errc::connection_refused);
  s = server(name, {.calls = 2});
  const Serving again(loop, *s, [&](SHMServer &srv) { return srv.serve([](std::string_view t) { return std::string(t); }); });
  EXPECT_EQ(on(loop, 1, [&]() -> Task<std::string> { co_return co_await ask(*c, "y"); }), "y");
  EXPECT_EQ(begun, 4);
}

TEST_P(SHMCalls, ServerOrClientEndsWhileSomebodyWaits) {
  const Name name;
  auto s = server(name);
  auto c = client(name);
  Loop loop(GetParam().second);
  std::atomic<int> result{0};
  const auto ask_and_wait = [&] {
    result = 0;
    loop.d.spawn_on(1, [](SHMClient &cl, std::atomic<int> &r) -> Task<void> { r = (co_await cl.call("x")).error().value(); }(*c, result));
    std::this_thread::sleep_for(20ms); // it sleeps now
    EXPECT_EQ(result, 0);
  };
  ask_and_wait();
  s.reset();
  EXPECT_TRUE(eventually([&] { return result == ECONNREFUSED; }));
  s = server(name);
  ask_and_wait();
  c->stop();
  EXPECT_TRUE(eventually([&] { return result == ECANCELED; }));
}

TEST(SHMCall, Names) {
  const Name name;
  EXPECT_EQ(SHMClient::open(name).error(), std::errc::no_such_file_or_directory);
  EXPECT_FALSE(SHMServer::create(name, {.calls = 0}));
  EXPECT_FALSE(SHMServer::create(name, {.calls = 449}));
  auto s = server(name);
  EXPECT_EQ(SHMServer::create(name).error(), std::errc::address_in_use);
  auto old = client(name);
  s.reset();
  s = server(name, {.max_request = 5000}); // does not fit into the memory there is
  EXPECT_EQ(client(name)->max_request(), 5000U);
  EXPECT_EQ(blocking(ask(*old, "x")).substr(0, 6), "error:");
}

TEST(SHMCall, WithoutAReactor) {
  const Name name;
  auto s = server(name);
  std::jthread t([&] {
    auto serve = s->serve([](std::string_view v) { return std::string(v) + "."; });
    (void)serve.resume();
  });
  auto c = client(name);
  for (int i = 0; i < 200; ++i) {
    EXPECT_EQ(blocking(ask(*c, std::to_string(i))), std::to_string(i) + ".");
    if (i % 50 == 0) std::this_thread::sleep_for(3ms);
  }
  s->stop();
  t.join();
}

// ─── Processes that are killed ───────────────────────────────────────────────

TEST(SHMCallProcesses, ServersThatAreKilled) {
  const Name name;
  server(name).reset();
  auto c = client(name);
  int refused = 0;
  int reset = 0;
  int good = 0;
  uint64_t n = 0;
  for (int round = 0; round < 5; ++round) {
    const pid_t p = in_child([&] {
      auto s = SHMServer::create(name);
      if (!s) ::_exit(3);
      auto serve = (*s)->serve<uint64_t>([](uint64_t v) {
        if (v % 5000 == 4999) ::pause(); // killed while it works on it
        return v + 1;
      });
      (void)serve.resume();
    });
    for (bool up = false;;) {
      const auto r = blocking([](SHMClient &cl, uint64_t v) -> Task<Result<uint64_t>> { co_return co_await cl.call<uint64_t>(v); }(*c, n));
      if (r) {
        ASSERT_EQ(*r, n + 1);
        ++n, ++good;
        up = true;
        if (n % 5000 == 4999) std::jthread([p] { std::this_thread::sleep_for(20ms), ::kill(p, SIGKILL); }).detach();
        continue;
      }
      if (r.error() == std::errc::connection_reset) {
        ++reset, ++n; // not again
        break;
      }
      ASSERT_EQ(r.error(), std::errc::connection_refused);
      ++refused;
      ASSERT_FALSE(up);
      std::this_thread::sleep_for(1ms);
    }
    int status = 0;
    ::waitpid(p, &status, 0);
    EXPECT_TRUE(WIFSIGNALED(status)) << WEXITSTATUS(status);
  }
  EXPECT_EQ(reset, 5);
  EXPECT_GT(good, 5 * 4000);
}

// What had not been begun is done by the next one, once.
TEST(SHMCallProcesses, TheNextServerGoesOn) {
  const Name name;
  const pid_t p = in_child([&] {
    auto s = SHMServer::create(name);
    ::pause();
    (void)s;
  });
  ASSERT_TRUE(eventually([&] { return SHMClient::open(name).has_value(); }));
  auto c = client(name);
  std::atomic<int> done{0};
  Loop loop;
  for (int i = 0; i < 10; ++i)
    loop.d.spawn_on(1, [](SHMClient &cl, std::atomic<int> &d) -> Task<void> {
      while (!(co_await cl.call("x"))) co_await AsyncSleep(1); // refused if it looked in between
      ++d;
    }(*c, done));
  std::this_thread::sleep_for(20ms);
  kill_child(p);
  auto s = server(name);
  std::atomic<int> times{0};
  const Serving serving(loop, *s, [&](SHMServer &srv) { return srv.serve([&](std::string_view) { ++times; }); });
  EXPECT_TRUE(eventually([&] { return done == 10; }));
  EXPECT_EQ(times, 10);
}

TEST(SHMCallProcesses, ClientsThatAreKilled) {
  const Name name;
  auto s = server(name, {.calls = 6});
  Loop loop;
  const Serving serving(loop, *s, [](SHMServer &srv) {
    return srv.serve([](std::string_view t) -> Task<std::string> {
      if (t.size() % 16 == 3) co_await AsyncSleep(100us);
      co_return std::string(t);
    });
  });
  for (int round = 0; round < 40; ++round) {
    const pid_t p = in_child([&] {
      auto c = SHMClient::open(name);
      if (!c) ::_exit(3);
      for (size_t n = 0;; ++n) {
        const std::string t(n % 1000, static_cast<char>('a' + n % 26));
        auto all = [](SHMClient &cl, std::string_view text) -> Task<void> {
          const auto r = co_await cl.call(text);
          if (r && r->text() != text) ::_exit(4);
          if (!r && r.error() != std::errc::resource_unavailable_try_again) ::_exit(5);
        }(**c, t);
        (void)all.resume();
      }
    });
    std::this_thread::sleep_for(std::chrono::microseconds(3000 + round * 137));
    kill_child(p);
    // Their places are found again. One may still be in work.
    auto c = client(name);
    std::vector<SHMClient::Ptr> others;
    ASSERT_TRUE(eventually([&] { return blocking(ask(*c, "still there")) == "still there"; }));
  }
}

// Whatever is in the memory: nothing outside of it is read or written.
TEST(SHMCallProcesses, DamagedMemory) {
  const Name name;
  std::mt19937 random(7);
  for (int round = 0; round < 40; ++round) {
    auto s = server(name, {.calls = 3, .max_request = 40, .max_response = 40});
    auto c = client(name);
    ASSERT_TRUE(s && c);
    auto seg = SHMSegment::open(name);
    ASSERT_TRUE(seg);
    auto *words = static_cast<std::atomic<uint32_t> *>(seg->base());
    const size_t n = seg->size() / 4;
    const auto seed = static_cast<uint32_t>(random());
    const pid_t damages = in_child([&] {
      std::mt19937 any(seed);
      for (;;) words[16 + any() % (std::min<size_t>(n, 400) - 16)].store(static_cast<uint32_t>(any()) >> any() % 32);
    });
    std::jthread serves([&] {
      auto all = s->serve([](std::string_view t) { return std::string(t); });
      (void)all.resume();
    });
    const auto until = std::chrono::steady_clock::now() + 5ms;
    while (std::chrono::steady_clock::now() < until) {
      std::jthread stops([&] { std::this_thread::sleep_for(3ms), c->stop(); });
      (void)blocking(ask(*c, "text"));
    }
    kill_child(damages);
    s->stop();
    serves.join();
    c.reset();
    s.reset();
    (void)SHMServer::unlink(name);
  }
}
