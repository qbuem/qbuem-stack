#pragma once

/**
 * @file qbuem/msg/retry.hpp
 * @brief Ask again when it is safe: pauses that grow, one time limit for all tries, and a circuit breaker.
 * @ingroup qbuem_msg
 *
 *     CircuitBreaker stock_works({.failure_threshold = 5, .timeout = 2s}); // one for each service, for all who ask it
 *
 *     const auto left = co_await retry([&](auto time) { return stock.ask(Reserve{order, 2}, time); },
 *                                      {.limit = 2s, .breaker = &stock_works});
 *     if (!left) co_return left.error(); // the last error, within 2 s
 */

#include <qbuem/core/awaiters.hpp>
#include <qbuem/core/cancel.hpp>
#include <qbuem/core/task.hpp>
#include <qbuem/crypto/random_pool.hpp>
#include <qbuem/msg/inbox.hpp>
#include <qbuem/msg/jobs.hpp>
#include <qbuem/pipeline/circuit_breaker.hpp>

#include <algorithm>
#include <chrono>
#include <exception>
#include <optional>
#include <stop_token>
#include <system_error>
#include <type_traits>
#include <utility>

namespace qbuem {

/**
 * @brief It has surely not been done, and may work the next time: `not_connected`, `no_buffer_space`, `connection_refused`.
 *
 * Not `timed_out` and `connection_reset`: nobody knows whether it was done. For what may be done twice use `may_pass()`, or a
 * function of your own.
 */
[[nodiscard]] inline bool safe_to_repeat(std::error_code e) noexcept {
  return e == std::errc::connection_refused || (surely_not_done(e) && may_pass(e));
}

/** @brief How `retry()` goes about it. */
struct RetryOptions {
  int attempts = 3;                                       ///< So many tries at most, with the first.
  std::chrono::nanoseconds limit = std::chrono::seconds(5); ///< For everything together. The function gets what is left of it.
  std::chrono::milliseconds first_pause{10};              ///< Each one is twice as long as the one before, and a random part longer or shorter.
  std::chrono::milliseconds longest_pause{1000};          ///< They grow no further than this.
  bool (*again)(std::error_code) = &safe_to_repeat;       ///< After which errors.
  /// Counts the errors for which `may_pass()` is true, and `timed_out`. While it is open nobody is asked: `connection_refused` at once.
  CircuitBreaker *breaker = nullptr;
  std::stop_token stop{}; ///< Ends the pauses, with `operation_canceled`.
};

namespace msg::detail {
template <typename S>
struct ResultOfStep {
  using Type = std::remove_cvref_t<decltype(std::declval<S &>().await_resume())>;
};
template <typename T>
struct ResultOfStep<Result<T>> {
  using Type = Result<T>;
};
} // namespace msg::detail

/**
 * @brief Call `call(time)` until it works, or it makes no sense any more.
 *
 * @param call Gets the time that is left, as `std::chrono::nanoseconds`, and gives a `Result`, or something to be awaited that
 *             gives one: `ask()`, a `Task<Result<T>>`. An exception is passed on and ends it, but `std::bad_alloc`
 *             is the error `not_enough_memory`.
 * @returns The first result, or the last error. `timed_out` if the time was over before the first try.
 */
template <typename F, typename R = typename msg::detail::ResultOfStep<std::invoke_result_t<F &, std::chrono::nanoseconds>>::Type>
Task<R> retry(F call, RetryOptions o = {}) {
  using Clock = std::chrono::steady_clock;
  const auto until = detail::later(Clock::now(), o.limit);
  const auto failed = [](std::errc e) { return R(std::unexpect, std::make_error_code(e)); };
  R last = failed(std::errc::timed_out);
  auto pause = std::clamp<std::chrono::nanoseconds>(o.first_pause, std::chrono::nanoseconds(0), std::chrono::hours(1));
  const auto longest = std::clamp<std::chrono::nanoseconds>(o.longest_pause, pause, std::chrono::hours(1));
  for (int attempt = 1;; ++attempt) {
    if (o.stop.stop_requested()) co_return failed(std::errc::operation_canceled);
    const std::chrono::nanoseconds left = until - Clock::now();
    if (left.count() <= 0) co_return last;
    if (o.breaker != nullptr && !o.breaker->allow_request()) co_return attempt == 1 ? failed(std::errc::connection_refused) : last;
    std::exception_ptr mistake;
    try {
      if constexpr (std::is_same_v<std::remove_cvref_t<std::invoke_result_t<F &, std::chrono::nanoseconds>>, R>) last = call(left);
      else last = co_await call(left);
    } catch (const std::bad_alloc &) {
      last = failed(std::errc::not_enough_memory);
    } catch (...) {
      mistake = std::current_exception();
    }
    if (o.breaker != nullptr) { // an answer that is no, such as "not enough left", comes from a service that works
      if (mistake || (!last && (may_pass(last.error()) || last.error() == std::errc::timed_out))) o.breaker->record_failure();
      else o.breaker->record_success();
    }
    if (mistake) std::rethrow_exception(mistake);
    if (last || attempt >= o.attempts || !o.again(last.error())) co_return last;
    // Not all at the same moment: between a half and the whole.
    const auto nap = pause / 2 + std::chrono::nanoseconds(crypto::pooled_random_up_to(static_cast<uint64_t>(pause.count() / 2)));
    if (Clock::now() + nap >= until) co_return last; // rather now than after a pause for nothing
    (void)co_await with_stop(sleep(nap), o.stop);
    pause = std::min(pause * 2, longest);
  }
}

} // namespace qbuem
