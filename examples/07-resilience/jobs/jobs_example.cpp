/**
 * @file jobs_example.cpp
 * @brief Requests that take long, and all that can go wrong with them.
 *
 *     POST /jobs               202 and a number, or 503 at once if there is too much to do
 *     GET /jobs/ID             how far it is, or the result
 *     GET /jobs/ID/events      the same, whenever it changes (server-sent events)
 *     DELETE /jobs/ID          give up
 *
 *     handlers ──ask──► Jobs ──queue, 4 places──► 2 workers ──► OffloadPool
 *                        ▲                            │
 *                        └────── began, ended ────────┘
 *
 * Only the coroutine of `Jobs` touches the states, and it never waits for anybody: neither for the workers nor for who
 * looks on. So the two queues cannot wait for each other, and a slow browser holds up nothing.
 *
 * All is in memory. `on_change` is where a program of yours writes to its database and its log.
 *
 * The program is its own client: it goes through all cases over HTTP and ends with 1 if something is wrong.
 */
#include "../../06-ipc-messaging/modules/inbox.hpp"

#include <qbuem/core/awaiters.hpp>
#include <qbuem/core/cancel.hpp>
#include <qbuem/core/dispatcher.hpp>
#include <qbuem/core/offload_pool.hpp>
#include <qbuem/http/fetch.hpp>
#include <qbuem/middleware/sse.hpp>
#include <qbuem/qbuem_stack.hpp>

#include <atomic>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <deque>
#include <format>
#include <functional>
#include <future>
#include <iostream>
#include <memory>
#include <optional>
#include <random>
#include <set>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

using namespace qbuem;
using namespace modules;
using namespace std::chrono_literals;

// ---- Messages ---------------------------------------------------------------------------------

enum class State : uint8_t { Queued, Running, Done, Failed, Cancelled };

struct Status {
  uint64_t id = 0;
  uint64_t version = 0; ///< One more with each change.
  State state = State::Queued;
  int percent = 0, attempts = 0;
  int64_t result = 0;
  std::error_code error{};
  [[nodiscard]] bool ended() const { return state >= State::Done; }
};

// From the handlers. Each is answered with a Status.
struct Submit { std::string key, input; std::chrono::milliseconds limit; };
struct Look { uint64_t id, seen; }; ///< Answered when the version is above `seen`: now, or later.
struct Cancel { uint64_t id; };
// From the workers.
struct Began { uint64_t id; int attempt; };
struct Progress { uint64_t id; int percent; };
struct Ended { uint64_t id; Result<int64_t> result; };
struct WorkerGone {};
// From main().
struct Close {};  ///< No new ones. What is there is finished.
struct GiveUp {}; ///< Ask all to stop.

using JobsBox = Inbox<Ask<Submit, Status>, Ask<Look, Status>, Ask<Cancel, Status>, Began, Progress, Ended, WorkerGone, Close, GiveUp>;

struct Work {
  uint64_t id = 0;
  std::string input;
  Clock::time_point until; ///< The time in the queue counts, too: nobody wants the answer after that.
  std::stop_token stop;
};
using WorkQueue = AsyncChannel<Work>;

// ---- The module that knows all jobs -----------------------------------------------------------

class Jobs {
public:
  static constexpr size_t kWatchers = 64; ///< Of one job.
  /// Hears of each new state, in order. Must not block: pass it on, such as to a module that writes to a database.
  using OnChange = std::function<void(const Status &, const std::string &key, const std::string &input)>;

  /// @param keep So many ended jobs can still be asked for.
  Jobs(std::shared_ptr<JobsBox> box, std::shared_ptr<WorkQueue> queue, int workers, size_t keep, OnChange on_change = {})
      : box_(std::move(box)), queue_(std::move(queue)), workers_(workers), keep_(keep), on_change_(std::move(on_change)) {}

  Task<void> run() {
    while (workers_ > 0) {
      auto message = co_await next();
      end_late_ones();
      if (message) std::visit([this](auto &m) { on(m); }, *message);
    }
    box_->close();
    while (box_->try_recv()) {} // who asks now hears that nobody is here
  }

private:
  struct Job {
    Status status;
    std::string key, input;
    Clock::time_point until;
    std::stop_source stop;
    std::vector<Reply<Status>> watchers;
  };

  using Message = JobsBox::value_type;

  /// The next message, or nothing when the time of a job is over.
  Task<std::optional<Message>> next() {
    if (until_.empty()) co_return co_await box_->recv();
    if (auto m = box_->try_recv()) co_return m;
    const auto left = until_.begin()->first - Clock::now();
    if (left <= 0ns) co_return std::nullopt;
    auto m = co_await with_timeout(box_->recv(), left);
    if (!m) co_return std::nullopt;
    co_return std::move(*m);
  }

  /// Here and not in the workers: a job may still be in the queue, or in a function that does not come back.
  void end_late_ones() {
    while (!until_.empty() && until_.begin()->first <= Clock::now()) {
      Job &job = jobs_.at(until_.begin()->second);
      job.stop.request_stop();
      end(job, unexpected(error(std::errc::timed_out)));
    }
  }

  void on(Ask<Submit, Status> &m) {
    auto &q = m.question;
    // The client has not heard our answer and asks once more: the same job, not a second one.
    if (const auto it = by_key_.find(q.key); !q.key.empty() && it != by_key_.end()) {
      const Job &job = jobs_.at(it->second);
      if (job.input != q.input) return m.reply(unexpected(error(std::errc::invalid_argument)));
      return m.reply(job.status);
    }
    if (closed_) return m.reply(unexpected(error(std::errc::operation_canceled)));
    const uint64_t id = last_ + 1;
    Job job{.status = {.id = id, .version = 1}, .key = q.key, .input = q.input, .until = Clock::now() + q.limit, .stop = {}, .watchers = {}};
    // Full: say so now, while the client can still do something else. Nothing has been stored.
    if (!queue_->try_send(Work{id, q.input, job.until, job.stop.get_token()}))
      return m.reply(unexpected(error(std::errc::no_buffer_space)));
    last_ = id;
    if (!q.key.empty()) by_key_.emplace(q.key, id);
    until_.emplace(job.until, id);
    if (on_change_) on_change_(job.status, job.key, job.input);
    m.reply(job.status);
    jobs_.emplace(id, std::move(job));
  }

  void on(Ask<Look, Status> &m) {
    const auto it = jobs_.find(m.question.id);
    if (it == jobs_.end()) return m.reply(unexpected(error(std::errc::no_such_file_or_directory)));
    Job &job = it->second;
    if (job.status.version > m.question.seen || job.status.ended()) return m.reply(job.status);
    if (job.watchers.size() == kWatchers) job.watchers.erase(job.watchers.begin()); // it hears that at once and may ask again
    job.watchers.push_back(std::move(m.reply));
  }

  void on(Ask<Cancel, Status> &m) {
    const auto it = jobs_.find(m.question.id);
    if (it == jobs_.end()) return m.reply(unexpected(error(std::errc::no_such_file_or_directory)));
    Job &job = it->second;
    job.stop.request_stop(); // the worker says when it has stopped, unless it was ready before
    if (job.status.state == State::Queued) end(job, unexpected(error(std::errc::operation_canceled)));
    m.reply(job.status);
  }

  void on(Began &m) {
    change(m.id, [&](Status &s) { s.state = State::Running, s.attempts = m.attempt, s.percent = 0; });
  }
  void on(Progress &m) {
    change(m.id, [&](Status &s) { s.percent = m.percent; });
  }
  void on(Ended &m) {
    if (const auto it = jobs_.find(m.id); it != jobs_.end() && !it->second.status.ended()) end(it->second, m.result);
  }
  void on(WorkerGone &) { --workers_; }
  void on(Close &) {
    closed_ = true;
    queue_->close(); // the workers finish what is in it
  }
  void on(GiveUp &) {
    for (auto &[id, job] : jobs_) job.stop.request_stop();
  }

  template <typename F>
  void change(uint64_t id, F f) {
    const auto it = jobs_.find(id);
    if (it == jobs_.end() || it->second.status.ended()) return; // too late, such as after Cancel
    f(it->second.status);
    changed(it->second);
  }

  void end(Job &job, const Result<int64_t> &r) {
    Status &s = job.status;
    if (r) s.state = State::Done, s.result = *r, s.percent = 100;
    else s.state = r.error() == std::errc::operation_canceled ? State::Cancelled : State::Failed, s.error = r.error();
    until_.erase({job.until, s.id});
    changed(job);
    ended_.push_back(s.id);
    while (ended_.size() > keep_) { // the memory does not grow
      const auto old = jobs_.find(ended_.front());
      by_key_.erase(old->second.key);
      jobs_.erase(old);
      ended_.pop_front();
    }
  }

  void changed(Job &job) {
    ++job.status.version;
    if (on_change_) on_change_(job.status, job.key, job.input);
    for (auto &w : job.watchers) w(job.status);
    job.watchers.clear();
  }

  std::shared_ptr<JobsBox> box_;
  std::shared_ptr<WorkQueue> queue_;
  int workers_;
  size_t keep_;
  OnChange on_change_;
  bool closed_ = false;
  uint64_t last_ = 0;
  std::unordered_map<uint64_t, Job> jobs_;
  std::unordered_map<std::string, uint64_t> by_key_;
  std::deque<uint64_t> ended_;
  std::set<std::pair<Clock::time_point, uint64_t>> until_; // of those that have not ended
};

// ---- The work, and who does it ----------------------------------------------------------------

std::atomic<int> flaky_calls{0};

/// "square 7" and others that go wrong. Four steps, each of which blocks a thread of the pool.
Task<Result<int64_t>> calculate(OffloadPool &pool, uint64_t id, std::string input, Address<JobsBox> to) {
  const auto space = input.find(' ');
  const std::string kind = input.substr(0, space);
  const int64_t n = space == std::string::npos ? 0 : std::stoll(input.substr(space));
  if (kind == "flaky" && flaky_calls.fetch_add(1) < 2) co_return unexpected(error(std::errc::connection_refused));
  if (kind == "broken") co_return unexpected(error(std::errc::argument_out_of_domain));
  if (kind == "throws") throw std::runtime_error("a bug");
  if (kind == "stuck") co_await pool.run([] { std::this_thread::sleep_for(300ms); }); // does not look at the clock
  const int steps = kind == "slow" ? 1000 : kind == "quick" ? 0 : 4;
  for (int i = 1; i <= steps; ++i) {
    co_await pool.run([] { std::this_thread::sleep_for(2ms); }); // small steps: between them it can be stopped
    (void)to.tell(Progress{id, 100 * i / steps}, Priority::Low);     // may get lost: the next one says more
  }
  co_return n * n;
}

/// Is it any use to try again? A wrong input stays wrong.
bool may_pass(std::error_code e) {
  return e == std::errc::connection_refused || e == std::errc::connection_reset || e == std::errc::resource_unavailable_try_again;
}

Task<Result<int64_t>> attempts(OffloadPool &pool, const Work &work, std::shared_ptr<JobsBox> box) {
  static constexpr int kMost = 3;
  thread_local std::minstd_rand random{std::random_device{}()};
  for (int attempt = 1;; ++attempt) {
    const auto left = work.until - Clock::now();
    if (work.stop.stop_requested()) co_return unexpected(error(std::errc::operation_canceled));
    if (left <= 0ns) co_return unexpected(error(std::errc::timed_out)); // perhaps already in the queue
    co_await box->send(Began{work.id, attempt}, Priority::High);
    Result<int64_t> r = unexpected(error(std::errc::io_error));
    try {
      r = co_await with_timeout(with_stop(calculate(pool, work.id, work.input, Address<JobsBox>(box)), work.stop), left);
    } catch (const std::exception &) {
      r = unexpected(error(std::errc::state_not_recoverable)); // a bug ends this job, not the worker
    }
    if (r || !may_pass(r.error()) || attempt == kMost) co_return r;
    // Longer each time, and not all at the same moment.
    const auto pause = std::chrono::milliseconds((5 << attempt) + static_cast<int>(random() % 5));
    (void)co_await with_stop(sleep(pause), work.stop);
  }
}

Task<void> worker(std::shared_ptr<WorkQueue> queue, std::shared_ptr<JobsBox> box, OffloadPool &pool) {
  while (auto work = co_await queue->recv()) {
    const auto result = co_await attempts(pool, *work, box);
    co_await box->send(Ended{work->id, result}, Priority::High); // waits for room: this one must not get lost
  }
  co_await box->send(WorkerGone{}, Priority::High);
}

// ---- The web ----------------------------------------------------------------------------------

std::string to_json(const Status &s) {
  static constexpr std::string_view kNames[] = {"queued", "running", "done", "failed", "cancelled"};
  return std::format(R"({{"id":{},"state":"{}","percent":{},"attempts":{},"result":{},"error":"{}"}})", s.id, kNames[static_cast<size_t>(s.state)],
                     s.percent, s.attempts, s.result, s.error ? s.error.message() : "");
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

void routes(App &app, Address<JobsBox> jobs) {
  app.post("/jobs", [jobs](const Request &req, Response &res) -> Task<void> {
    const uint64_t limit = req.header("X-Limit-Ms").empty() ? 30'000 : number(req.header("X-Limit-Ms"));
    if (req.body().empty() || limit == 0 || limit > 3'600'000) {
      res.status(400).body("a text, and a limit of 1 ms to 1 h");
      co_return;
    }
    const auto s = co_await ask<Status>(jobs, Submit{std::string(req.header("Idempotency-Key")), std::string(req.body()), std::chrono::milliseconds(limit)}, 1s);
    if (!s) co_return refuse(res, s.error());
    res.status(202).header("Location", std::format("/jobs/{}", s->id)).header("Content-Type", "application/json").body(to_json(*s));
  });

  app.get("/jobs/:id", [jobs](const Request &req, Response &res) -> Task<void> {
    const auto s = co_await ask<Status>(jobs, Look{id_of(req), 0}, 1s);
    if (!s) co_return refuse(res, s.error());
    res.status(200).header("Content-Type", "application/json").body(to_json(*s));
  });

  app.del("/jobs/:id", [jobs](const Request &req, Response &res) -> Task<void> {
    const auto s = co_await ask<Status>(jobs, Cancel{id_of(req)}, 1s);
    if (!s) co_return refuse(res, s.error());
    res.status(202).header("Content-Type", "application/json").body(to_json(*s));
  });

  app.get("/jobs/:id/events", [jobs, &app](const Request &req, Response &res) -> Task<void> {
    const uint64_t id = id_of(req);
    auto s = co_await ask<Status>(jobs, Look{id, 0}, 1s);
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
      s = co_await with_stop(ask<Status>(jobs, Look{id, s ? s->version : 0}, 10s), app.stopping());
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

Task<void> story(std::string base, std::shared_ptr<JobsBox> box, std::promise<void> &done) {
  Client c{base};

  auto text = co_await c.whole("square 7");
  check("done: " + text, text.contains(R"("state":"done")") && text.contains(R"("result":49)"));

  const auto first = co_await c.post("square 8", "key-1");
  const auto again = co_await c.post("square 8", "key-1");
  check("sent twice with one key: one job", first && again && first->header("Location") == again->header("Location"));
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
  const auto oldest = co_await c.http.request(c.base + "/jobs/1").send();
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
  (void)Address<JobsBox>(box).tell(Close{}, Priority::High);
  const auto late = co_await c.post("square 1");
  check("closing: nothing new, 503", late && late->status() == 503);
  co_await sleep(50ms);
  (void)Address<JobsBox>(box).tell(GiveUp{}, Priority::High);
  while (!box->is_closed()) co_await sleep(1ms);
  check("closed: all workers have ended", true);
  done.set_value();
}

int main() {
  const auto box = std::make_shared<JobsBox>(256);
  const auto queue = std::make_shared<WorkQueue>(4);
  OffloadPool pool(2);
  Dispatcher threads(3);
  // Here a program of yours writes to its log and its database. This one looks whether the changes are right.
  std::unordered_map<uint64_t, Status> last_seen;
  int accepted = 0, ended = 0, wrong = 0;
  Jobs jobs(box, queue, 2, 100, [&](const Status &s, const std::string &, const std::string &) {
    auto [it, is_new] = last_seen.try_emplace(s.id, s);
    accepted += is_new ? 1 : 0;
    ended += s.ended() ? 1 : 0;
    wrong += !is_new && (it->second.ended() || s.version != it->second.version + 1) ? 1 : 0;
    it->second = s;
  });
  threads.spawn_on(0, jobs.run());
  threads.spawn_on(1, worker(queue, box, pool));
  threads.spawn_on(2, worker(queue, box, pool));
  std::thread working([&] { threads.run(); });

  App app(2);
  routes(app, Address<JobsBox>(box));
  std::thread serving([&] {
    if (const auto r = app.listen(0); !r) std::cout << "listen: " << r.error().message() << '\n';
  });
  while (app.port() == 0) std::this_thread::sleep_for(1ms);

  Dispatcher outside(1);
  std::promise<void> done;
  outside.spawn(story(std::format("http://127.0.0.1:{}", app.port()), box, done));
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
