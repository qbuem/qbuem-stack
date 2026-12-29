/**
 * @file middleware_rules_test.cpp
 * @brief The middlewares with clients that do not play by the rules, and with many at a time.
 */

#include "test.hpp"

#include <qbuem/http/parser.hpp>
#include <qbuem/middleware/body_encoder.hpp>
#include <qbuem/middleware/content_type.hpp>
#include <qbuem/middleware/cors.hpp>
#include <qbuem/middleware/quota.hpp>
#include <qbuem/middleware/rate_limit.hpp>
#include <qbuem/middleware/request_id.hpp>
#include <qbuem/middleware/sse.hpp>
#include <qbuem/middleware/static_files.hpp>

#include <atomic>
#include <barrier>
#include <chrono>
#include <fstream>
#include <memory>
#include <set>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

using namespace qbuem;
using namespace qbuem::middleware;
using namespace std::chrono_literals;

namespace {
struct Asked {
  std::string raw; // the request points into it
  Request req;
  Response res;
  Asked(std::string fields, std::string_view method)
      : raw(std::string(method) + " / HTTP/1.1\r\nHost: x\r\n" + std::move(fields) + "\r\n") {
    HttpParser().parse(raw, req);
  }
};
std::unique_ptr<Asked> ask(std::string fields = "", std::string_view method = "GET", std::string_view from = "") {
  auto a = std::make_unique<Asked>(std::move(fields), method);
  a->req.set_remote_addr(from);
  return a;
}
bool pass(const Middleware &m, const std::unique_ptr<Asked> &a) { return m(a->req, a->res); }
} // namespace

// ─── Limits ──────────────────────────────────────────────────────────────────

TEST(ClientAddress, OnlyYourOwnProxiesAreBelieved) {
  const auto a = ask("X-Forwarded-For: 6.6.6.6, 1.1.1.1 , 2.2.2.2\r\n", "GET", "10.0.0.1");
  EXPECT_EQ(client_address(a->req), "10.0.0.1");
  EXPECT_EQ(client_address(a->req, 1), "2.2.2.2");
  EXPECT_EQ(client_address(a->req, 2), "1.1.1.1");
  EXPECT_EQ(client_address(a->req, 3), "6.6.6.6");
  EXPECT_EQ(client_address(a->req, 9), "6.6.6.6");
  EXPECT_EQ(client_address(ask("", "GET", "10.0.0.1")->req, 1), "10.0.0.1");
}

TEST(ClientAddress, SeveralLinesAreOneList) { // HAProxy adds a line, and leaves alone what the client has sent
  const auto a = ask("X-Forwarded-For: 6.6.6.6, 7.7.7.7\r\nX-Forwarded-For: 1.1.1.1\r\nx-forwarded-for: 2.2.2.2\r\n", "GET", "10.0.0.1");
  EXPECT_EQ(client_address(a->req), "10.0.0.1");
  EXPECT_EQ(client_address(a->req, 1), "2.2.2.2");
  EXPECT_EQ(client_address(a->req, 2), "1.1.1.1");
  EXPECT_EQ(client_address(a->req, 3), "7.7.7.7");
  EXPECT_EQ(client_address(a->req, 9), "6.6.6.6");
}

TEST(ClientAddress, WithoutThePortThatSomeProxiesWrite) {
  const auto of = [](const std::string &text) { return std::string(client_address(ask("X-Forwarded-For: 6.6.6.6, " + text + "\r\n", "GET", "10.0.0.1")->req, 1)); };
  EXPECT_EQ(of("1.2.3.4:5678"), "1.2.3.4");
  EXPECT_EQ(of("[2001:db8::1]:5678"), "2001:db8::1");
  EXPECT_EQ(of("[2001:db8::1]"), "2001:db8::1");
  EXPECT_EQ(of("2001:db8::1"), "2001:db8::1");
  EXPECT_EQ(of("::1"), "::1");
  for (const char *same : {"unknown", "[", "[::1", "_x"}) EXPECT_EQ(of(same), same);
  EXPECT_EQ(client_address(ask("X-Forwarded-For: [::1]:5\r\n", "GET", "10.0.0.1")->req, 2), "::1");
}

TEST(RateLimit, OneClientHoweverItsAddressIsWritten) {
  const auto m = rate_limit({.rate_per_sec = 0, .burst = 3, .trusted_proxies = 1});
  const auto many = [&](const std::string &before, const std::string &after) {
    int passed = 0;
    for (int i = 10; i < 30; ++i) passed += pass(m, ask("X-Forwarded-For: " + before + std::to_string(i) + after + "\r\n", "GET", "10.0.0.1")) ? 1 : 0;
    return passed;
  };
  EXPECT_EQ(many("1.2.3.4:50", ""), 3) << "each connection has another port";
  EXPECT_EQ(many("[2001:db8::1]:50", ""), 3);
  EXPECT_EQ(many("[2001:db8::", "]"), 0) << "the same network";
  EXPECT_EQ(many("[::ffff:1.2.3.4]:50", ""), 0) << "this is 1.2.3.4";
}

TEST(RateLimit, AForgedLineDoesNotHelp) {
  const auto m = rate_limit({.rate_per_sec = 0, .burst = 3, .trusted_proxies = 1});
  int passed = 0;
  for (int i = 0; i < 20; ++i)
    passed += pass(m, ask("X-Forwarded-For: 1.1.1." + std::to_string(i) + "\r\nX-Forwarded-For: 9.9.9.9\r\n", "GET", "10.0.0.1")) ? 1 : 0;
  EXPECT_EQ(passed, 3);
}

TEST(RateLimit, AllAddressesOfANetworkAreOneClient) {
  const auto many = [](const Middleware &m, const std::string &before) {
    int passed = 0;
    for (int i = 0; i < 20; ++i) passed += pass(m, ask("", "GET", before + std::to_string(i))) ? 1 : 0;
    return passed;
  };
  for (const auto &m : {rate_limit({.rate_per_sec = 0, .burst = 3}), quota({.limit = 3})}) {
    EXPECT_EQ(many(m, "2001:db8:1:2::"), 3);
    EXPECT_EQ(many(m, "2001:db8:1:3::"), 3) << "the neighbour";
    EXPECT_EQ(many(m, "fe80::1%en"), 3);
    EXPECT_EQ(many(m, "::ffff:1.2.3."), 20) << "these are IPv4";
    EXPECT_EQ(many(m, "1.2.4."), 20);
  }
}

TEST(RateLimit, AForgedHeaderDoesNotHelp) {
  const auto m = rate_limit({.rate_per_sec = 0, .burst = 3});
  int passed = 0;
  for (int i = 0; i < 20; ++i)
    passed += pass(m, ask("X-Forwarded-For: 1.1.1." + std::to_string(i) + "\r\n", "GET", "9.9.9.9")) ? 1 : 0;
  EXPECT_EQ(passed, 3);
  EXPECT_TRUE(pass(m, ask("", "GET", "9.9.9.8"))); // somebody else
}

TEST(RateLimit, EachOneCountsForItself) {
  const auto a = rate_limit({.rate_per_sec = 0, .burst = 1});
  const auto b = rate_limit({.rate_per_sec = 0, .burst = 1});
  EXPECT_TRUE(pass(a, ask("", "GET", "1.1.1.1")));
  EXPECT_TRUE(pass(b, ask("", "GET", "1.1.1.1")));
  EXPECT_FALSE(pass(a, ask("", "GET", "1.1.1.1")));
}

TEST(RateLimit, Refills) {
  const auto m = rate_limit({.rate_per_sec = 20, .burst = 2});
  EXPECT_TRUE(pass(m, ask()));
  EXPECT_TRUE(pass(m, ask()));
  const auto refused = ask();
  EXPECT_FALSE(pass(m, refused));
  EXPECT_EQ(refused->res.status_code(), 429);
  EXPECT_EQ(refused->res.get_header("Retry-After"), "1");
  EXPECT_EQ(refused->res.get_header("X-RateLimit-Remaining"), "0");
  std::this_thread::sleep_for(60ms); // one request costs 50 ms
  EXPECT_TRUE(pass(m, ask()));
  std::this_thread::sleep_for(300ms);
  const auto later = ask();
  EXPECT_TRUE(pass(m, later));
  EXPECT_EQ(later->res.get_header("X-RateLimit-Remaining"), "1"); // never more than the burst
}

TEST(RateLimit, OddSettings) {
  EXPECT_FALSE(pass(rate_limit({.rate_per_sec = 100, .burst = 0}), ask()));
  EXPECT_TRUE(pass(rate_limit({.rate_per_sec = 1e300, .burst = 1e300}), ask()));
  EXPECT_TRUE(pass(rate_limit({.rate_per_sec = 1e-300, .max_keys = 0, .burst = 1}), ask()));
}

TEST(RateLimit, ExactWithManyThreads) {
  const auto m = rate_limit({.rate_per_sec = 0, .burst = 1000});
  std::atomic<int> passed = 0;
  std::vector<std::thread> threads;
  for (int t = 0; t < 4; ++t)
    threads.emplace_back([&] {
      for (int i = 0; i < 2000; ++i) passed += pass(m, ask("", "GET", "1.1.1.1")) ? 1 : 0;
    });
  for (auto &t : threads) t.join();
  EXPECT_EQ(passed, 1000);
}

// Strangers with ever new addresses must not make the server forget who has used up the limit.
TEST(RateLimit, AFloodOfOthersResetsNobody) {
  RateLimitConfig cfg{.rate_per_sec = 0, .max_keys = 1000, .burst = 50};
  cfg.key_fn = [](const Request &r) { return std::string(r.header("K")); };
  const auto m = rate_limit(std::move(cfg));
  for (int i = 0; i < 60; ++i) (void)pass(m, ask("K: heavy\r\n"));
  for (int i = 0; i < 20'000; ++i) (void)pass(m, ask("K: " + std::to_string(i) + "\r\n"));
  EXPECT_FALSE(pass(m, ask("K: heavy\r\n")));
}

TEST(Quota, CountsForWhoTheTokenSays) {
  const auto m = quota({.limit = 2});
  const auto as = [&](std::string_view who, const char *forged) {
    const auto a = ask(std::string("X-Auth-Sub: ") + forged + "\r\nX-Tenant-Id: " + forged + "\r\n", "GET", "1.1.1.1");
    if (!who.empty()) a->req.set_attribute("X-Auth-Sub", who);
    return pass(m, a);
  };
  EXPECT_TRUE(as("alice", "x"));
  EXPECT_TRUE(as("alice", "y"));
  EXPECT_FALSE(as("alice", "z"));
  EXPECT_TRUE(as("bob", "alice"));
  EXPECT_TRUE(as("", "p")); // by address then
  EXPECT_TRUE(as("", "q"));
  EXPECT_FALSE(as("", "r"));
}

// The first requests of somebody new, all at once: none of them may be forgotten.
TEST(Quota, ExactFromTheVeryFirstRequest) {
  constexpr int kRounds = 3000;
  const auto m = quota({.limit = 3, .max_keys = 100'000, .key_fn = [](const Request &r) { return std::string(r.header("X-Who")); }});
  std::barrier together(4);
  std::vector<std::atomic<int>> passed(kRounds);
  std::vector<std::thread> threads;
  for (int t = 0; t < 4; ++t)
    threads.emplace_back([&] {
      for (int i = 0; i < kRounds; ++i) {
        const auto b = ask("X-Who: " + std::to_string(i) + "\r\n"), c = ask("X-Who: " + std::to_string(i) + "\r\n");
        together.arrive_and_wait();
        passed[static_cast<size_t>(i)] += (pass(m, b) ? 1 : 0) + (pass(m, c) ? 1 : 0);
      }
    });
  for (auto &t : threads) t.join();
  EXPECT_EQ(std::ranges::count_if(passed, [](const auto &n) { return n != 3; }), 0);
}

TEST(Quota, ExactWithManyThreadsAndLargeLimits) {
  const auto m = quota({.limit = 1000});
  std::atomic<int> passed = 0;
  std::vector<std::thread> threads;
  for (int t = 0; t < 4; ++t)
    threads.emplace_back([&] {
      for (int i = 0; i < 2000; ++i) passed += pass(m, ask()) ? 1 : 0;
    });
  for (auto &t : threads) t.join();
  EXPECT_EQ(passed, 1000);

  const auto a = ask();
  EXPECT_TRUE(pass(quota({.limit = INT64_MAX, .window = std::chrono::seconds::max()}), a));
  EXPECT_EQ(a->res.get_header("X-Quota-Remaining"), "4294967294");
  EXPECT_FALSE(pass(quota({.limit = -5}), ask()));
}

// ─── CORS ────────────────────────────────────────────────────────────────────

TEST(Cors, Preflight) {
  const auto m = cors({.allow_origins = {"https://a.example", "https://b.example"}, .allow_credentials = true});
  const auto yes = ask("Origin: https://b.example\r\nAccess-Control-Request-Method: PUT\r\n", "OPTIONS");
  EXPECT_FALSE(pass(m, yes));
  EXPECT_EQ(yes->res.status_code(), 204);
  EXPECT_EQ(yes->res.get_header("Access-Control-Allow-Origin"), "https://b.example");
  EXPECT_EQ(yes->res.get_header("Access-Control-Allow-Credentials"), "true");
  EXPECT_FALSE(yes->res.get_header("Access-Control-Allow-Methods").empty());

  const auto other = ask("Origin: https://a.example.evil\r\nAccess-Control-Request-Method: PUT\r\n", "OPTIONS");
  EXPECT_TRUE(pass(m, other));
  EXPECT_EQ(other->res.get_header("Access-Control-Allow-Origin"), "");
  EXPECT_EQ(other->res.get_header("Vary"), "Origin"); // or a cache gives this answer to the others

  const auto plain = ask("", "OPTIONS"); // no preflight: the route answers
  EXPECT_TRUE(pass(m, plain));
}

TEST(Cors, KeepsVaryAndRefusesNonsense) {
  const auto m = cors({.allow_origin = "https://a.example", .expose_headers = "ETag"});
  const auto a = ask("Origin: https://a.example\r\n");
  a->res.header("Vary", "Accept-Encoding");
  EXPECT_TRUE(pass(m, a));
  EXPECT_EQ(a->res.get_header("Vary"), "Accept-Encoding, Origin");
  EXPECT_EQ(a->res.get_header("Access-Control-Expose-Headers"), "ETag");
  EXPECT_THROW((void)cors({.allow_credentials = true}), std::invalid_argument);
}

// ─── Compression ─────────────────────────────────────────────────────────────

TEST(AcceptEncoding, QualityValues) {
  const auto ok = [](const char *h) { return accepts_encoding(h, "gzip"); };
  for (const char *h : {"gzip", "br, GZIP", "gzip;q=0.5", "gzip ; q=0.001", "*", "br;q=0, *;q=0.1"}) EXPECT_TRUE(ok(h)) << h;
  for (const char *h : {"", "br", "gzip;q=0", "gzip;q=0.000", "*, gzip;q=0", "x-gzip-not", "*;q=0", "gzipped"}) EXPECT_FALSE(ok(h)) << h;
}

namespace {
struct Half final : IBodyEncoder {
  bool encode(std::string_view s, std::string &d) noexcept override { return d = s.substr(0, s.size() / 2), true; }
  std::string_view encoding_name() const noexcept override { return "half"; }
  std::string_view accept_token() const noexcept override { return "half"; }
};
} // namespace

TEST(Compress, RunsAfterTheHandler) {
  Half half;
  const AsyncMiddleware m = compress(half);
  const auto run = [&](const std::string &fields, const std::function<void(Response &)> &handler) {
    auto a = ask(fields);
    auto t = m(a->req, a->res, [&]() -> Task<void> {
      return [](const std::function<void(Response &)> &h, Response &r) -> Task<void> {
        h(r);
        co_return;
      }(handler, a->res);
    });
    EXPECT_TRUE(t.start());
    return a;
  };
  const std::string text(1000, 'a');
  const auto json = [&](Response &r) { r.header("Content-Type", "application/JSON; charset=utf-8").header("ETag", "\"1\"").body(text); };
  const auto a = run("Accept-Encoding: half\r\n", json);
  EXPECT_EQ(a->res.get_body().size(), 500U);
  EXPECT_EQ(a->res.get_header("Content-Encoding"), "half");
  EXPECT_EQ(a->res.get_header("ETag"), "W/\"1\"");
  const auto b = run("Accept-Encoding: half;q=0\r\n", json);
  EXPECT_EQ(b->res.get_body().size(), 1000U);
  EXPECT_EQ(b->res.get_header("Vary"), "Accept-Encoding");
  const auto c = run("Accept-Encoding: half\r\n", [&](Response &r) { json(r), r.header("Cache-Control", "no-transform"); });
  EXPECT_EQ(c->res.get_body().size(), 1000U);
  const auto d = run("Accept-Encoding: half\r\n", [&](Response &r) { json(r), r.status(206); });
  EXPECT_EQ(d->res.get_body().size(), 1000U);
}

TEST(Compress, AHandlerThatWaits) {
  Half half;
  const AsyncMiddleware m = compress(half);
  auto a = ask("Accept-Encoding: half\r\n");
  std::coroutine_handle<> waiting;
  struct Wait {
    std::coroutine_handle<> *h;
    bool await_ready() const { return false; }
    void await_suspend(std::coroutine_handle<> c) const { *h = c; }
    void await_resume() const {}
  };
  auto step = m(a->req, a->res, [&]() -> Task<void> {
    return [](std::coroutine_handle<> *h, Response &r) -> Task<void> { // the function is gone by then
      co_await Wait{h};
      r.header("Content-Type", "text/plain").body(std::string(1000, 'a'));
    }(&waiting, a->res);
  });
  EXPECT_FALSE(step.start());
  waiting.resume();
  ASSERT_TRUE(step.await_ready());
  EXPECT_TRUE(step.await_resume());
  EXPECT_EQ(a->res.get_body().size(), 500U);
}

// ─── The rest ────────────────────────────────────────────────────────────────

TEST(ContentType, IsComparedAsAWhole) {
  const auto m = require_json();
  const auto ok = [&](const char *type) { return pass(m, ask(std::string("Content-Type: ") + type + "\r\n", "POST")); };
  EXPECT_TRUE(ok("application/json"));
  EXPECT_TRUE(ok("Application/JSON ; charset=utf-8"));
  EXPECT_FALSE(ok("text/plain; x=application/json")); // a page of another origin may send this
  EXPECT_FALSE(ok("application/jsonp"));
  EXPECT_FALSE(ok(""));
}

TEST(RequestId, OnlyHarmlessNamesAreTakenOver) {
  const auto m = request_id();
  const auto id = [&](const std::string &in) {
    const auto a = ask("X-Request-ID: " + in + "\r\n");
    EXPECT_TRUE(pass(m, a));
    EXPECT_EQ(a->res.get_header("X-Request-ID"), a->req.attribute("X-Request-ID"));
    return std::string(a->req.attribute("X-Request-ID"));
  };
  EXPECT_EQ(id("abc-123_x.y:z"), "abc-123_x.y:z");
  EXPECT_EQ(id(std::string(128, 'a')).size(), 128U);
  EXPECT_EQ(id(std::string(129, 'a')).size(), 36U);
  EXPECT_EQ(id("a b").size(), 36U);
  EXPECT_EQ(id("<script>").size(), 36U);
  std::set<std::string> all;
  for (int i = 0; i < 1000; ++i) all.insert(id(""));
  EXPECT_EQ(all.size(), 1000U);
}

TEST(Sse, NoFieldCanBeSmuggledIn) {
  Response res;
  {
    SseStream sse(res);
    sse.send("a\r\nb\rc\n", "x\ndata: evil", "1\r2");
    sse.send("");
    sse.send("", "ping");
    sse.send("", "", "7");
    sse.close();
    sse.send("late"); // after the end
  }
  const std::string all(res.chunk_buf());
  EXPECT_NE(all.find("event: xdata: evil\nid: 12\ndata: a\ndata: b\ndata: c\ndata: \n\n"), std::string::npos);
  EXPECT_NE(all.find("\r\ndata: \n\n\r\n"), std::string::npos);
  EXPECT_NE(all.find("event: ping\ndata: \n\n"), std::string::npos);
  EXPECT_NE(all.find("\r\nid: 7\n\n\r\n"), std::string::npos);
  EXPECT_EQ(all.find("late"), std::string::npos);
}

TEST(StaticFile, TagChangesWithTheFile) {
  const std::string path = "/tmp/qbuem_tag_" + std::to_string(::getpid()) + ".txt";
  const auto tag = [&](const char *text) {
    std::ofstream(path) << text;
    Response res;
    serve_file(path, res);
    EXPECT_EQ(res.status_code(), 200);
    return std::string(res.get_header("ETag"));
  };
  const std::string one = tag("aaa");
  std::this_thread::sleep_for(20ms); // within the same second, of the same size
  const std::string two = tag("bbb");
  ::unlink(path.c_str());
  EXPECT_NE(one, two);
  EXPECT_TRUE(one.starts_with('"')); // strong, or a browser cannot go on with If-Range
  Response res;
  serve_file(std::string_view("/etc/hosts\0.txt", 15), res);
  EXPECT_EQ(res.status_code(), 404);
}
