#pragma once

/**
 * @file qbuem/pipeline/event_actions.hpp
 * @brief Stages that deal with time and with parts: debounce, throttle, scatter and gather.
 * @ingroup qbuem_action
 *
 * They have the interface of an Action: push(), start(), drain(), stop(), output(). Times are
 * exact to about a millisecond.
 */

#include <qbuem/core/awaiters.hpp>
#include <qbuem/pipeline/concepts.hpp>
#include <qbuem/pipeline/stage.hpp>
#include <qbuem/pipeline/stream.hpp>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <functional>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

namespace qbuem {

/// Settings of a DebounceAction.
struct DebounceConfig {
  /// How long nothing must follow an item.
  std::chrono::milliseconds gap{100};
  /// Items that the input has room for.
  size_t channel_cap = 256;
  std::shared_ptr<TimeSource> time{}; ///< For tests, see ManualClock. Null: the real time.
};

/// Passes on an item when none has followed for `gap`; those that were followed are dropped.
template <typename T>
class DebounceAction : public detail::StageHandle<detail::StageState<T, T>, T, T> {
  using State = detail::StageState<T, T>;
  using Handle = detail::StageHandle<State, T, T>;

public:
  /// Its settings.
  using Config = DebounceConfig;

  /// Does nothing before start().
  explicit DebounceAction(Config cfg = {}) : Handle(std::make_shared<State>()), cfg_(cfg) {
    this->state_->in = std::make_shared<AsyncChannel<ContextualItem<T>>>(cfg.channel_cap);
  }

  /// Begin.
  /// @param out Gets the results; null: nobody does.
  void start(Dispatcher &dispatcher, std::shared_ptr<AsyncChannel<ContextualItem<T>>> out = nullptr) {
    this->state_->out = std::move(out);
    this->runs_on(dispatcher);
    this->state_->start_workers(dispatcher, 1, [this](size_t) { return run(this->state_, cfg_); });
  }

private:
  static Task<void> run(std::shared_ptr<State> st, Config cfg) {
    while (auto item = co_await st->in->recv()) {
      for (;;) {
        std::optional<ContextualItem<T>> next;
        try {
          if (cfg.time) next = co_await detail::recv_until(*st->in, *cfg.time, detail::later(cfg.time->now(), cfg.gap));
          else next = co_await st->in->recv_until(detail::later(std::chrono::steady_clock::now(), cfg.gap));
        } catch (const std::bad_alloc &) { // no timer: rather too early than never
          break;
        }
        if (!next) break; // the time is over, or it was the last
        item = std::move(next);
      }
      if (st->stop.stop_requested()) break;
      if (st->out) (void)co_await st->out->send(std::move(*item));
    }
    st->leave();
  }

  Config cfg_;
};

/// Settings of a ThrottleAction.
struct ThrottleConfig {
  /// Items that pass in a second.
  size_t rate_per_sec = 1000;
  size_t burst = 100; ///< So many may pass at once after a pause.
  size_t channel_cap = 1024; ///< Items that the input has room for.
  std::shared_ptr<TimeSource> time{}; ///< For tests, see ManualClock. Null: the real time.
};

/// Lets at most `rate_per_sec` items pass in the long run. The others wait; none is dropped.
template <typename T>
class ThrottleAction : public detail::StageHandle<detail::StageState<T, T>, T, T> {
  using State = detail::StageState<T, T>;
  using Handle = detail::StageHandle<State, T, T>;

public:
  /// Its settings.
  using Config = ThrottleConfig;

  /// Does nothing before start().
  explicit ThrottleAction(Config cfg = {}) : Handle(std::make_shared<State>()), cfg_(cfg) {
    cfg_.rate_per_sec = std::max<size_t>(cfg.rate_per_sec, 1);
    cfg_.burst = std::max<size_t>(cfg.burst, 1);
    this->state_->in = std::make_shared<AsyncChannel<ContextualItem<T>>>(cfg.channel_cap);
  }

  /// Begin.
  /// @param out Gets the results; null: nobody does.
  void start(Dispatcher &dispatcher, std::shared_ptr<AsyncChannel<ContextualItem<T>>> out = nullptr) {
    this->state_->out = std::move(out);
    this->runs_on(dispatcher);
    this->state_->start_workers(dispatcher, 1, [this](size_t) { return run(this->state_, cfg_); });
  }

private:
  static Task<void> run(std::shared_ptr<State> st, Config cfg) {
    const auto clock = [&cfg] { return cfg.time ? cfg.time->now() : std::chrono::steady_clock::now(); };
    const auto per_item = std::chrono::nanoseconds(1'000'000'000 / cfg.rate_per_sec);
    const auto saved = per_item * static_cast<int64_t>(cfg.burst - 1);
    // An item is due `per_item` after the one before. After a pause up to `burst` are due at once.
    auto due = clock() - saved;
    for (;;) {
      auto item = st->in->try_recv();
      // As long as items are waiting, what a timer was late is made up for by those that follow.
      const auto credit = item ? std::max<std::chrono::nanoseconds>(saved, std::chrono::milliseconds(2)) : saved;
      if (!item) item = co_await st->in->recv();
      if (!item) break;
      auto now = clock();
      due = std::max(due, now - credit);
      while (now < due && !st->stop.stop_requested()) {
        const auto ms = std::chrono::ceil<std::chrono::milliseconds>(due - now).count();
        // Look at stop() meanwhile.
        bool slept = false;
        try {
          if (cfg.time) (void)co_await with_timeout(cfg.time->sleep_until(due), std::chrono::milliseconds(100));
          slept = cfg.time != nullptr;
        } catch (const std::bad_alloc &) {} // NOLINT(bugprone-empty-catch): sleep() needs none
        if (!slept) co_await sleep(static_cast<int>(std::clamp<int64_t>(ms, 1, 100)));
        now = clock();
      }
      if (st->stop.stop_requested()) break;
      due += per_item;
      if (st->out) (void)co_await st->out->send(std::move(*item));
    }
    st->leave();
  }

  Config cfg_;
};

/// Settings of a ScatterGatherAction.
struct ScatterGatherConfig {
  size_t max_parallel = 8; ///< So many parts of an item are worked on at the same time.
  size_t channel_cap = 256; ///< Items that the input has room for.
  ServiceRegistry *registry = nullptr; ///< Null: global_registry().
  ItemErrorFn on_error{};              ///< A part failed. The others are gathered without it.
};

/// What a ScatterGatherAction shares with its worker.
template <typename In, typename SubIn, typename SubOut, typename Out>
struct ScatterGatherState : detail::StageState<In, Out> {
  /// Splits an item.
  std::function<std::vector<SubIn>(In)> scatter;
  /// Works on a part.
  StageFn<SubIn, SubOut> process;
  /// Puts the results together.
  std::function<Out(In, std::vector<SubOut>)> gather;
  /// The settings.
  ScatterGatherConfig cfg;
};

/**
 * @brief Splits an item into parts, works on them at the same time, and puts the results together.
 *
 * All of it happens on one reactor: this helps if `process` waits for something, not if it computes.
 */
template <typename In, typename SubIn, typename SubOut, typename Out>
class ScatterGatherAction
    : public detail::StageHandle<ScatterGatherState<In, SubIn, SubOut, Out>, In, Out> {
  using State = ScatterGatherState<In, SubIn, SubOut, Out>;
  using Handle = detail::StageHandle<State, In, Out>;

public:
  /// Splits an item.
  using ScatterFn = std::function<std::vector<SubIn>(In)>;
  using GatherFn = std::function<Out(In, std::vector<SubOut>)>; ///< The results have the order of the parts.
  using Config = ScatterGatherConfig; ///< Its settings.

  /// Does nothing before start().
  template <typename FnT>
    requires ActionFn<FnT, SubIn, SubOut>
  ScatterGatherAction(ScatterFn scatter, FnT process, GatherFn gather, Config cfg = {})
      : Handle(std::make_shared<State>()) {
    State &st = *this->state_;
    st.scatter = std::move(scatter);
    st.process = std::move(process);
    st.gather = std::move(gather);
    st.cfg = std::move(cfg);
    st.cfg.max_parallel = std::max<size_t>(st.cfg.max_parallel, 1);
    st.in = std::make_shared<AsyncChannel<ContextualItem<In>>>(st.cfg.channel_cap);
  }

  /// Begin.
  /// @param out Gets the results; null: nobody does.
  void start(Dispatcher &dispatcher, std::shared_ptr<AsyncChannel<ContextualItem<Out>>> out = nullptr) {
    this->state_->out = std::move(out);
    this->runs_on(dispatcher);
    this->state_->start_workers(dispatcher, 1, [this](size_t) { return run(this->state_); });
  }

private:
  /// One item while its parts are worked on.
  struct Job {
    std::vector<SubIn> parts;
    std::vector<std::optional<SubOut>> results;
    size_t next = 0;
    detail::WorkerCount running;
  };

  /// The next part that nobody works on yet; the number of parts if there is none.
  static size_t take(Job &job, const ActionEnv &env) {
    return job.next < job.parts.size() && !env.stop.stop_requested() ? job.next++ : job.parts.size();
  }
  static void keep(const State &st, Job &job, const ActionEnv &env, size_t i, Result<SubOut> r) {
    if (r) job.results[i].emplace(std::move(*r));
    else failed(st, env, r.error());
  }
  static void failed(const State &st, const ActionEnv &env, std::error_code error) {
    detail::tell(st.cfg.on_error, error, env.ctx);
  }

  /// Works on one part after the other. Only when one has to wait a coroutine is made, which does the rest.
  static void work(const std::shared_ptr<State> &st, const std::shared_ptr<Job> &job, const ActionEnv &env) {
    job->running.enter();
    for (size_t i = take(*job, env); i < job->parts.size(); i = take(*job, env)) {
      try {
        StageStep<SubOut> step = st->process(std::move(job->parts[i]), env);
        if (!step.start()) {
          auto rest = go_on(st, job, env, std::move(step), i);
          const auto h = rest.handle;
          rest.detach();
          return h.resume();
        }
        keep(*st, *job, env, i, step.await_resume());
      } catch (...) {
        failed(*st, env, detail::error_of(std::current_exception()));
      }
    }
    job->running.leave();
  }
  static Task<void> go_on(std::shared_ptr<State> st, std::shared_ptr<Job> job, ActionEnv env, StageStep<SubOut> first, size_t i) {
    std::optional<StageStep<SubOut>> step(std::move(first));
    for (; i < job->parts.size(); i = take(*job, env)) {
      try {
        if (!step) step.emplace(st->process(std::move(job->parts[i]), env));
        keep(*st, *job, env, i, co_await *step);
      } catch (...) {
        failed(*st, env, detail::error_of(std::current_exception()));
      }
      step.reset();
    }
    job->running.leave();
  }

  static Task<void> run(std::shared_ptr<State> st) {
    ServiceRegistry *registry = st->cfg.registry != nullptr ? st->cfg.registry : &global_registry();
    std::shared_ptr<Job> job; // one after the other uses it
    while (auto item = co_await st->in->recv()) {
      if (st->stop.stop_requested()) break;
      std::optional<Out> out;
      std::error_code error;
      try {
        if (!job) job = std::make_shared<Job>();
        job->parts = st->scatter(item->value);
        job->results.clear();
        job->results.resize(job->parts.size());
        job->next = 0;
        // Each runs until it has to wait. If nothing waits the first does all the work.
        for (size_t i = 0; i < st->cfg.max_parallel && job->next < job->parts.size(); ++i) {
          if (st->stop.stop_requested()) break;
          work(st, job, {.ctx = item->ctx, .stop = st->stop.get_token(), .worker_idx = i, .registry = registry});
        }
        co_await job->running.idle();
        std::vector<SubOut> results;
        results.reserve(job->results.size());
        for (auto &r : job->results)
          if (r) results.push_back(std::move(*r));
        out.emplace(st->gather(std::move(item->value), std::move(results)));
      } catch (...) {
        error = detail::error_of(std::current_exception());
      }
      if (error) detail::tell(st->cfg.on_error, error, item->ctx);
      if (out && st->out) (void)co_await st->out->send(ContextualItem<Out>{std::move(*out), std::move(item->ctx)});
    }
    st->leave();
  }
};

} // namespace qbuem
