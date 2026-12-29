#pragma once

/**
 * @file qbuem/pipeline/circuit_breaker.hpp
 * @brief Stops calling something that keeps failing, and tries it again after a while.
 * @defgroup qbuem_circuit_breaker CircuitBreaker
 * @ingroup qbuem_pipeline
 *
 * - Closed: everything goes through. After `failure_threshold` failures in a row it opens.
 * - Open: everything is refused, for `timeout`.
 * - Half-open: up to `success_threshold` requests go through as a test. If that many succeed it
 *   closes, with the first failure it opens again.
 *
 * All functions can be called by any thread. While it is closed they take no lock.
 * @{
 */

#include <qbuem/common.hpp>
#include <qbuem/core/task.hpp>
#include <qbuem/core/ticks.hpp>
#include <qbuem/pipeline/action_env.hpp>
#include <qbuem/pipeline/concepts.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <system_error>
#include <utility>

namespace qbuem {

/// Closed: everything passes. Open: nothing does. HalfOpen: a few pass to see whether it works again.
enum class CircuitBreakerState { Closed, Open, HalfOpen };

/// Settings of a CircuitBreaker.
struct CircuitBreakerConfig {
  /// So many failures in a row open it.
  size_t failure_threshold = 5;
  /// So many that work close it again, and so many are let through to try.
  size_t success_threshold = 2;
  /// How long it stays open before something is tried.
  std::chrono::milliseconds timeout{30000};
  /// Called with (from, to), by the thread whose call made the change. What it throws is only reported.
  std::function<void(CircuitBreakerState, CircuitBreakerState)> on_state_change = nullptr;
};

/// Stops asking for something that keeps failing, and tries again after a while. From any thread.
class CircuitBreaker {
public:
  /// Closed, open or half-open.
  using State = CircuitBreakerState;
  /// Its settings.
  using Config = CircuitBreakerConfig;

  /// It is closed at first.
  explicit CircuitBreaker(Config cfg = {}) : cfg_(std::move(cfg)) {
    cfg_.failure_threshold = std::max<size_t>(cfg_.failure_threshold, 1);
    cfg_.success_threshold = std::max<size_t>(cfg_.success_threshold, 1);
  }

  /// If true, report the outcome with record_success() or record_failure().
  [[nodiscard]] bool allow_request() noexcept {
    if (state_.load(std::memory_order_acquire) == State::Closed) return true;
    Change change;
    bool allowed = false;
    {
      const std::lock_guard lock(mu_);
      const auto now = Clock::now();
      if (state_ == State::Closed) return true;
      // Also when tests were let through and nothing has been heard of them since.
      if (now - since_ >= detail::in_nanoseconds(cfg_.timeout)) {
        change = to(State::HalfOpen);
        since_ = now;
      }
      if (state_ == State::HalfOpen && tests_ < cfg_.success_threshold) {
        ++tests_;
        allowed = true;
      }
    }
    tell(change);
    return allowed;
  }

  /// What was allowed has worked.
  void record_success() noexcept {
    if (state_.load(std::memory_order_acquire) == State::Closed) {
      // Only write if it changes something: the counter is shared by all threads.
      if (failures_.load(std::memory_order_relaxed) != 0) failures_.store(0, std::memory_order_relaxed);
      return;
    }
    Change change;
    {
      const std::lock_guard lock(mu_);
      if (state_ == State::HalfOpen && ++successes_ >= cfg_.success_threshold) change = to(State::Closed);
    }
    tell(change);
  }

  /// What was allowed has failed.
  void record_failure() noexcept {
    if (state_.load(std::memory_order_acquire) == State::Closed &&
        failures_.fetch_add(1, std::memory_order_relaxed) + 1 < cfg_.failure_threshold)
      return;
    Change change;
    {
      const std::lock_guard lock(mu_);
      if (state_ != State::Open) change = to(State::Open);
    }
    tell(change);
  }

  /// What it is at the moment.
  [[nodiscard]] State state() const noexcept { return state_.load(std::memory_order_acquire); }
  /// In a row, while it is closed.
  [[nodiscard]] size_t failure_count() const noexcept { return failures_.load(std::memory_order_relaxed); }
  /// While it is half-open.
  [[nodiscard]] size_t success_count() const noexcept {
    const std::lock_guard lock(mu_);
    return successes_;
  }

  /// Close it, without telling anybody.
  void reset() noexcept {
    const std::lock_guard lock(mu_);
    (void)to(State::Closed);
  }

private:
  using Clock = std::chrono::steady_clock;
  using Change = std::optional<std::pair<State, State>>;

  Change to(State next) noexcept {
    const State before = state_.exchange(next, std::memory_order_acq_rel);
    if (next == State::Open) since_ = Clock::now();
    failures_.store(0, std::memory_order_relaxed);
    successes_ = 0;
    tests_ = 0;
    if (before == next) return std::nullopt;
    return std::pair{before, next};
  }
  /// Without the lock, so that the callback may use the breaker.
  void tell(const Change &c) const noexcept {
    if (c && cfg_.on_state_change) (void)detail::guarded([&] { cfg_.on_state_change(c->first, c->second); });
  }

  Config cfg_;
  std::atomic<State> state_{State::Closed};
  std::atomic<size_t> failures_{0};
  mutable std::mutex mu_;
  size_t successes_ = 0;
  size_t tests_ = 0;         ///< Let through since it is half-open.
  Clock::time_point since_{}; ///< Open, or the last tests.
};

/// Calls a stage function through a breaker; `errc::connection_refused` while that is open.
template <typename In, typename Out>
class CircuitBreakerAction {
public:
  /// The function behind it.
  using InnerFn = StageFn<In, Out>;

  /// @param cb Can be shared with other stages.
  /// @param fn A stage's function.
  template <typename FnT>
    requires ActionFn<FnT, In, Out>
  CircuitBreakerAction(std::shared_ptr<CircuitBreaker> cb, FnT fn)
      : cb_(std::move(cb)), fn_(std::move(fn)) {}

  /// No coroutine if the function does not wait. `env` has to stay until the step is over.
  StageStep<Out> operator()(In item, const ActionEnv &env) {
    if (!cb_->allow_request()) return unexpected(std::make_error_code(std::errc::connection_refused));
    try {
      auto step = fn_(std::move(item), env);
      if (!step.start()) return later(std::move(step));
      return counted(step.await_resume());
    } catch (...) {
      cb_->record_failure();
      throw;
    }
  }

  /// The breaker.
  [[nodiscard]] const CircuitBreaker &breaker() const { return *cb_; }

private:
  Result<Out> counted(Result<Out> r) noexcept(std::is_nothrow_move_constructible_v<Out>) {
    if (r || is_no_result(r.error())) cb_->record_success();
    else cb_->record_failure();
    return r;
  }
  Task<Result<Out>> later(StageStep<Out> step) {
    std::optional<Result<Out>> result;
    try {
      result.emplace(co_await step);
    } catch (...) {
      cb_->record_failure();
      throw;
    }
    co_return counted(std::move(*result));
  }

  std::shared_ptr<CircuitBreaker> cb_;
  InnerFn fn_;
};

} // namespace qbuem

/** @} */
