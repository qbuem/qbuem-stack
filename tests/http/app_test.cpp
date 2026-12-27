/**
 * @file tests/http/app_test.cpp
 * @brief What an App offers besides connections: methods, probes, metrics, logs, errors, signals, several Apps at once.
 */

#include "test.hpp"

#include "blocking_io.hpp"
#include "quiet_port.hpp"
#include "reactor_kinds.hpp"

#include <fstream>
#include <filesystem>
#include <qbuem/middleware/request_id.hpp>
#include <qbuem/net/tcp_listener.hpp>
#include <qbuem/qbuem_stack.hpp>

#include <arpa/inet.h>
#include <atomic>
#include <chrono>
#include <csignal>
#include <memory>
#include <mutex>
#include <optional>
#include <netinet/in.h>
#include <string>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <thread>
#include <unistd.h>
#include <vector>

using namespace qbuem;
using namespace std::chrono_literals;

namespace {

int connect_to(uint16_t port, bool ipv6 = false) {
  sockaddr_storage a{};
  socklen_t size = sizeof(sockaddr_in);
  if (ipv6) {
    auto &x = reinterpret_cast<sockaddr_in6 &>(a);
    x.sin6_family = AF_INET6;
    x.sin6_addr = in6addr_loopback;
    x.sin6_port = htons(port);
    size = sizeof(x);
  } else {
    auto &x = reinterpret_cast<sockaddr_in &>(a);
    x.sin_family = AF_INET;
    x.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    x.sin_port = htons(port);
  }
  const int fd = ::socket(a.ss_family, SOCK_STREAM, 0);
  const timeval tv{10, 0};
  setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
  if (::connect(fd, reinterpret_cast<const sockaddr *>(&a), size) == 0) return fd;
  ::close(fd);
  return -1;
}
void put(int fd, std::string_view s) { EXPECT_EQ(blocking_write(fd, s.data(), s.size()), static_cast<ssize_t>(s.size())); }
std::string read_to_end(int fd) {
  std::string all;
  std::array<char, 4096> b; // NOLINT(cppcoreguidelines-pro-type-member-init)
  for (;;) {
    const ssize_t n = blocking_read(fd, b.data(), b.size());
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) break;
    all.append(b.data(), static_cast<size_t>(n));
  }
  ::close(fd);
  return all;
}
std::string ask(uint16_t port, const std::string &line, const std::string &more = {}, bool ipv6 = false) {
  const int fd = connect_to(port, ipv6);
  if (fd < 0) return "no connection";
  put(fd, line + " HTTP/1.1\r\nHost: x\r\nConnection: close\r\n" + more + "\r\n");
  return read_to_end(fd);
}
bool has(const std::string &all, std::string_view part) { return all.find(part) != std::string::npos; }
std::string body_of(const std::string &all) {
  const size_t at = all.find("\r\n\r\n");
  return at == std::string::npos ? all : all.substr(at + 4);
}

class AppTest : public testing::TestWithParam<std::pair<std::string, ReactorKind>> {
protected:
  AppTest() : app(1, GetParam().second) { app.set_signal_handling(false); }
  ~AppTest() override {
    if (!thread.joinable()) return;
    app.stop();
    thread.join();
  }
  uint16_t run(bool ipv6 = false) {
    thread = std::thread([this, ipv6] { EXPECT_TRUE(app.listen(0, ipv6)); });
    while (app.port() == 0) std::this_thread::sleep_for(1ms);
    return app.port();
  }
  App app;
  std::thread thread;
};

} // namespace

INSTANTIATE_TEST_SUITE_P(Reactors, AppTest, testing::ValuesIn(kinds()), [](const auto &i) { return i.param.first; });

// Middlewares for a part of the paths, and that nobody gets around them.
TEST_P(AppTest, AMiddlewareForAPath) {
  const auto root = std::filesystem::temp_directory_path() / ("qbuem_use_" + std::to_string(::getpid()));
  std::filesystem::create_directories(root / "private");
  std::ofstream(root / "private" / "a.txt") << "secret";
  std::ofstream(root / "b.txt") << "open";
  app.use("/private/", [](const Request &, Response &res) {
    res.status(401).body("no");
    return false;
  });
  std::atomic<int> late{0};
  app.use_async("/late", [&late](const Request &, Response &, NextFn next) -> Step<bool> {
    return [](std::atomic<int> *n, NextFn go) -> Task<bool> {
      ++*n;
      co_await go();
      co_return true;
    }(&late, std::move(next));
  });
  app.get("/privates", [](const Request &, Response &res) { res.body("others"); });
  app.get("/late/x", [](const Request &, Response &res) { res.body("x"); });
  app.get("/early", [](const Request &, Response &res) { res.body("e"); });
  app.serve_static("/", root.string());
  const uint16_t port = run();
  for (const char *path : {"/private", "/private/", "/private/a.txt", "//private/a.txt", "/./private/a.txt", "/%70rivate/a.txt", "/private%2fa.txt", "/%2e/private/a.txt", "/%2f%2Fprivate/a.txt",
                           "/PRIVATE/a.txt", "/private/./a.txt", "/private?x", "/private//a.txt"})
    EXPECT_TRUE(has(ask(port, std::string("GET ") + path), " 401 ")) << path;
  for (const char *path : {"/x/../private/a.txt", "/x/%2e%2e/private/a.txt"}) EXPECT_FALSE(has(ask(port, std::string("GET ") + path), "secret")) << path;
  EXPECT_EQ(body_of(ask(port, "GET /b.txt")), "open");
  EXPECT_EQ(body_of(ask(port, "GET /privates")), "others");
  for (const char *hidden : {".env", "sub/.key", ".git/config", ".well-known/.x", "sub/.well-known/x"}) {
    std::filesystem::create_directories((root / hidden).parent_path());
    std::ofstream(root / hidden) << "hidden";
    EXPECT_TRUE(has(ask(port, std::string("GET /") + hidden), " 404 ")) << hidden;
  }
  for (const char *path : {"/%2eenv", "/./.env", "//.env", "/sub%2f.key", "/sub/%2Ekey"}) EXPECT_FALSE(has(ask(port, std::string("GET ") + path), "hidden")) << path;
  std::ofstream(root / ".well-known" / "acme") << "for all";
  std::ofstream(root / "a.b.txt") << "dots";
  EXPECT_EQ(body_of(ask(port, "GET /.well-known/acme")), "for all");
  EXPECT_EQ(body_of(ask(port, "GET /a.b.txt")), "dots");
  EXPECT_EQ(body_of(ask(port, "GET /./b.txt")), "open");
  EXPECT_EQ(body_of(ask(port, "GET /early")), "e");
  EXPECT_EQ(late, 0);
  EXPECT_EQ(body_of(ask(port, "GET /late/x")), "x");
  EXPECT_EQ(late, 1);
  std::filesystem::remove_all(root);
}

// io_uring keeps files for longer than close(): nobody must be able to connect to a server that has ended.
TEST_P(AppTest, NobodyCanConnectAfterTheEnd) {
  app.get("/", [](const Request &, Response &res) { res.body("here"); });
  for (int round = 0; round < 30; ++round) {
    const uint16_t port = run();
    ASSERT_EQ(body_of(ask(port, "GET /")), "here");
    app.stop();
    thread.join();
    const int fd = connect_to(port);
    EXPECT_LT(fd, 0) << "round " << round;
    if (fd >= 0) ::close(fd);
  }
}

TEST_P(AppTest, EveryMethodHasItsHandler) {
  const auto say = [](std::string_view what) {
    return [what](const Request &, Response &res) { res.header("X-Did", what).body(what); };
  };
  app.get("/r", say("get"));
  app.post("/r", say("post"));
  app.put("/r", say("put"));
  app.del("/r", say("delete"));
  app.patch("/r", say("patch"));
  app.head("/r", say("head"));
  app.options("/r", [](const Request &, Response &res) -> Task<void> {
    res.body("options");
    co_return;
  });
  app.get("/only", say("get"));
  const uint16_t port = run();
  EXPECT_EQ(body_of(ask(port, "GET /r")), "get");
  EXPECT_EQ(body_of(ask(port, "POST /r")), "post");
  EXPECT_EQ(body_of(ask(port, "PUT /r")), "put");
  EXPECT_EQ(body_of(ask(port, "DELETE /r")), "delete");
  EXPECT_EQ(body_of(ask(port, "PATCH /r")), "patch");
  EXPECT_EQ(body_of(ask(port, "OPTIONS /r")), "options");
  EXPECT_TRUE(has(ask(port, "HEAD /r"), "X-Did: head\r\n"));
  EXPECT_TRUE(has(ask(port, "HEAD /only"), "X-Did: get\r\n")) << "GET answers for HEAD";
  EXPECT_TRUE(has(ask(port, "PUT /only"), " 405 "));
}

TEST_P(AppTest, ProbesAndMetrics) {
  app.health_check();
  app.health_check_detailed();
  app.liveness_endpoint();
  app.readiness_endpoint();
  app.metrics_endpoint();
  app.get("/wait", [](const Request &, Response &res) -> Task<void> {
    co_await sleep(150);
    res.body("waited");
  });
  const uint16_t port = run();
  EXPECT_EQ(body_of(ask(port, "GET /health")), R"({"status":"ok"})");
  EXPECT_EQ(body_of(ask(port, "GET /live")), R"({"alive":true})");
  EXPECT_EQ(body_of(ask(port, "GET /ready")), R"({"ready":true})");
  EXPECT_TRUE(has(ask(port, "GET /none"), " 404 "));
  // The one before still counts until the server has seen that the client has closed it, too.
  int requests = 4;
  const auto ask_until = [&](const char *what, std::string_view part) {
    std::string answer;
    const auto end = std::chrono::steady_clock::now() + 10s;
    do {
      answer = ask(port, what);
      ++requests;
    } while (!has(answer, part) && std::chrono::steady_clock::now() < end);
    return answer;
  };
  const std::string detail = body_of(ask_until("GET /health/detail", R"("connections":1,)"));
  EXPECT_TRUE(detail.starts_with(R"({"status":"ok","connections":1,"uptime_s":)")) << detail;
  EXPECT_TRUE(detail.ends_with("\"requests_total\":" + std::to_string(requests) + "}")) << detail;
  const std::string metrics = ask_until("GET /metrics", "\nqbuem_active_connections 1\n");
  EXPECT_TRUE(has(metrics, "Content-Type: text/plain; version=0.0.4"));
  EXPECT_TRUE(has(metrics, "\nqbuem_errors_total 1\n")) << metrics;
  EXPECT_TRUE(has(metrics, "\nqbuem_active_connections 1\n")) << metrics;
  EXPECT_TRUE(has(metrics, "qbuem_requests_total " + std::to_string(requests) + "\n")) << metrics;

  // A connection that is under way while the server ends still gets answers: this one says "not ready".
  const int fd = connect_to(port);
  put(fd, "GET /wait HTTP/1.1\r\nHost: t\r\n\r\nGET /ready HTTP/1.1\r\nHost: t\r\nConnection: close\r\n\r\n");
  std::this_thread::sleep_for(50ms);
  app.stop();
  const std::string last = read_to_end(fd);
  EXPECT_TRUE(has(last, "waited")) << last;
  thread.join();
}

TEST_P(AppTest, Logs) {
  struct Line {
    std::string method, path, address, request_id, trace_id;
    int status;
  };
  std::mutex mutex;
  std::vector<Line> lines;
  app.set_access_logger([&](std::string_view m, std::string_view p, int s, long us) {
    const std::scoped_lock lock(mutex);
    EXPECT_GE(us, 0);
    lines.push_back({std::string(m), std::string(p), "", "", "", s});
  });
  app.use(middleware::request_id());
  app.get("/hi", [](const Request &, Response &res) { res.body("hi"); });
  app.get("/later", [](const Request &, Response &res) -> Task<void> {
    co_await sleep(1);
    res.status(201).body("hi");
  });
  uint16_t port = run();
  (void)ask(port, "GET /hi?q=1");
  (void)ask(port, "POST /later");
  (void)ask(port, "GET /later");
  app.stop();
  thread.join();
  ASSERT_EQ(lines.size(), 3U);
  EXPECT_EQ(lines[0].method + lines[0].path + std::to_string(lines[0].status), "GET/hi200");
  EXPECT_EQ(lines[1].method + lines[1].path + std::to_string(lines[1].status), "POST/later405");
  EXPECT_EQ(lines[2].method + lines[2].path + std::to_string(lines[2].status), "GET/later201");

  lines.clear(); // the structured one goes before the other
  app.set_structured_logger([&](const App::StructuredLogRecord &r) {
    const std::scoped_lock lock(mutex);
    lines.push_back({std::string(r.method), std::string(r.path), std::string(r.remote_addr), std::string(r.request_id),
                     std::string(r.trace_id), r.status});
  });
  port = run();
  (void)ask(port, "GET /hi", "X-Request-Id: abc-1\r\nX-B3-TraceId: b3\r\n");
  (void)ask(port, "GET /none", "traceparent: 00-1\r\n");
  app.stop();
  thread.join();
  ASSERT_EQ(lines.size(), 2U);
  EXPECT_EQ(lines[0].request_id, "abc-1");
  EXPECT_EQ(lines[0].trace_id, "b3");
  EXPECT_EQ(lines[0].address, "127.0.0.1");
  EXPECT_EQ(lines[1].status, 404);
  EXPECT_FALSE(lines[1].request_id.empty()) << "made by the middleware";
  EXPECT_EQ(lines[1].trace_id, "00-1");
}

TEST(AppLog, ToStderr) {
  const auto output_of = [](void (App::*enable)()) {
    testing::capture_stderr();
    {
      App app(1);
      app.set_signal_handling(false);
      (app.*enable)();
      app.get("/hi", [](const Request &, Response &res) { res.body("hi"); });
      std::thread t([&] { EXPECT_TRUE(app.listen(0)); });
      while (app.port() == 0) std::this_thread::sleep_for(1ms);
      (void)ask(app.port(), "GET /hi", "X-Request-Id: id-7\r\n");
      app.stop();
      t.join();
    } // writes the rest
    return testing::captured_stderr();
  };
  const std::string text = output_of(&App::enable_access_log);
  EXPECT_TRUE(has(text, "GET") && has(text, "/hi") && has(text, "200")) << text;
  const std::string json = output_of(&App::enable_json_log);
  EXPECT_TRUE(json.starts_with("{") && has(json, R"("path":"/hi")") && json.ends_with("}\n")) << json;
  const std::string more = output_of(&App::enable_structured_log);
  EXPECT_TRUE(has(more, "id-7") && has(more, "127.0.0.1")) << more;
}

TEST_P(AppTest, WhateverIsThrownIsAnswered) {
  app.use([](const Request &req, Response &) -> bool {
    if (req.path() == "/middleware") throw 1;
    return true;
  });
  app.get("/std", [](const Request &, Response &) { throw std::runtime_error("secret"); });
  app.get("/int", [](const Request &, Response &) { throw 1; });
  app.get("/later", [](const Request &, Response &) -> Task<void> {
    co_await sleep(1);
    throw 1;
  });
  uint16_t port = run();
  for (const std::string path : {"/std", "/int", "/later", "/middleware"}) {
    const std::string all = ask(port, "GET " + path);
    EXPECT_TRUE(has(all, " 500 ")) << path << all;
    EXPECT_FALSE(has(all, "secret")) << path;
  }
  app.stop();
  thread.join();
  app.on_error([](std::exception_ptr e, const Request &req, Response &res) {
    if (req.path() == "/int") throw 2; // it fails as well
    try {
      std::rethrow_exception(e);
    } catch (const std::exception &x) {
      res.status(503).body("mine");
    } catch (...) {
      res.status(502).body("other");
    }
  });
  port = run();
  EXPECT_EQ(body_of(ask(port, "GET /std")), "mine");
  EXPECT_EQ(body_of(ask(port, "GET /later")), "other");
  EXPECT_TRUE(has(ask(port, "GET /int"), " 500 "));
}

TEST_P(AppTest, AsyncMiddlewareThatThrows) {
  app.use_async([](const Request &req, Response &, NextFn next) -> Task<bool> {
    if (req.path() == "/late") co_await sleep(1);
    if (req.path() != "/ok") throw 1;
    co_await next();
    co_return true;
  });
  app.get("/ok", [](const Request &, Response &res) { res.body("ok"); });
  const uint16_t port = run();
  EXPECT_TRUE(has(ask(port, "GET /now"), " 500 "));
  EXPECT_TRUE(has(ask(port, "GET /late"), " 500 "));
  EXPECT_EQ(body_of(ask(port, "GET /ok")), "ok");
}

TEST_P(AppTest, BothFamiliesOnOnePort) {
  app.get("/who", [](const Request &req, Response &res) { res.body(req.remote_addr()); });
  const uint16_t port = run(true);
  const std::string v6 = body_of(ask(port, "GET /who", {}, true));
  if (v6 == "no connection") SKIP_TEST() << "no IPv6 here";
  EXPECT_EQ(v6, "::1");
  EXPECT_EQ(body_of(ask(port, "GET /who")), "127.0.0.1") << "not ::ffff:127.0.0.1";
}

/// An App with a body of its own, which runs until this ends.
struct Named {
  Named(std::string name, size_t threads, ReactorKind kind) : app(threads, kind) {
    app.set_signal_handling(false);
    app.get("/", [name](const Request &, Response &res) { res.body(name); });
  }
  ~Named() { end(); }
  /// @returns The error, or none as soon as it listens.
  std::error_code begin(uint16_t port, bool ipv6 = false) {
    error.reset();
    done = false;
    thread = std::thread([this, port, ipv6] {
      const auto r = app.listen(port, ipv6);
      if (!r) error = r.error();
      done = true;
    });
    while (app.port() == 0 && !done) std::this_thread::sleep_for(100us);
    if (!done) return {};
    thread.join();
    return error.value_or(std::error_code{});
  }
  void end() {
    if (!thread.joinable()) return;
    app.stop();
    thread.join();
  }
  App app;
  std::optional<std::error_code> error;
  std::atomic<bool> done{false};
  std::thread thread;
};
TEST_P(AppTest, OnlyOneServerAtAPort) {
  const bool has_ipv6 = TcpListener::bind(*SocketAddr::from_ipv6("::1", 0)).has_value();
  for (const size_t threads : {1, 3}) {
    for (const bool ipv6 : {false, true}) {
      if (ipv6 && !has_ipv6) continue;
      const uint16_t port = quiet_port();
      Named old("old", threads, GetParam().second);
      ASSERT_FALSE(old.begin(port, ipv6));
      Named next("new", threads, GetParam().second);
      for (int i = 0; i < 3; ++i) EXPECT_EQ(next.begin(port, ipv6), std::errc::address_in_use);
      for (int i = 0; i < 20; ++i) EXPECT_EQ(body_of(ask(port, "GET /")), "old"); // and that did it no harm
      // At once, although the system still remembers connections that the old one has closed.
      old.end();
      ASSERT_FALSE(next.begin(port, ipv6));
      for (int i = 0; i < 20; ++i) EXPECT_EQ(body_of(ask(port, "GET /")), "new");
      next.end();
      ASSERT_FALSE(old.begin(port, ipv6));
      EXPECT_EQ(body_of(ask(port, "GET /")), "old");
    }
  }
}
TEST_P(AppTest, OfSeveralThatBeginAtOnceOneGetsThePort) {
  for (int round = 0; round < 15; ++round) {
    const uint16_t port = quiet_port();
    std::vector<std::unique_ptr<Named>> all;
    for (int i = 0; i < 4; ++i) all.push_back(std::make_unique<Named>(std::to_string(i), 2, GetParam().second));
    std::atomic<int> running{0};
    std::atomic<int> refused{0};
    std::vector<std::thread> begin;
    for (auto &a : all)
      begin.emplace_back([&, app = a.get()] {
        const auto e = app->begin(port);
        if (!e) ++running;
        else if (e == std::errc::address_in_use) ++refused;
      });
    for (auto &t : begin) t.join();
    // On Linux two may get in each other's way so that none does. Never more than one.
    EXPECT_LE(running.load(), 1);
    EXPECT_EQ(running + refused, 4);
  }
}
TEST_P(AppTest, ServersThatShareAPort) {
  const uint16_t port = quiet_port();
  Named old("old", 2, GetParam().second);
  Named next("new", 2, GetParam().second);
  old.app.set_port_sharing(true);
  next.app.set_port_sharing(true);
  ASSERT_FALSE(old.begin(port));
  ASSERT_FALSE(next.begin(port));
  for (int i = 0; i < 20; ++i) {
    const std::string who = body_of(ask(port, "GET /"));
    EXPECT_TRUE(who == "old" || who == "new") << who;
  }
  old.end();
  for (int i = 0; i < 20; ++i) EXPECT_EQ(body_of(ask(port, "GET /")), "new");
}

TEST(App, PortsThatCannotBeHad) {
  App app(2);
  EXPECT_EQ(app.listen(-1).error(), std::errc::invalid_argument);
  EXPECT_EQ(app.listen(65536).error(), std::errc::invalid_argument);
  const int fd = ::socket(AF_INET, SOCK_STREAM, 0); // without SO_REUSEPORT
  sockaddr_in a{};
  a.sin_family = AF_INET;
  a.sin_addr.s_addr = INADDR_ANY;
  socklen_t size = sizeof(a);
  ASSERT_EQ(::bind(fd, reinterpret_cast<sockaddr *>(&a), sizeof(a)), 0);
  ASSERT_EQ(::listen(fd, 1), 0);
  ASSERT_EQ(::getsockname(fd, reinterpret_cast<sockaddr *>(&a), &size), 0);
  EXPECT_EQ(app.listen(ntohs(a.sin_port)).error(), std::errc::address_in_use);
  ::close(fd);
}

// One thread accepts for all of them.
TEST(App, ThreadsShareAUnixSocket) {
  App app(3);
  app.set_signal_handling(false);
  std::mutex mutex;
  std::vector<std::thread::id> ids;
  app.get("/", [&](const Request &, Response &res) {
    const std::scoped_lock lock(mutex);
    if (std::ranges::find(ids, std::this_thread::get_id()) == ids.end()) ids.push_back(std::this_thread::get_id());
    res.body("ok");
  });
  const std::string path = "/tmp/qbuem_app_" + std::to_string(::getpid()) + ".sock";
  std::thread t([&] { EXPECT_TRUE(app.listen_unix(path)); });
  int good = 0;
  for (int i = 0; i < 500 && good < 9; ++i) {
    const int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
    sockaddr_un a{};
    a.sun_family = AF_UNIX;
    std::snprintf(a.sun_path, sizeof(a.sun_path), "%s", path.c_str());
    if (::connect(fd, reinterpret_cast<const sockaddr *>(&a), sizeof(a)) != 0) {
      ::close(fd);
      std::this_thread::sleep_for(5ms);
      continue;
    }
    put(fd, "GET / HTTP/1.1\r\nHost: t\r\nConnection: close\r\n\r\n");
    if (body_of(read_to_end(fd)) == "ok") ++good;
  }
  app.stop();
  t.join();
  EXPECT_EQ(good, 9);
  EXPECT_EQ(ids.size(), 3U);
}

// Whatever the system does with a port that several sockets have.
TEST(App, ThreadsShareAPort) {
  App app(3);
  app.set_signal_handling(false);
  std::mutex mutex;
  std::vector<std::thread::id> ids;
  app.get("/", [&](const Request &req, Response &res) {
    const std::scoped_lock lock(mutex);
    if (std::ranges::find(ids, std::this_thread::get_id()) == ids.end()) ids.push_back(std::this_thread::get_id());
    res.body(req.remote_addr());
  });
  std::thread t([&] { EXPECT_TRUE(app.listen(0)); });
  while (app.port() == 0) std::this_thread::sleep_for(1ms);
  for (int i = 0; i < 100; ++i) EXPECT_EQ(body_of(ask(app.port(), "GET /")), "127.0.0.1") << "also in another thread";
  app.stop();
  t.join();
  EXPECT_EQ(ids.size(), 3U);
}

// On Linux clients wait until there are descriptors again. Meanwhile the server neither spins nor fills the log.
TEST_P(AppTest, WithoutDescriptors) {
  app.get("/", [](const Request &, Response &res) { res.body("ok"); });
  const uint16_t port = run();
  EXPECT_EQ(body_of(ask(port, "GET /")), "ok");
  std::vector<int> clients;
  for (int i = 0; i < 40; ++i) clients.push_back(::socket(AF_INET, SOCK_STREAM, 0));
  rlimit before{};
  ASSERT_EQ(::getrlimit(RLIMIT_NOFILE, &before), 0);
  const int next = ::dup(0); // the lowest that is free
  ::close(next);
  testing::capture_stderr();
  const rlimit tight{static_cast<rlim_t>(next), before.rlim_max};
  ASSERT_EQ(::setrlimit(RLIMIT_NOFILE, &tight), 0);
  sockaddr_in a{};
  a.sin_family = AF_INET;
  a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  a.sin_port = htons(port);
  for (const int fd : clients) {
    EXPECT_EQ(::connect(fd, reinterpret_cast<const sockaddr *>(&a), sizeof(a)), 0);
    put(fd, "GET / HTTP/1.1\r\nHost: t\r\nConnection: close\r\n\r\n");
    std::this_thread::sleep_for(2ms); // one event for each
  }
  const std::clock_t cpu = std::clock();
  std::this_thread::sleep_for(500ms);
  EXPECT_LT(static_cast<double>(std::clock() - cpu) / CLOCKS_PER_SEC, 0.2);
  ASSERT_EQ(::setrlimit(RLIMIT_NOFILE, &before), 0);
  const std::string log = testing::captured_stderr();
  for (const int fd : clients) {
#ifdef __APPLE__
    ::close(fd); // accept() has closed the connection when it failed
#else
    EXPECT_EQ(body_of(read_to_end(fd)), "ok");
#endif
  }
  EXPECT_EQ(body_of(ask(port, "GET /")), "ok");
  EXPECT_TRUE(has(log, "accept")) << log;
  EXPECT_LT(std::ranges::count(log, '\n'), 12) << log;
}

// ─── Signals, and several Apps ───────────────────────────────────────────────

TEST_P(AppTest, SignalsEndIt) {
  app.set_signal_handling(true);
  std::atomic<bool> begun{false};
  app.get("/slow", [&](const Request &, Response &res) -> Task<void> {
    begun = true;
    co_await sleep(100);
    res.body("done");
  });
  uint16_t port = run();
  int fd = connect_to(port);
  put(fd, "GET /slow HTTP/1.1\r\nHost: t\r\n\r\n");
  while (!begun) std::this_thread::sleep_for(1ms);
  ASSERT_EQ(::kill(::getpid(), SIGTERM), 0); // requests may finish
  EXPECT_TRUE(has(read_to_end(fd), "done"));
  thread.join();

  port = run();
  fd = connect_to(port);
  put(fd, "POST /slow HTTP/1.1\r\nHost: t\r\nContent-Length: 5\r\n\r\nabc"); // there is more to come
  std::this_thread::sleep_for(50ms);
  const auto start = std::chrono::steady_clock::now();
  ASSERT_EQ(::kill(::getpid(), SIGINT), 0);
  std::this_thread::sleep_for(100ms);
  ASSERT_EQ(::kill(::getpid(), SIGINT), 0); // the second one does not wait
  thread.join();
  EXPECT_LT(std::chrono::steady_clock::now() - start, 3s);
  ::close(fd);
}

TEST(StackController, RunsAndStopsAll) {
  App a(1);
  App b(1);
  a.get("/", [](const Request &, Response &res) { res.body("a"); });
  b.get("/", [](const Request &, Response &res) { res.body("b"); });
  StackController all;
  all.add(a, 0);
  all.add(b, 0);
  for (int round = 0; round < 3; ++round) { // again and again
    std::thread t([&] { EXPECT_TRUE(all.run()); });
    std::string x;
    std::string y;
    for (int i = 0; i < 500 && (x != "a" || y != "b"); ++i, std::this_thread::sleep_for(2ms)) {
      if (a.port() != 0) x = body_of(ask(a.port(), "GET /"));
      if (b.port() != 0) y = body_of(ask(b.port(), "GET /"));
    }
    EXPECT_EQ(x + y, "ab");
    if (round == 1) ASSERT_EQ(::kill(::getpid(), SIGTERM), 0);
    else all.stop();
    t.join();
  }
  all.stop(); // before it runs
  EXPECT_TRUE(all.run());
}

TEST(StackController, OneThatCannotListenEndsTheOthers) {
  App good(1);
  App bad(1);
  StackController all;
  all.add(good, 0);
  all.add(bad, 70'000);
  const auto r = all.run();
  ASSERT_FALSE(r);
  EXPECT_EQ(r.error(), std::errc::invalid_argument);

  StackController again; // both are as before
  again.add(good, 0);
  again.add(bad, 0);
  std::thread t([&] { EXPECT_TRUE(again.run()); });
  for (int i = 0; i < 2000 && (good.port() == 0 || bad.port() == 0); ++i) std::this_thread::sleep_for(1ms);
  std::this_thread::sleep_for(20ms);
  EXPECT_NE(good.port(), 0);
  EXPECT_NE(bad.port(), 0);
  again.stop();
  t.join();
}

TEST_P(AppTest, AnErrorHandlerThatFailsToo) {
  app.on_error([](std::exception_ptr, const Request &, Response &res) {
    res.body("half a page");
    throw std::runtime_error("again");
  });
  app.get("/now", [](const Request &, Response &) { throw std::runtime_error("x"); });
  app.get("/later", [](const Request &, Response &) -> Task<void> {
    co_await sleep(1);
    throw std::runtime_error("x");
  });
  const uint16_t port = run();
  for (const char *path : {"GET /now", "GET /later"}) {
    const std::string all = ask(port, path);
    EXPECT_TRUE(all.starts_with("HTTP/1.1 500 ")) << all;
    EXPECT_FALSE(has(all, "half a page"));
  }
}

// Requests may finish, but not for ever.
TEST_P(AppTest, StopHasALimit) {
  for (const int limit : {100, 0}) {
    App one(1, GetParam().second);
    one.set_signal_handling(false);
    std::atomic<bool> reading{false};
    one.stream(Method::Post, "/up", [&](const Request &req, Response &) -> Task<void> {
      reading = true;
      while (!(co_await req.read()).empty()) {}
    });
    std::thread runs([&] { EXPECT_TRUE(one.listen(0)); });
    while (one.port() == 0) std::this_thread::sleep_for(1ms);
    const int fd = connect_to(one.port());
    put(fd, "POST /up HTTP/1.1\r\nHost: t\r\nContent-Length: 100\r\n\r\nabc");
    while (!reading) std::this_thread::sleep_for(1ms);
    const auto begin = std::chrono::steady_clock::now();
    one.stop(limit);
    one.stop(60'000); // the first one counts
    runs.join();
    const auto took = std::chrono::steady_clock::now() - begin;
    EXPECT_GE(took, std::chrono::milliseconds(limit));
    EXPECT_LT(took, 5s);
    ::close(fd);
  }
}

// Whether the system allows it or not.
TEST_P(AppTest, WithThreadsThatGoFirst) {
  app.set_realtime({});
  app.get("/", [](const Request &, Response &res) { res.body("here"); });
  EXPECT_EQ(body_of(ask(run(), "GET /")), "here");
}
