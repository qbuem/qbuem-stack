/**
 * @file bench/bench_request.cpp
 * @brief What is done for every request or message: middleware, tokens, log, spans, cache, codecs, buses.
 */
#include "bench_loop.hpp"

#include <qbuem/codec/length_prefix_codec.hpp>
#include <qbuem/codec/line_codec.hpp>
#include <qbuem/core/async_logger.hpp>
#include <qbuem/crypto/base64.hpp>
#include <qbuem/crypto/hmac.hpp>
#include <qbuem/http/parser.hpp>
#include <qbuem/middleware/cors.hpp>
#include <qbuem/middleware/jwt_verifier.hpp>
#include <qbuem/middleware/quota.hpp>
#include <qbuem/middleware/rate_limit.hpp>
#include <qbuem/middleware/request_id.hpp>
#include <qbuem/middleware/security.hpp>
#include <qbuem/middleware/token_auth.hpp>
#include <qbuem/shm/shm_bus.hpp>

using namespace qbuem;
using namespace qbuem::middleware;

namespace {

template <typename F>
void measure(const char *name, F &&fn) {
  auto r = bench::run(name, 5'000, 500'000, fn);
  const uint64_t before = g_allocations;
  for (int i = 0; i < 1000; ++i) fn();
  std::println("  {:<52} {:8.1f} ns  {:5.2f} allocations", name, r.avg_ns(), static_cast<double>(g_allocations - before) / 1000);
}

std::string token() {
  const std::string head = crypto::base64url_encode(R"({"alg":"HS256","typ":"JWT"})");
  const std::string body = crypto::base64url_encode(R"({"sub":"user-42","iss":"https://id.example","aud":"api","exp":4102444800,"iat":1700000000})");
  const std::string text = head + "." + body;
  const auto mac = crypto::HmacSha256("a secret of thirty-two characters").compute(text);
  return text + "." + crypto::base64url_encode(std::string_view(reinterpret_cast<const char *>(mac.data()), mac.size()));
}

void middlewares() {
  bench::section("Middleware, per request");
  const std::string t = token();
  const std::string raw = "GET /orders HTTP/1.1\r\nHost: api.example\r\nOrigin: https://app.example.com\r\nAuthorization: Bearer " + t + "\r\n\r\n";
  Request req;
  (void)HttpParser().parse(raw, req);
  req.set_remote_addr("192.0.2.7");
  const auto run = [&](const char *name, const Middleware &m) {
    bool passed = true;
    Response res; // a connection uses one for all of its requests
    measure(name, [&] {
      res.clear();
      passed &= m(req, res);
      bench::do_not_optimize(res);
    });
    if (!passed) std::println("    (refused)");
  };
  run("nothing, only Response::clear()", [](const Request &, Response &) { return true; });
  run("cors()", cors());
  run("secure_headers()", secure_headers());
  run("request_id()", request_id());
  run("rate_limit()", rate_limit({.rate_per_sec = 1e9, .burst = 1e9}));
  const auto verifier = std::make_shared<HmacJwtVerifier>("a secret of thirty-two characters");
  run("bearer_auth(), HS256", bearer_auth(verifier));
  run("bearer_auth(), HS256 behind a CachingTokenVerifier", bearer_auth(std::make_shared<CachingTokenVerifier>(verifier)));
}

void others() {
  bench::section("Others");
  std::FILE *null = std::fopen("/dev/null", "w");
  AsyncLogger logger(1 << 16, null);
  logger.start();
  measure("AsyncLogger::log(), in the thread that logs", [&] { logger.log("GET", "/orders/42", 200, 137); });
  logger.stop();
  std::fclose(null);

  shm::SHMBus bus;
  struct Order { uint64_t id, price; };
  (void)bus.declare<Order>("bench.orders", shm::TopicScope::SYSTEM_WIDE, 1024);
  (void)bus.declare<Order>("local", shm::TopicScope::LOCAL_ONLY, 1024);
  for (const char *topic : {"bench.orders", "local"}) {
    auto sub = bus.subscribe<Order>(topic);
    if (!sub) continue;
    measure(topic[0] == 'b' ? "SHMBus: try_publish and try_recv, system wide" : "SHMBus: try_publish and try_recv, local", [&] {
      (void)bus.try_publish(topic, Order{1, 2});
      bench::do_not_optimize(sub->try_recv());
    });
  }
  (void)shm::SHMChannel<Order>::unlink("bench.orders");
}

} // namespace

int main() {
  middlewares();
  others();
}
