/**
 * @file jobs_example.cpp
 * @brief Requests that take long, and all that can go wrong with them.
 *
 *     POST /jobs               202 and a number, or 503 at once if there is too much to do
 *     GET /jobs/ID             how far it is, or the result
 *     GET /jobs/ID/events      the same, whenever it changes (server-sent events)
 *     DELETE /jobs/ID          give up
 *
 *     handlers ──ask──► Jobs: 4 may wait, 2 run ──► OffloadPool, for what blocks
 *
 * `Jobs` of the library does all that is the same for every kind of work: numbers, the queue, time limits, further attempts,
 * giving up, and who looks on. Here are the work, and the routes.
 *
 * All is in memory. `on_change` is where a program of yours writes to its database and its log.
 *
 * The program is its own client: it goes through all cases over HTTP and ends with 1 if something is wrong.
 */
#include <qbuem/core/awaiters.hpp>
#include <qbuem/core/cancel.hpp>
#include <qbuem/core/dispatcher.hpp>
#include <qbuem/core/offload_pool.hpp>
#include <qbuem/http/fetch.hpp>
#include <qbuem/middleware/sse.hpp>
#include <qbuem/msg/jobs.hpp>
#include <qbuem/qbuem_stack.hpp>

#include <atomic>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <format>
#include <future>
#include <iostream>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

using namespace qbuem;
using namespace std::chrono_literals;

using Clock = std::chrono::steady_clock;

struct Input { // "square 7", and others that go wrong
  std::string text;
};
using Squares = Jobs<Input, int64_t>;
using Status = Squares::Status;

// ---- The work ---------------------------------------------------------------------------------

std::atomic<int> flaky_calls{0};

/// Four steps, each of which blocks a thread of the pool.
Task<Result<int64_t>> calculate(OffloadPool &pool, Squares::Run job) {
  const std::string &input = job.question().text;
  const auto space = input.find(' ');
  const std::string kind = input.substr(0, space);
  const int64_t n = space == std::string::npos ? 0 : std::stoll(input.substr(space));
  if (kind == "flaky" && flaky_calls.fetch_add(1) < 2) co_return unexpected(std::make_error_code(std::errc::connection_refused));
  if (kind == "broken") co_return unexpected(std::make_error_code(std::errc::argument_out_of_domain));
  if (kind == "throws") throw std::runtime_error("a bug");
  if (kind == "stuck") co_await pool.run([] { std::this_thread::sleep_for(300ms); }); // does not look at stop()
  const int steps = kind == "slow" ? 1000 : kind == "quick" ? 0 : 4;
  for (int i = 1; i <= steps && !job.stop().stop_requested(); ++i) {
    co_await pool.run([] { std::this_thread::sleep_for(2ms); }); // small steps: between them it can be stopped
    job.progress(100 * i / steps);
  }
  if (job.stop().stop_requested()) co_return unexpected(std::make_error_code(std::errc::operation_canceled));
  co_return n * n;
}

// ---- The web ----------------------------------------------------------------------------------

std::string to_json(const Status &s) {
  static constexpr std::string_view kNames[] = {"queued", "running", "done", "failed", "cancelled"};
  return std::format(R"({{"id":{},"state":"{}","percent":{},"attempts":{},"result":{},"error":"{}"}})", s.id, kNames[static_cast<size_t>(s.state)],
                     s.percent, s.attempts, s.result, s.error() ? s.error().message() : "");
}

void refuse(Response &res, std::error_code e) {
  if (e == std::errc::invalid_argument) res.status(422).body("this key belongs to another request");
  else if (e == std::errc::no_such_file_or_directory) res.status(404).body("no such job");
  else if (e == std::errc::timed_out) res.status(504).body("no answer in time"); // it may have been done: ask again with the same key
  else res.status(503).header("Retry-After", "1").body("too much to do");       // for certain not done
}

/// 0 if it is not a number.
uint64_t number(std::string_view s) {
  uint64_t n = 0;
  const auto [end, e] = std::from_chars(s.data(), s.data() + s.size(), n);
  return e == std::errc{} && end == s.data() + s.size() ? n : 0;
}
uint64_t id_of(const Request &req) { return number(req.param("id")); }

void routes(App &app, Squares::Client jobs) {
  app.post("/jobs", [jobs](const Request &req, Response &res) -> Task<void> {
    const uint64_t limit = req.header("X-Limit-Ms").empty() ? 30'000 : number(req.header("X-Limit-Ms"));
    if (req.body().empty() || limit == 0 || limit > 3'600'000) {
      res.status(400).body("a text, and a limit of 1 ms to 1 h");
      co_return;
    }
    const auto s = co_await jobs.start({std::string(req.body())}, {.key = std::string(req.header("Idempotency-Key")), .limit = std::chrono::milliseconds(limit)});
    if (!s) co_return refuse(res, s.error());
    res.status(202).header("Location", std::format("/jobs/{}", s->id)).header("Content-Type", "application/json").body(to_json(*s));
  });

  app.get("/jobs/:id", [jobs](const Request &req, Response &res) -> Task<void> {
    const auto s = co_await jobs.look(id_of(req));
    if (!s) co_return refuse(res, s.error());
    res.status(200).header("Content-Type", "application/json").body(to_json(*s));
  });

  app.del("/jobs/:id", [jobs](const Request &req, Response &res) -> Task<void> {
    const auto s = co_await jobs.cancel(id_of(req));
    if (!s) co_return refuse(res, s.error());
    res.status(202).header("Content-Type", "application/json").body(to_json(*s));
  });

  app.get("/jobs/:id/events", [jobs, &app](const Request &req, Response &res) -> Task<void> {
    const uint64_t id = id_of(req);
    auto s = co_await jobs.look(id);
    if (!s) co_return refuse(res, s.error());
    SseStream sse(res);
    // Asks for the next state only when the browser has taken the last one. What changed twice meanwhile comes once.
    while (sse.is_open() && !app.stopping().stop_requested()) {
      if (s) {
        co_await sse.send_async(to_json(*s), "status");
        if (s->ended()) break;
      } else if (s.error() == std::errc::timed_out || s.error() == std::errc::connection_reset) {
        sse.heartbeat(); // nothing new; shows whether the browser is still there
        (void)co_await res.flush();
      } else {
        break;
      }
      s = co_await with_stop(jobs.look(id, s ? s->version : 0, 10s), app.stopping());
    }
  });
}

// ---- The client that tries it all -------------------------------------------------------------

std::atomic<int> failed{0};
void check(std::string_view what, bool ok) {
  std::cout << (ok ? "ok   " : "FAIL ") << what << '\n';
  failed += ok ? 0 : 1;
}

struct Client {
  std::string base;
  FetchClient http{};

  Task<Result<FetchResponse>> post(std::string input, std::string key = "", std::string limit = "") {
    auto r = http.request(base + "/jobs");
    r.post().body(std::move(input));
    if (!key.empty()) r.header("Idempotency-Key", key);
    if (!limit.empty()) r.header("X-Limit-Ms", limit);
    co_return co_await r.send();
  }
  /// The text of the last state.
  Task<std::string> wait(std::string where) {
    for (;;) {
      const auto r = co_await http.request(base + where).send();
      if (!r) co_return r.error().message();
      if (!r->body().contains("queued") && !r->body().contains("running")) co_return std::string(r->body());
      co_await sleep(5ms);
    }
  }
  /// Submit it and wait for the end.
  Task<std::string> whole(std::string input, std::string limit = "") {
    const auto r = co_await post(std::move(input), "", limit);
    if (!r || r->status() != 202) co_return "not accepted";
    co_return co_await wait(std::string(r->header("Location")));
  }
};

Task<void> story(std::string base, Squares &jobs, std::promise<void> &done) {
  Client c{base};

  auto text = co_await c.whole("square 7");
  check("done: " + text, text.contains(R"("state":"done")") && text.contains(R"("result":49)"));

  const auto first = co_await c.post("square 8", "key-1");
  const auto again = co_await c.post("square 8", "key-1");
  check("sent twice with one key: one job", first && again && first->header("Location") == again->header("Location"));
  const std::string oldest_one(first->header("Location"));
  const auto other = co_await c.post("square 9", "key-1");
  check("the key for something else: 422", other && other->status() == 422);

  text = co_await c.whole("flaky 5");
  check("passes with the third try: " + text, text.contains(R"("state":"done")") && text.contains(R"("attempts":3)"));
  text = co_await c.whole("broken 5");
  check("wrong input, tried once: " + text, text.contains(R"("state":"failed")") && text.contains(R"("attempts":1)"));
  text = co_await c.whole("throws 5");
  check("a bug ends the job, not the worker: " + text, text.contains(R"("state":"failed")"));
  text = co_await c.whole("slow 5", "60");
  check("over its time: " + text, text.contains(R"("state":"failed")") && text.contains("imed out"));

  const auto begun = Clock::now();
  text = co_await c.whole("stuck 5", "60");
  check("over its time in a function that does not come back: " + text, text.contains("imed out") && Clock::now() - begun < 250ms);
  const auto odd = co_await c.post("square 5", "", "soon");
  check("a limit that is no number: 400", odd && odd->status() == 400);

  const auto events = co_await c.post("square 6");
  const auto stream = co_await c.http.request(c.base + std::string(events->header("Location")) + "/events").send();
  check("events: until the end", stream && stream->body().contains("event: status") && stream->body().contains(R"("result":36)"));
  const auto nothing = co_await c.http.request(c.base + "/jobs/999").send();
  check("no such job: 404", nothing && nothing->status() == 404);

  // Many more than are kept. Who is refused comes again.
  int accepted = 0;
  std::string last;
  while (accepted < 300) {
    const auto r = co_await c.post("quick 2");
    if (r && r->status() == 202) ++accepted, last = r->header("Location");
    else co_await sleep(1ms);
  }
  text = co_await c.wait(last);
  const auto oldest = co_await c.http.request(c.base + oldest_one).send();
  check("300 more: the last is done, the first forgotten", text.contains("done") && oldest && oldest->status() == 404);

  // Two workers, four places: the rest is refused at once, and all others still get their answers.
  std::vector<std::string> taken;
  int refused = 0;
  for (int i = 0; i < 20; ++i) {
    const auto r = co_await c.post("slow 1");
    if (r && r->status() == 202) taken.emplace_back(r->header("Location"));
    else if (r && r->status() == 503 && r->header("Retry-After") == "1") ++refused;
  }
  check(std::format("too much: {} taken, {} refused with 503", taken.size(), refused), taken.size() >= 4 && taken.size() <= 6 && taken.size() + refused == 20);
  const auto begin = Clock::now();
  const auto look = co_await c.http.request(c.base + taken[0]).send();
  check("looking is quick meanwhile", look && look->status() == 200 && Clock::now() - begin < 500ms);

  // Its time is over while it waits. No worker has seen it.
  (void)co_await c.http.request(c.base + taken[0]).del().send();
  (void)co_await c.wait(taken[0]);
  auto hurry = co_await c.post("square 3", "", "40");
  while (hurry && hurry->status() == 503) { // until a worker has taken the next one from the queue
    co_await sleep(1ms);
    hurry = co_await c.post("square 3", "", "40");
  }
  text = co_await c.wait(std::string(hurry->header("Location")));
  check("over its time in the queue: " + text, text.contains("imed out") && text.contains(R"("attempts":0)"));

  // The last one still waits, the first one runs. Both can be given up.
  const auto waiting = co_await c.http.request(c.base + taken.back()).del().send();
  check("cancelled in the queue", waiting && waiting->body().contains("cancelled"));
  (void)co_await c.http.request(c.base + taken[1]).del().send();
  text = co_await c.wait(taken[1]);
  check("cancelled while it ran", text.contains("cancelled"));

  // The end: no new ones, a while for those that are there, and then they are stopped.
  jobs.close();
  const auto late = co_await c.post("square 1");
  check("closing: nothing new, 503", late && late->status() == 503);
  co_await sleep(50ms);
  jobs.give_up();
  while (co_await jobs.client().look(0) != unexpected(std::make_error_code(std::errc::not_connected))) co_await sleep(1ms);
  check("closed: all workers have ended", true);
  done.set_value();
}

int main() {
  OffloadPool pool(2);
  Dispatcher threads(1);
  // Here a program of yours writes to its log and its database. This one looks whether the changes are right.
  std::unordered_map<uint64_t, Status> last_seen;
  int accepted = 0, ended = 0, wrong = 0;
  Squares jobs({.workers = 2, .waiting = 4, .keep = 100, .first_pause = 10ms, .on_change = [&](const Status &s, const Input &, const std::string &) {
    auto [it, is_new] = last_seen.try_emplace(s.id, s);
    accepted += is_new ? 1 : 0;
    ended += s.ended() ? 1 : 0;
    wrong += !is_new && (it->second.ended() || s.version != it->second.version + 1) ? 1 : 0;
    it->second = s;
  }});
  threads.spawn(jobs.run([&pool](Squares::Run job) { return calculate(pool, std::move(job)); }));
  std::thread working([&] { threads.run(); });

  App app(2);
  routes(app, jobs.client());
  std::thread serving([&] {
    if (const auto r = app.listen(0); !r) std::cout << "listen: " << r.error().message() << '\n';
  });
  while (app.port() == 0) std::this_thread::sleep_for(1ms);

  Dispatcher outside(1);
  std::promise<void> done;
  outside.spawn(story(std::format("http://127.0.0.1:{}", app.port()), jobs, done));
  std::thread trying([&] { outside.run(); });
  done.get_future().wait();
  outside.drain(2s);
  trying.join();
  app.stop();
  serving.join();
  check("no coroutine is left", threads.drain(2s) == 0);
  working.join();
  check(std::format("on_change: {} accepted, {} ended, {} wrong", accepted, ended, wrong), accepted > 300 && accepted == ended && wrong == 0);
  return failed == 0 ? 0 : 1;
}
