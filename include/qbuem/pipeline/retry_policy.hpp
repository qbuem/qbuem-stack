#pragma once

/**
 * @file qbuem/pipeline/retry_policy.hpp
 * @brief Retry policy — RetryAction, RetryConfig, BackoffStrategy
 * @defgroup qbuem_retry RetryPolicy
 * @ingroup qbuem_pipeline
 *
 * RetryAction wraps an action function with retry logic.
 * Supports exponential backoff, fixed delay, and jitter strategies.
 *
 * ## Usage example
 * @code
 * RetryConfig cfg{.max_attempts=5, .strategy=BackoffStrategy::Jitter};
 * auto retry_fn = make_retry_action<int, int>(my_fn, cfg);
 * @endcode
 * @{
 */

#include <qbuem/common.hpp>
#include <qbuem/core/awaiters.hpp>
#include <qbuem/core/growing_pause.hpp>
#include <qbuem/core/task.hpp>
#include <qbuem/crypto/random_pool.hpp>
#include <qbuem/pipeline/action_env.hpp>
#include <qbuem/pipeline/concepts.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <functional>
#include <stop_token>
#include <system_error>

namespace qbuem {

/**
 * @brief Backoff strategy enumeration.
 *
 * - Fixed:       Applies the same delay to every retry.
 * - Exponential: delay = base * 2^attempt (capped at max_delay).
 * - Jitter:      delay = base * 2^attempt + random(0, base * 2^attempt * 0.1).
 */
enum class BackoffStrategy { Fixed, Exponential, Jitter };

/**
 * @brief Retry policy configuration structure.
 */
struct RetryConfig {
    size_t max_attempts                              = 3;       ///< Maximum number of attempts
    std::chrono::milliseconds base_delay{100};                  ///< Base delay
    std::chrono::milliseconds max_delay{30000};                 ///< Maximum delay cap
    BackoffStrategy strategy                         = BackoffStrategy::Exponential; ///< Backoff strategy
    /// Function to determine whether an error is retriable (default: retry all errors)
    std::function<bool(const std::error_code&)> is_retriable = [](const std::error_code&) { return true; };
};

/**
 * @brief Retry wrapper action.
 *
 * Wraps an inner action function and retries on failure according to RetryConfig.
 * Returns the last error on final failure.
 *
 * @tparam In  Input type.
 * @tparam Out Output type.
 */
template <typename In, typename Out>
class RetryAction {
public:
    /** @brief Inner action function type. */
    using InnerFn = StageFn<In, Out>;

    /**
     * @brief Constructs a RetryAction.
     * @param fn  Any function that can be a stage.
     * @param cfg Retry policy configuration.
     */
    template <typename FnT>
      requires ActionFn<FnT, In, Out>
    RetryAction(FnT fn, RetryConfig cfg = {})
        : fn_(std::move(fn)), cfg_(std::move(cfg)) {}

    /**
     * @brief Call the function until it succeeds, or may not be called again.
     *
     * An exception counts as an error, and `no_result()` does not. No coroutine if the first try succeeds without waiting.
     *
     * @param env Has to stay until the step is over.
     * @returns The result, the last error, or `errc::operation_canceled` when `env.stop` is requested.
     */
    StageStep<Out> operator()(In item, const ActionEnv &env) {
        if (cfg_.max_attempts == 0) return unexpected(std::make_error_code(std::errc::operation_not_permitted));
        if (env.stop.stop_requested()) return canceled();
        auto step = detail::try_stage(fn_, In(item), env); // a copy: it may be needed again
        if (!step.start()) return rest(std::move(item), env, std::move(step));
        auto result = detail::result_of(step);
        if (result || is_no_result(result.error())) return result;
        return rest(std::move(item), env, std::move(result));
    }

private:
    InnerFn    fn_;
    RetryConfig cfg_;

    static Result<Out> canceled() { return unexpected(std::make_error_code(std::errc::operation_canceled)); }

    /// From the end of the first try on.
    Task<Result<Out>> rest(In item, const ActionEnv &env, StageStep<Out> step) {
        for (size_t tries = 1;; ++tries) {
            auto result = co_await detail::settled(std::move(step));
            if (result || is_no_result(result.error()) || tries >= cfg_.max_attempts || !cfg_.is_retriable(result.error())) co_return result;
            co_await wait(delay_after(tries), env.stop);
            if (env.stop.stop_requested()) co_return canceled();
            step = detail::try_stage(fn_, In(item), env);
        }
    }

    /// In pieces, to notice a request to stop. Does not wait without a reactor.
    static Task<void> wait(std::chrono::milliseconds time, std::stop_token stop) {
        for (int64_t left = time.count(); left > 0 && !stop.stop_requested(); left -= 100)
            co_await sleep(static_cast<int>(std::min<int64_t>(left, 100)));
    }

    /// Before the next try after `failed` ones, at least 1.
    [[nodiscard]] std::chrono::milliseconds delay_after(size_t failed) const {
        const auto longest = std::max(cfg_.max_delay, std::chrono::milliseconds{0});
        const auto times = cfg_.strategy == BackoffStrategy::Fixed ? 0 : static_cast<int64_t>(std::min<size_t>(failed - 1, 62));
        const int64_t limit = longest.count();
        int64_t ms = detail::doubled(cfg_.base_delay, times, longest).count();
        if (cfg_.strategy == BackoffStrategy::Jitter) {
            ms = std::min(ms + static_cast<int64_t>(crypto::pooled_random_up_to(static_cast<uint64_t>(ms / 10))), limit);
        }
        return std::chrono::milliseconds{ms};
    }
};

/**
 * @brief Factory function that creates a RetryAction from an arbitrary ActionFn.
 *
 * @tparam In  Input type.
 * @tparam Out Output type.
 * @tparam FnT Action function type.
 * @param fn  Action function to wrap.
 * @param cfg Retry policy configuration.
 * @returns RetryAction<In, Out>
 */
template <typename In, typename Out, typename FnT>
  requires ActionFn<FnT, In, Out>
auto make_retry_action(FnT fn, RetryConfig cfg = {})
    -> RetryAction<In, Out>
{
    return RetryAction<In, Out>(std::move(fn), std::move(cfg));
}

} // namespace qbuem

/** @} */
