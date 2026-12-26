#pragma once

/**
 * @file qbuem/msg/jobs.hpp
 * @brief Work that takes longer than anybody waits for an answer: `Jobs`.
 * @ingroup qbuem_msg
 *
 * Whoever starts a job has its number at once, and asks with it how far it is and for the result. `Jobs` is a module like
 * others, so its address can be behind a `Door`, too.
 *
 * @code
 * using Renders = Jobs<Scene, Picture>;
 *
 * Renders jobs({.workers = 2, .waiting = 100});
 * dispatcher.spawn(jobs.run([&pool](Renders::Run job) -> Task<Result<Picture>> {
 *   for (int i = 0; i < 100 && !job.stop().stop_requested(); ++i) {
 *     co_await pool.run([&] { render_part(job.question(), i); });     // computes on another thread
 *     job.progress(i + 1);
 *   }
 *   co_return picture;
 * }));
 *
 * Renders::Client client(jobs.address());                              // for any thread
 * auto s = co_await client.start(scene, {.key = "order-17", .limit = 10min}); // no_buffer_space: too much to do
 * s = co_await client.look(s->id, s->version, 10s);                    // when something has changed
 * s = co_await client.wait(s->id, 10min);                              // the end
 * (void)co_await client.cancel(s->id);
 * @endcode
 *
 * | What goes wrong | What happens |
 * | :-- | :-- |
 * | the client has not heard the answer and starts it again | with the same `key` it gets the same job |
 * | more than `waiting` jobs wait | `no_buffer_space`, at once |
 * | an error that may pass | it is tried again, `attempts` times at most |
 * | its `limit` is over, also while it waits or if it hangs | it ends with `timed_out`, and `stop()` is requested |
 * | an exception | the job ends with an error, and the others go on |
 *
 * **All is in memory.** When the process ends the jobs are gone, and their numbers are unknown to the next one. `on_change`
 * is where a program writes them to its database and its log.
 *
 * All of it, also `work`, is on the thread of `run()`: leave long computations to an `OffloadPool`.
 * @{
 */

#include <qbuem/common.hpp>
#include <qbuem/core/awaiters.hpp>
#include <qbuem/core/cancel.hpp>
#include <qbuem/core/task.hpp>
#include <qbuem/crypto/random.hpp>
#include <qbuem/msg/errors.hpp>
#include <qbuem/msg/inbox.hpp>
#include <qbuem/msg/wire.hpp>
#include <qbuem/pipeline/async_channel.hpp>
#include <qbuem/pipeline/task_group.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <exception>
#include <functional>
#include <memory>
#include <optional>
#include <set>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>

namespace qbuem {

/** @brief How far a job is. */
enum class JobState : uint8_t { Queued, Running, Done, Failed, Cancelled };

/** @brief What is known of a job. */
template <typename A>
struct JobStatus {
  /// Its name between processes.
  static constexpr std::string_view kName = "qbuem::JobStatus";
  /// Number of the job.
  uint64_t id = 0;
  uint64_t version = 0; ///< One more with each change.
  /// Where it is on its way.
  JobState state = JobState::Queued;
  /// What the function has said with `progress()`.
  int32_t percent = 0;
  /// Attempts that have begun.
  int32_t attempts = 0;
  uint32_t error_number = 0; ///< See `error()`.
  A result{};                ///< If it is `Done`.

  /// Nothing will change any more.
  [[nodiscard]] bool ended() const noexcept { return state >= JobState::Done; }
  /// Why it has `Failed`, or `operation_canceled`. An error of a category of your own is `io_error` here.
  [[nodiscard]] std::error_code error() const noexcept {
    return state == JobState::Failed || state == JobState::Cancelled ? msg::detail::error_with(error_number) : std::error_code{};
  }
};

/** @brief The errors that are likely to be gone the next time. */
inline bool may_pass(std::error_code e) noexcept {
  return e == std::errc::connection_refused || e == std::errc::connection_reset || e == std::errc::not_connected ||
         e == std::errc::resource_unavailable_try_again || e == std::errc::no_buffer_space || e == std::errc::device_or_resource_busy;
}

/** @brief Work of one kind: a `Q` goes in, and after a while there is an `A`. */
template <typename Q, typename A>
class Jobs {
  static_assert(msg::Message<Q> || std::equality_comparable<Q>, "Jobs must be able to see whether two questions with one key are the same");

public:
  /// What there is to say about a job.
  using Status = JobStatus<A>;

  /// Start a job. `Client::start()` sends it.
  struct Submit {
    /// The new job, or the one that has this key.
    using Answer = Status;
    /// Its name between processes.
    static constexpr std::string_view kName = "qbuem::Jobs::Submit";
    /// What to do.
    Q question{};
    /// See `StartOptions`.
    std::string key;
    /// See `StartOptions`. 0: no limit.
    int64_t limit_ms = 0;
  };
  /// Ask how a job is. Answered when the version is above `seen`: now, or later.
  struct Look {
    /// How it is.
    using Answer = Status;
    /// Its name between processes.
    static constexpr std::string_view kName = "qbuem::Jobs::Look";
    /// The job.
    uint64_t id = 0;
    /// The version that is known. 0: none.
    uint64_t seen = 0;
  };
  /// Give a job up. `Client::cancel()` sends it.
  struct Cancel {
    /// How it is afterwards.
    using Answer = Status;
    /// Its name between processes.
    static constexpr std::string_view kName = "qbuem::Jobs::Cancel";
    /// The job.
    uint64_t id = 0;
  };
  /// What this module understands.
  using Api = Protocol<Submit, Look, Cancel>;

  /// Limits, and what to do after errors.
  struct Options {
    size_t workers = 1;  ///< Jobs that are under way at the same time.
    size_t waiting = 64; ///< Jobs that wait. More are refused.
    size_t keep = 1000;  ///< Jobs that have ended and can still be asked for.
    /// In all, with the first one.
    int attempts = 3;
    std::chrono::milliseconds first_pause{100}; ///< Before the second attempt. Twice as long each time, and never quite the same.
    /// Whether an error may pass.
    bool (*try_again)(std::error_code) = &may_pass;
    /// Hears of each new state, in order, on the thread of `run()`. Must not block: tell it to a module that writes it down.
    std::function<void(const Status &, const Q &, const std::string &key)> on_change{};
  };

private:
  using Clock = std::chrono::steady_clock;
  struct Job {
    Status status;
    std::string key;
    Q question;
    Clock::time_point until;
    std::stop_source stop{};
    std::vector<Reply<Status>> watchers{};
  };
  struct Progress {
    uint64_t id;
    int32_t percent;
  };
  struct Close {};
  struct GiveUp {};
  using Inside = Protocol<Progress, Close, GiveUp>;

public:
  /** @brief One attempt at a job, for the function that does it. */
  class Run {
  public:
    /// What to do.
    [[nodiscard]] const Q &question() const noexcept { return job_->question; }
    /// Number of the job.
    [[nodiscard]] uint64_t id() const noexcept { return job_->status.id; }
    /// 1 for the first.
    [[nodiscard]] int attempt() const noexcept { return attempt_; }
    /// Requested when nobody wants the result any more: `cancel()`, `give_up()`, or its time is over.
    [[nodiscard]] std::stop_token stop() const noexcept { return job_->stop.get_token(); }
    /// When the time of the job is over.
    [[nodiscard]] std::chrono::steady_clock::time_point until() const noexcept { return job_->until; }
    /// From any thread. Some may get lost if there are many: the next one says more.
    void progress(int percent) const { (void)to_.tell(Progress{job_->status.id, percent}, Priority::Low); }

  private:
    friend class Jobs;
    Run(std::shared_ptr<const Job> j, Address<Inside> to, int attempt) noexcept : job_(std::move(j)), to_(std::move(to)), attempt_(attempt) {}
    std::shared_ptr<const Job> job_;
    Address<Inside> to_;
    int attempt_;
  };

  /// For one job.
  struct StartOptions {
    std::string key{}; ///< Two with the same key are one job, as long as it is known. Best from whoever clicks.
    std::chrono::milliseconds limit{std::chrono::minutes(1)}; ///< From now on, so also for the time in the queue.
  };

  /** @brief The way to ask, for any thread. Also with an address from a `Link`. */
  class Client {
  public:
    Client() = default;
    /// `limit` is for the question itself, and not for the job.
    explicit Client(Address<Api> to, std::chrono::nanoseconds limit = std::chrono::seconds(5)) noexcept : to_(std::move(to)), limit_(limit) {}

    /**
     * `no_buffer_space`: too much to do. `invalid_argument`: this key belongs to another question. `operation_canceled`:
     * no new jobs any more. After `timed_out` or `connection_reset` start it again with the same key.
     */
    Task<Result<Status>> start(Q question, StartOptions o = {}) const {
      return to_.ask(Submit{std::move(question), std::move(o.key), o.limit.count()}, limit_);
    }
    /// How it is now. `no_such_file_or_directory` if it is not known, perhaps not any more.
    Task<Result<Status>> look(uint64_t id) const { return to_.ask(Look{id, 0}, limit_); }
    /// As soon as the version is above `seen`. `timed_out` if nothing has changed for so long.
    Task<Result<Status>> look(uint64_t id, uint64_t seen, std::chrono::nanoseconds limit) const { return to_.ask(Look{id, seen}, limit); }
    /// When it has ended.
    Task<Result<Status>> wait(uint64_t id, std::chrono::nanoseconds limit) const { return wait_until(to_, id, detail::msg_time_after(limit)); }
    /// Give up. If it is running already the answer still says so: it ends when the function has seen it and comes back.
    Task<Result<Status>> cancel(uint64_t id) const { return to_.ask(Cancel{id}, limit_); }

  private:
    static Task<Result<Status>> wait_until(Address<Api> to, uint64_t id, Clock::time_point until) {
      uint64_t seen = 0;
      for (;;) {
        const auto left = until - Clock::now();
        if (left <= Clock::duration::zero()) co_return error(std::errc::timed_out);
        auto s = co_await to.ask(Look{id, seen}, left);
        if (!s || s->ended()) co_return s;
        seen = s->version;
      }
    }
    Address<Api> to_;
    std::chrono::nanoseconds limit_{std::chrono::seconds(5)};
  };

  /// Nothing begins before `run()`.
  explicit Jobs(Options options = {}) : core_(std::make_shared<Core>(std::move(options))) {}

  /// For `Client`, or for a `Door`.
  [[nodiscard]] Address<Api> address() const noexcept { return core_->box.address(); }
  /// For this process.
  [[nodiscard]] Client client() const { return Client(address()); }

  /**
   * @brief Does it all, on this thread, until `close()` has been called and all jobs have ended. Once.
   * @param work `Task<Result<A>>(Run)`. It is never destroyed while it waits, only asked through `Run::stop()`. If it does
   *             not come back in time the job ends without it, and another one begins; but this function ends only after
   *             all have come back.
   */
  template <typename Work>
  Task<void> run(Work work) {
    return run_all(core_, std::make_shared<Work>(std::move(work)));
  }
  /** @brief No new jobs. Those that are there will be done. From any thread. */
  void close() const {
    core_->closed.store(true, std::memory_order_release);
    tell(Close{});
  }
  /** @brief Cancel all jobs. From any thread. */
  void give_up() const { tell(GiveUp{}); }

private:
  static std::unexpected<std::error_code> error(std::errc e) { return std::unexpected(std::make_error_code(e)); }
  static constexpr size_t kWatchers = 64; ///< Of one job.

  template <typename M>
  void tell(M m) const { // of these there are only a few, so they have their room
    (void)core_->inside.address().tell(m, Priority::High);
  }

  struct Back { ///< What a function has given.
    std::optional<Result<A>> result;
    AsyncChannel<char> is_here{1};
  };

  struct Core {
    explicit Core(Options o) : options(std::move(o)), wake(std::max<size_t>(options.workers, 1) + 1), workers(std::max<size_t>(options.workers, 1)) {
      uint32_t r = 1;
      (void)crypto::random_fill({reinterpret_cast<uint8_t *>(&r), sizeof(r)});
      last = uint64_t{r} << 20U; // so that a number from before a restart is none now. Below 2^53: exact in JavaScript, too
    }

    void on(Submit &m, Reply<Status> reply) {
      // The client has not heard our answer and asks once more: the same job, not a second one.
      if (const auto it = by_key.find(m.key); !m.key.empty() && it != by_key.end()) {
        const Job &job = *jobs.at(it->second);
        if (!same(job.question, m.question)) reply(error(std::errc::invalid_argument));
        else reply(job.status);
        return;
      }
      if (closed.load(std::memory_order_acquire)) return reply(error(std::errc::operation_canceled));
      if (m.limit_ms <= 0 || m.limit_ms > kLongest) return reply(error(std::errc::argument_out_of_domain));
      // Full: say so now, while the client can still do something else. Nothing has been stored.
      if (waiting.size() >= options.waiting) return reply(error(std::errc::no_buffer_space));
      const uint64_t id = ++last;
      auto job = std::make_shared<Job>(Job{.status = {.id = id, .version = 1}, .key = std::move(m.key), .question = std::move(m.question), .until = Clock::now() + std::chrono::milliseconds(m.limit_ms)});
      if (!job->key.empty()) by_key.emplace(job->key, id);
      const bool is_next = deadlines.empty() || job->until < deadlines.begin()->first;
      deadlines.emplace(job->until, id);
      if (is_next) (void)clock.try_send(0);
      waiting.push_back(id);
      (void)wake.try_send(0);
      jobs.emplace(id, job);
      tell_owner(*job);
      reply(job->status);
    }
    void on(Look &m, Reply<Status> reply) {
      const auto it = jobs.find(m.id);
      if (it == jobs.end()) return reply(error(std::errc::no_such_file_or_directory));
      Job &job = *it->second;
      if (job.status.version > m.seen || job.status.ended()) return reply(job.status);
      if (job.watchers.size() == kWatchers) job.watchers.erase(job.watchers.begin()); // it hears that at once and may ask again
      job.watchers.push_back(std::move(reply));
    }
    void on(Cancel &m, Reply<Status> reply) {
      const auto it = jobs.find(m.id);
      if (it == jobs.end()) return reply(error(std::errc::no_such_file_or_directory));
      const std::shared_ptr<Job> job = it->second;
      job->stop.request_stop(); // the worker says when it has stopped, unless it was ready before
      if (job->status.state == JobState::Queued) end(*job, error(std::errc::operation_canceled));
      reply(job->status);
    }

    void on(Progress &m) {
      change(m.id, [&](Status &s) { s.percent = std::clamp(m.percent, 0, 100); });
    }
    void on(Close & /*m*/) { wake.close(); }
    void on(GiveUp & /*m*/) {
      std::vector<std::shared_ptr<Job>> all;
      for (const auto &[id, job] : jobs)
        if (!job->status.ended()) all.push_back(job);
      for (const auto &job : all) {
        job->stop.request_stop();
        if (job->status.state == JobState::Queued) end(*job, error(std::errc::operation_canceled));
      }
    }

    template <typename F>
    void change(uint64_t id, F f) {
      const auto it = jobs.find(id);
      if (it == jobs.end() || it->second->status.ended()) return;
      const std::shared_ptr<Job> job = it->second;
      f(job->status);
      changed(*job);
    }
    /// The first who says so is right: the function, its time, or cancel().
    void end(Job &job, Result<A> r) {
      Status &s = job.status;
      if (s.ended()) return;
      if (s.state == JobState::Queued) std::erase(waiting, s.id);
      if (r) {
        s.state = JobState::Done;
        s.result = std::move(*r);
        s.percent = 100;
      } else {
        s.state = r.error() == std::errc::operation_canceled ? JobState::Cancelled : JobState::Failed;
        s.error_number = msg::detail::number_of(r.error());
      }
      deadlines.erase({job.until, s.id});
      changed(job);
      ended.push_back(s.id);
      while (ended.size() > options.keep) { // the memory does not grow
        const auto old = jobs.find(ended.front());
        by_key.erase(old->second->key);
        jobs.erase(old);
        ended.pop_front();
      }
    }
    void changed(Job &job) {
      ++job.status.version;
      tell_owner(job);
      for (auto &w : std::exchange(job.watchers, {})) w(job.status);
    }
    void tell_owner(const Job &job) {
      if (!options.on_change) return;
      try {
        options.on_change(job.status, job.question, job.key);
      } catch (...) { // NOLINT(bugprone-empty-catch): the jobs go on, whatever is wrong with the log
      }
    }
    static bool same(const Q &a, const Q &b) {
      if constexpr (std::equality_comparable<Q>) return a == b;
      else return msg::to_bytes(a) == msg::to_bytes(b);
    }

    static constexpr int64_t kLongest = int64_t{366} * 24 * 3600 * 1000;
    Options options;
    Inbox<Api> box{1024};
    Inbox<Inside> inside{1024};
    AsyncChannel<char> wake;     ///< For the workers: something waits.
    AsyncChannel<char> clock{1}; ///< There is an earlier deadline.
    size_t workers;
    std::atomic<bool> closed{false};
    TaskGroup functions; ///< Those of the user.
    uint64_t last = 0;
    std::unordered_map<uint64_t, std::shared_ptr<Job>> jobs;
    std::unordered_map<std::string, uint64_t> by_key;
    std::deque<uint64_t> waiting, ended;
    std::set<std::pair<Clock::time_point, uint64_t>> deadlines; ///< Of those that have not ended.
  };

  template <typename Work>
  static Task<void> run_all(std::shared_ptr<Core> core, std::shared_ptr<Work> work) {
    TaskGroup all;
    all.spawn(serve(core->box, *core));
    all.spawn(serve(core->inside, *core));
    all.spawn(watch_clock(*core));
    for (size_t i = core->workers; i > 0; --i) all.spawn(worker(core, work));
    (void)co_await all.join();
    (void)co_await core->functions.join();
  }
  template <typename P>
  static Task<Result<void>> serve(Inbox<P> &box, Core &core) {
    co_await box.serve(core);
    co_return Result<void>{};
  }
  /// Here and not in the workers: a job may still wait, or be in a function that does not come back.
  static Task<Result<void>> watch_clock(Core &core) {
    while (!core.clock.is_closed()) {
      while (!core.deadlines.empty() && core.deadlines.begin()->first <= Clock::now()) {
        const std::shared_ptr<Job> job = core.jobs.at(core.deadlines.begin()->second);
        core.end(*job, error(std::errc::timed_out));
        job->stop.request_stop();
      }
      (void)co_await core.clock.recv_until(core.deadlines.empty() ? Clock::now() + std::chrono::hours(1) : core.deadlines.begin()->first);
    }
    co_return Result<void>{};
  }

  template <typename Work>
  static Task<Result<void>> worker(std::shared_ptr<Core> core, std::shared_ptr<Work> work) {
    for (;;) {
      if (core->waiting.empty()) {
        if (core->wake.is_closed()) break;
        (void)co_await core->wake.recv();
        continue;
      }
      const std::shared_ptr<Job> job = core->jobs.at(core->waiting.front());
      core->waiting.pop_front();
      auto r = co_await attempts(*core, work, job);
      core->end(*job, std::move(r));
    }
    if (--core->workers == 0) {
      core->box.close();
      core->inside.close();
      core->clock.close();
    }
    co_return Result<void>{};
  }
  template <typename Work>
  static Task<Result<A>> attempts(Core &core, std::shared_ptr<Work> work, std::shared_ptr<Job> job) {
    const std::stop_token stop = job->stop.get_token();
    auto pause = core.options.first_pause;
    for (int attempt = 1;; ++attempt) {
      core.change(job->status.id, [attempt](Status &s) {
        s.state = JobState::Running;
        s.attempts = attempt;
        s.percent = 0;
      });
      const auto back = std::make_shared<Back>();
      core.functions.spawn(one_attempt(work, Run(job, core.inside.address(), attempt), back));
      if (!back->result) (void)co_await back->is_here.recv_until(job->until);
      if (!back->result) {
        job->stop.request_stop();
        co_return error(std::errc::timed_out);
      }
      Result<A> r = std::move(*back->result);
      if (stop.stop_requested() && !r) co_return error(std::errc::operation_canceled);
      if (r || attempt >= core.options.attempts || !core.options.try_again(r.error())) co_return r;
      uint8_t some = 0;
      (void)crypto::random_fill({&some, 1});
      (void)co_await with_stop(sleep(pause + pause * some / 512), stop);
      if (stop.stop_requested()) co_return error(std::errc::operation_canceled);
      pause *= 2;
    }
  }
  /// Has all it needs, for nobody may be waiting for it any more. To destroy it would be wrong: another thread may just be
  /// computing with its variables.
  template <typename Work>
  static Task<Result<void>> one_attempt(std::shared_ptr<Work> work, Run job, std::shared_ptr<Back> back) {
    try {
      back->result.emplace(co_await (*work)(std::move(job)));
    } catch (...) {
      back->result.emplace(error(std::errc::state_not_recoverable)); // a mistake in the function ends this job, not the worker
    }
    (void)back->is_here.try_send(0);
    co_return Result<void>{};
  }

  std::shared_ptr<Core> core_;
};

} // namespace qbuem

/** @} */
