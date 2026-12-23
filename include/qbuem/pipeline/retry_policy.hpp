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
    using InnerFn = std::function<Task<Result<Out>>(In, ActionEnv)>;

    /**
     * @brief Constructs a RetryAction.
     * @param fn  Any function that can be a stage.
     * @param cfg Retry policy configuration.
     */
    template <typename FnT>
      requires ActionFn<FnT, In, Out>
    RetryAction(FnT fn, RetryConfig cfg = {})
        : fn_(to_full_action_fn<FnT, In, Out>(std::move(fn))), cfg_(std::move(cfg)) {}

    /**
     * @brief Executes the action with retry logic.
     *
     * Retries on failure according to RetryConfig.
     * Returns the last error on final failure.
     *
     * @param item Item to process.
     * @param env  Execution environment.
     * @returns Task<Result<Out>>
     */
    Task<Result<Out>> operator()(In item, ActionEnv env) {
        Result<Out> last_result = unexpected(std::make_error_code(std::errc::operation_not_permitted));

        for (size_t attempt = 0; attempt < cfg_.max_attempts; ++attempt) {
            // Check for cancellation
            if (env.stop.stop_requested()) {
                co_return unexpected(std::make_error_code(std::errc::operation_canceled));
            }

            // Apply delay if not the first attempt
            if (attempt > 0) {
                co_await wait(delay_after(attempt), env.stop);

                if (env.stop.stop_requested()) {
                    co_return unexpected(std::make_error_code(std::errc::operation_canceled));
                }
            }

            // Pass a copy of In (preserve original for retries)
            auto result = co_await fn_(item, env);

            if (result.has_value()) {
                co_return result;
            }

            // Check whether the error is retriable
            last_result = std::move(result);
            if (!cfg_.is_retriable(last_result.error())) {
                break;
            }
        }

        co_return last_result;
    }

private:
    InnerFn    fn_;
    RetryConfig cfg_;

    /// In pieces, to notice a request to stop. Does not wait without a reactor.
    static Task<void> wait(std::chrono::milliseconds time, std::stop_token stop) {
        for (int64_t left = time.count(); left > 0 && !stop.stop_requested(); left -= 100)
            co_await sleep(static_cast<int>(std::min<int64_t>(left, 100)));
    }

    /// Before the next try after `failed` ones, at least 1.
    [[nodiscard]] std::chrono::milliseconds delay_after(size_t failed) const {
        const int64_t limit = std::max<int64_t>(cfg_.max_delay.count(), 0);
        int64_t ms = std::clamp<int64_t>(cfg_.base_delay.count(), 0, limit);
        if (cfg_.strategy != BackoffStrategy::Fixed)
            for (size_t i = 1; i < failed && ms < limit; ++i) ms = ms > limit / 2 ? limit : ms * 2;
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
