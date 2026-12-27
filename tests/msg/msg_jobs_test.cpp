/**
 * @file msg_jobs_test.cpp
 * @brief Long work and all that can go wrong with it, and modules behind routes of the web server.
 */

#include "msg_link_test.hpp"

#include <qbuem/core/offload_pool.hpp>
#include <qbuem/http/fetch.hpp>
#include <qbuem/msg.hpp>
#include <qbuem/msg/expose.hpp>

#include <atomic>
#include <map>
#include <stdexcept>

using namespace link_test;

namespace work {
struct Sum {
  std::string kind;
  int64_t n = 0;
};
struct Square {
  int64_t n = 0;
};
} // namespace work

namespace {

using Squares = Jobs<work::Sum, work::Square>;

struct Changes { // on_change: is each what must follow?
  auto hear() {
    return [this](const Squares::Status &s, const work::Sum &, const std::string &) {
      const std::lock_guard lock(mu);
      auto [it, is_new] = last.try_emplace(s.id, s);
      started += is_new ? 1 : 0;
      ended += s.ended() ? 1 : 0;
      wrong += is_new ? (s.version != 1 ? 1 : 0) : (it->second.ended() || s.version != it->second.version + 1 ? 1 : 0);
      it->second = s;
    };
  }
  std::mutex mu;
  std::map<uint64_t, Squares::Status> last;
  int started = 0, ended = 0, wrong = 0;
};

struct Fixture {
  explicit Fixture(Squares::Options o = {}) : jobs(with(std::move(o))), client(jobs.client()) {
    loop.d.spawn_on(0, jobs.run([this](Squares::Run job) { return calculate(std::move(job)); }));
  }
  ~Fixture() {
    jobs.close();
    jobs.give_up();
    loop.end();
    EXPECT_EQ(changes.started, changes.ended);
    EXPECT_EQ(changes.wrong, 0);
  }
  Squares::Options with(Squares::Options o) {
    o.first_pause = 2ms;
    if (!o.on_change) o.on_change = changes.hear();
    return o;
  }
  Task<Result<work::Square>> calculate(Squares::Run job) {
    const std::string kind = job.question().kind;
    const int64_t n = job.question().n;
    ++begun;
    if (kind == "flaky" && job.attempt() < 3) co_return unexpected(std::make_error_code(std::errc::connection_refused));
    if (kind == "down") co_return unexpected(std::make_error_code(std::errc::connection_refused));
    if (kind == "broken") co_return unexpected(std::make_error_code(std::errc::permission_denied));
    if (kind == "throws") throw std::runtime_error("a mistake");
    if (kind == "stuck") {
      co_await sleep(300ms); // does not look at stop()
      ++came_back;
      co_return work::Square{n};
    }
    for (int i = 1; i <= (kind == "slow" ? 100'000 : 4); ++i) {
      if (job.stop().stop_requested()) {
        ++saw_stop;
        co_return unexpected(std::make_error_code(std::errc::operation_canceled));
      }
      co_await pool.run([&] { job.progress(25 * i); });
      if (kind == "slow") co_await sleep(1ms);
    }
    co_return work::Square{n * n};
  }
  template <typename F>
  void run(F f) {
    outside.run(f);
  }

  Changes changes;
  std::atomic<int> begun{0}, came_back{0}, saw_stop{0};
  OffloadPool pool{2};
  Squares jobs;
  Squares::Client client;
  Loop loop;
  Loop outside;
};

} // namespace

TEST(MsgJobs, TheUsualWay) {
  Fixture f;
  f.run([&]() -> Task<void> {
    const auto s = co_await f.client.start({"", 7});
    EXPECT_TRUE(s && s->state <= JobState::Running && s->id > 0 && s->id < uint64_t{1} << 53U);
    if (!s) co_return;
    uint64_t seen = 0;
    for (;;) { // may miss one that did not last
      const auto now = co_await f.client.look(s->id, seen, 10s);
      EXPECT_TRUE(now && now->version > seen);
      if (!now) co_return;
      seen = now->version;
      if (now->ended()) break;
    }
    EXPECT_GE(seen, 3U); // waiting, running, done
    const auto end = co_await f.client.wait(s->id, 10s);
    EXPECT_TRUE(end && end->state == JobState::Done && end->result.n == 49 && end->percent == 100 && end->attempts == 1 && !end->error());
  });
}
TEST(MsgJobs, WhatFails) {
  Fixture f;
  f.run([&]() -> Task<void> {
    const auto whole = [&](std::string kind, std::chrono::milliseconds limit = 10s) -> Task<Result<Squares::Status>> {
      const auto s = co_await f.client.start({kind, 5}, {.key = {}, .limit = limit});
      if (!s) co_return s;
      co_return co_await f.client.wait(s->id, 10s);
    };
    auto s = co_await whole("flaky");
    EXPECT_TRUE(s && s->state == JobState::Done && s->attempts == 3);
    s = co_await whole("down");
    EXPECT_TRUE(s && s->state == JobState::Failed && s->attempts == 3 && s->error() == std::errc::connection_refused);
    s = co_await whole("broken");
    EXPECT_TRUE(s && s->state == JobState::Failed && s->attempts == 1 && s->error() == std::errc::permission_denied);
    s = co_await whole("throws");
    EXPECT_TRUE(s && s->state == JobState::Failed && s->error() == std::errc::state_not_recoverable);
    s = co_await whole("slow", 30ms);
    EXPECT_TRUE(s && s->state == JobState::Failed && s->error() == std::errc::timed_out);
    const auto t = std::chrono::steady_clock::now();
    s = co_await whole("stuck", 30ms);
    EXPECT_TRUE(s && s->error() == std::errc::timed_out);
    s = co_await whole(""); // there is only one worker, and it did not wait for that one
    EXPECT_TRUE(s && s->state == JobState::Done);
    EXPECT_LT(std::chrono::steady_clock::now() - t, 280ms);
    EXPECT_EQ(f.came_back.load(), 0);
    s = co_await f.client.look(12345);
    EXPECT_TRUE(is(s, std::errc::no_such_file_or_directory));
    EXPECT_TRUE(is(co_await f.client.start({"", 1}, {.key = {}, .limit = 0ms}), std::errc::argument_out_of_domain));
    EXPECT_TRUE(is(co_await f.client.start({"", 1}, {.key = {}, .limit = std::chrono::hours(100'000)}), std::errc::argument_out_of_domain));
  });
}
TEST(MsgJobs, TheSameKeyIsTheSameJob) {
  Fixture f;
  f.run([&]() -> Task<void> {
    const auto a = co_await f.client.start({"", 3}, {.key = "k"});
    const auto b = co_await f.client.start({"", 3}, {.key = "k"});
    EXPECT_TRUE(a && b && a->id == b->id);
    EXPECT_TRUE(is(co_await f.client.start({"", 4}, {.key = "k"}), std::errc::invalid_argument));
    if (a) (void)co_await f.client.wait(a->id, 10s);
    const auto c = co_await f.client.start({"", 3}, {.key = "k"}); // also when it has ended
    EXPECT_TRUE(c && c->state == JobState::Done && c->result.n == 9);
    EXPECT_EQ(f.begun.load(), 1);
  });
}
TEST(MsgJobs, TooMuch) {
  Fixture f({.workers = 2, .waiting = 4});
  f.run([&]() -> Task<void> {
    std::vector<uint64_t> ids;
    for (int i = 0; i < 2; ++i) {
      const auto s = co_await f.client.start({"slow", i});
      if (s) ids.push_back(s->id);
      if (s) (void)co_await f.client.look(s->id, 1, 10s); // now a worker has it
    }
    for (int i = 0; i < 4; ++i) {
      const auto s = co_await f.client.start({"slow", i});
      if (s) ids.push_back(s->id);
    }
    EXPECT_EQ(ids.size(), 6U);
    if (ids.size() != 6) co_return;
    const auto refused = co_await f.client.start({"slow", 1});
    EXPECT_TRUE(is(refused, std::errc::no_buffer_space) && surely_not_done(refused.error()));
    auto s = co_await f.client.cancel(ids[5]); // one that waits
    EXPECT_TRUE(s && s->state == JobState::Cancelled && s->attempts == 0 && s->error() == std::errc::operation_canceled);
    s = co_await f.client.start({"", 1}, {.key = {}, .limit = 20ms}); // so there is room
    EXPECT_TRUE(s);
    if (s) s = co_await f.client.wait(s->id, 10s);
    EXPECT_TRUE(s && s->error() == std::errc::timed_out && s->attempts == 0); // nobody had the time to begin
    s = co_await f.client.cancel(ids[0]); // one that runs
    EXPECT_TRUE(s);
    s = co_await f.client.wait(ids[0], 10s);
    EXPECT_TRUE(s && s->state == JobState::Cancelled);
    EXPECT_GE(f.saw_stop.load(), 1);
    f.jobs.give_up();
    for (const uint64_t id : ids) {
      s = co_await f.client.wait(id, 10s);
      EXPECT_TRUE(s && s->state == JobState::Cancelled);
    }
    s = co_await f.client.start({"", 2});
    EXPECT_TRUE(s);
    if (s) s = co_await f.client.wait(s->id, 10s);
    EXPECT_TRUE(s && s->result.n == 4);
  });
}
TEST(MsgJobs, OldOnesAreForgotten) {
  Fixture f({.keep = 10});
  f.run([&]() -> Task<void> {
    uint64_t first = 0;
    for (int i = 0; i < 30; ++i) {
      const auto s = co_await f.client.start({"", i}, {.key = std::to_string(i)});
      EXPECT_TRUE(s);
      if (!s) co_return;
      if (i == 0) first = s->id;
      (void)co_await f.client.wait(s->id, 10s);
    }
    EXPECT_TRUE(is(co_await f.client.look(first), std::errc::no_such_file_or_directory));
    EXPECT_TRUE(co_await f.client.look(first + 29));
    const auto s = co_await f.client.start({"broken", 0}, {.key = "0"}); // and their keys
    EXPECT_TRUE(s && s->id == first + 30);
  });
}
TEST(MsgJobs, Closing) {
  auto f = std::make_unique<Fixture>();
  f->run([&]() -> Task<void> {
    const auto a = co_await f->client.start({"", 2});
    const auto b = co_await f->client.start({"", 3});
    f->jobs.close();
    const auto late = co_await f->client.start({"", 4});
    EXPECT_TRUE(is(late, std::errc::operation_canceled) || is(late, std::errc::not_connected)) << (late ? "taken" : late.error().message());
    EXPECT_TRUE(a && b);
  });
  EXPECT_EQ(f->loop.d.drain(10s), 0U); // both have ended, and so has run()
  EXPECT_EQ(f->changes.ended, 2);
  for (const auto &[id, s] : f->changes.last) EXPECT_EQ(s.state, JobState::Done);
}
TEST(MsgJobs, FromManyThreads) {
  Fixture f({.workers = 8, .waiting = 10'000, .keep = 10'000});
  std::vector<std::thread> threads;
  for (int64_t t = 0; t < 4; ++t)
    threads.emplace_back([&, t] {
      Loop mine;
      mine.run([&]() -> Task<void> {
        std::vector<std::pair<uint64_t, int64_t>> all;
        for (int64_t i = 0; i < 200; ++i) {
          const auto s = co_await f.client.start({"", t * 1000 + i});
          EXPECT_TRUE(s);
          if (s) all.emplace_back(s->id, t * 1000 + i);
          if (s && i % 10 == 0) (void)co_await f.client.cancel(s->id);
        }
        for (const auto &[id, n] : all) {
          const auto s = co_await f.client.wait(id, 30s);
          EXPECT_TRUE(s && (s->state == JobState::Cancelled || s->result.n == n * n));
        }
      });
    });
  for (auto &t : threads) t.join();
}
TEST(MsgJobs, BehindADoor) {
  Fixture f;
  auto door = Door::listen("shm:" + a_name());
  ASSERT_TRUE(door);
  auto tcp = Door::listen("tcp::0");
  ASSERT_TRUE(tcp);
  tcp->open("squares", f.jobs.address());
  Loop doors;
  doors.d.spawn_on(0, tcp->serve());
  auto link = Link::to("tcp::" + std::to_string(tcp->port()));
  ASSERT_TRUE(link);
  const Squares::Client client(link->address<Squares::Api>("squares"));
  f.outside.d.spawn_on(0, link->run());
  f.run([&]() -> Task<void> {
    EXPECT_TRUE(co_await link->ready(10s));
    auto s = co_await client.start({"flaky", 6});
    EXPECT_TRUE(s);
    if (s) s = co_await client.wait(s->id, 10s);
    EXPECT_TRUE(s && s->result.n == 36 && s->attempts == 3);
    s = co_await client.start({"down", 6});
    if (s) s = co_await client.wait(s->id, 10s);
    EXPECT_TRUE(s && s->error() == std::errc::connection_refused);
  });
  link->close();
  tcp->close();
}

// ─── expose() ────────────────────────────────────────────────────────────────

namespace web {
struct Twice {
  using Answer = int64_t;
  int64_t n = 0;
};
struct Nothing {
  using Answer = void;
};
struct Event {
  int64_t n = 0;
};
using Api = Protocol<Twice, Nothing, Event>;
struct Module {
  static Result<int64_t> on(Twice &m) {
    switch (m.n) {
    case 1: return std::unexpected(std::make_error_code(std::errc::invalid_argument));
    case 2: return std::unexpected(std::make_error_code(std::errc::permission_denied));
    case 3: return std::unexpected(std::make_error_code(std::errc::no_such_file_or_directory));
    case 4: return std::unexpected(std::make_error_code(std::errc::file_exists));
    case 5: throw std::runtime_error("secret");
    case 6: return std::unexpected(std::make_error_code(std::errc::timed_out));
    default: return 2 * m.n;
    }
  }
  static void on(Nothing & /*m*/) {}
  void on(Event &m) { events += m.n; }
  std::atomic<int64_t> events{0};
};
struct Json { // so little that no library is needed
  template <typename T>
  static Result<T> read(std::string_view text) {
    if (text == "throw") throw std::runtime_error("no JSON");
    T v{};
    if constexpr (requires { v.n; }) {
      const size_t at = text.find(':');
      if (!text.starts_with('{') || at == std::string_view::npos) return std::unexpected(std::make_error_code(std::errc::bad_message));
      v.n = std::stoll(std::string(text.substr(at + 1)));
    }
    return v;
  }
  template <typename T>
  static std::string write(const T &v) { return std::to_string(v); }
};
} // namespace web

TEST(MsgExpose, AllAnswers) {
  Loop loop;
  Inbox<web::Api> box(16);
  web::Module module;
  loop.d.spawn_on(0, box.serve(module));
  App app(1);
  expose<web::Twice, web::Json>(app, "/twice", box.address(), 5s);
  expose<web::Nothing, web::Json>(app, "/nothing", box.address(), 5s);
  expose<web::Event, web::Json>(app, "/event", box.address());
  std::thread serving([&] { EXPECT_TRUE(app.listen(0)); });
  ASSERT_TRUE(eventually([&] { return app.port() != 0; }));
  Loop outside;
  outside.run([&]() -> Task<void> {
    FetchClient http;
    const auto post = [&](std::string path, std::string body, std::string type = "application/json") -> Task<std::pair<int, std::string>> {
      auto r = http.request("http://127.0.0.1:" + std::to_string(app.port()) + path);
      r.post().header("Content-Type", type).body(std::move(body));
      const auto a = co_await r.send();
      if (!a) co_return std::pair(0, a.error().message());
      co_return std::pair(static_cast<int>(a->status()), std::string(a->body()));
    };
    auto r = co_await post("/twice", R"({"n":21})");
    EXPECT_TRUE(r.first == 200 && r.second == "42");
    r = co_await post("/twice", R"({"n":21})", "Application/JSON ; charset=utf-8");
    EXPECT_EQ(r.first, 200);
    r = co_await post("/twice", R"({"n":21})", "text/plain");
    EXPECT_EQ(r.first, 415);
    r = co_await post("/twice", "nonsense");
    EXPECT_EQ(r.first, 400);
    r = co_await post("/twice", "throw");
    EXPECT_EQ(r.first, 400);
    int n = 0;
    for (const int status : {422, 403, 404, 409, 500, 504}) {
      r = co_await post("/twice", R"({"n":)" + std::to_string(++n) + "}");
      EXPECT_EQ(r.first, status);
      EXPECT_FALSE(r.second.contains("secret"));
    }
    r = co_await post("/nothing", "{}");
    EXPECT_TRUE(r.first == 204 && r.second.empty());
    r = co_await post("/event", R"({"n":5})");
    EXPECT_EQ(r.first, 202);
    r = co_await post("/nothing", "{}");
    EXPECT_EQ(module.events.load(), 5);
    box.close();
    r = co_await post("/twice", R"({"n":21})");
    EXPECT_EQ(r.first, 503);
    r = co_await post("/event", R"({"n":21})");
    EXPECT_EQ(r.first, 503);
  });
  app.stop();
  serving.join();
}
