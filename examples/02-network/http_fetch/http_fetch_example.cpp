/**
 * @file http_fetch_example.cpp
 * @brief The HTTP client, against a server that runs in the same program.
 *
 * Shows: a request and what can come of it, kept connections, redirects, giving up after a time,
 * many requests at once.
 */

#include <qbuem/compat/print.hpp>
#include <qbuem/http/fetch.hpp>
#include <qbuem/qbuem_stack.hpp>

#include <chrono>
#include <string>
#include <thread>
#include <vector>

using namespace qbuem;
using namespace std::chrono_literals;
using std::println;

namespace {

void routes(App &app) {
  app.get("/hello", [](const Request &, Response &res) { res.body("hello"); });
  app.post("/orders", [](const Request &req, Response &res) { res.status(201).body("got " + std::string(req.body())); });
  app.get("/old", [](const Request &, Response &res) { res.status(302).header("Location", "/hello"); });
  app.get("/slow", AsyncHandler([](const Request &, Response &res) -> Task<void> {
            co_await sleep(200);
            res.body("at last");
          }));
}

Task<void> requests(std::string base, Dispatcher &dispatcher) {
  FetchClient client;

  println("── one request");
  auto r = co_await client.request(base + "/orders")
               .post()
               .header("Content-Type", "application/json")
               .body(R"({"id":7})")
               .send();
  if (r) println("{}: {}", r->status(), r->body());

  println("── what can go wrong");
  r = co_await client.request(base + "/nothing").send();
  if (r) println("a status is not an error: {}, ok() is {}", r->status(), r->ok());
  r = co_await fetch("http://127.0.0.1:1/").send();
  println("no server: {}", r.error().message());
  r = co_await fetch("http://no-such-host.invalid/").send();
  println("no such name: {}", r.error().message());
  r = co_await client.request(base + "/slow").timeout(20ms).send();
  println("too slow: {}", r.error().message());

  println("── a redirect");
  r = co_await client.request(base + "/old").send();
  if (r) println("followed: {}", r->body());
  r = co_await client.request(base + "/old").max_redirects(0).send();
  if (r) println("not followed: {} to {}", r->status(), r->header("location"));

  println("── 1000 requests one after the other");
  for (const bool keep : {false, true}) {
    const auto start = std::chrono::steady_clock::now();
    int good = 0;
    for (int i = 0; i < 1000; ++i) {
      auto one = co_await (keep ? client.request(base + "/hello") : fetch(base + "/hello")).send();
      good += one && one->ok() ? 1 : 0;
    }
    const auto us = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start);
    println("{}: {} fine, {} us each", keep ? "FetchClient, connection kept" : "fetch(), new connections", good, us.count() / 1000);
  }

  println("── 20 at the same time, each takes 200 ms");
  const auto start = std::chrono::steady_clock::now();
  std::vector<Task<Result<FetchResponse>>> all;
  for (int i = 0; i < 20; ++i) {
    all.push_back(client.request(base + "/slow").send());
    all.back().resume(); // begin; the results are collected below
  }
  int good = 0;
  for (auto &t : all) good += (co_await t).has_value() ? 1 : 0;
  println("{} fine after {} ms", good,
          std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count());

  dispatcher.stop();
}

} // namespace

int main() {
  App app(1);
  routes(app);
  std::jthread server([&] { (void)app.listen(0); });
  while (app.port() == 0) std::this_thread::sleep_for(1ms);

  Dispatcher dispatcher(1);
  dispatcher.spawn(requests("http://127.0.0.1:" + std::to_string(app.port()), dispatcher));
  dispatcher.run();
  app.stop();
}
