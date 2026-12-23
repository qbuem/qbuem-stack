#pragma once

/**
 * @file qbuem/http/backoff.hpp
 * @brief Async-aware backoff strategies for HTTP retry logic.
 * @defgroup qbuem_http_backoff HTTP Backoff
 * @ingroup qbuem_http
 *
 * Provides composable backoff strategy functions and an async sleep primitive
 * that integrates with the Reactor event loop (no thread blocking).
 *
 * ## Usage
 * @code
 * using namespace qbuem::backoff;
 *
 * RetryConfig cfg{
 *     .max_attempts = 4,
 *     .policy       = jitter(200ms, 30s),
 * };
 *
 * // In a coroutine:
 * co_await async_sleep(cfg.policy(attempt));
 * @endcode
 *
 * @{
 */

#include <qbuem/core/awaiters.hpp>
#include <qbuem/core/reactor.hpp>
#include <qbuem/core/task.hpp>
#include <qbuem/crypto/random_pool.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <coroutine>
#include <functional>
#include <limits>
#include <memory>
#include <thread>   // std::this_thread::sleep_for (off-reactor fallback)

namespace qbuem::backoff {

using namespace std::chrono_literals;

/**
 * @brief Backoff policy function: given attempt index (0-based), returns delay.
 *
 * Attempt 0 is the delay before the first retry (i.e., after the first failure).
 */
using BackoffFn = std::function<std::chrono::milliseconds(int attempt)>;

namespace detail {
/// base * 2^attempt, but at most `cap`, whatever the numbers are.
[[nodiscard]] inline std::chrono::milliseconds doubled(std::chrono::milliseconds base, int attempt,
                                                       std::chrono::milliseconds cap) noexcept {
    const int shift = std::max(attempt, 0);
    if (base.count() <= 0) return std::chrono::milliseconds{0};
    if (shift >= 62 || base.count() > (cap.count() >> shift)) return cap;
    return std::min(std::chrono::milliseconds{base.count() * (int64_t{1} << shift)}, cap);
}
} // namespace detail

// ─── Backoff factories ────────────────────────────────────────────────────────

/**
 * @brief Fixed-delay backoff — every retry waits the same amount.
 * @param delay  Constant delay applied to every retry attempt.
 */
[[nodiscard]] inline BackoffFn fixed(std::chrono::milliseconds delay) {
    return [delay](int) { return delay; };
}

/**
 * @brief Linear backoff — delay grows as base * (attempt + 1), capped at cap.
 * @param base  Delay increment per attempt.
 * @param cap   Maximum delay (default: 30 s).
 */
[[nodiscard]] inline BackoffFn linear(
    std::chrono::milliseconds base,
    std::chrono::milliseconds cap = 30s)
{
    return [base, cap](int attempt) -> std::chrono::milliseconds {
        const long long times = static_cast<long long>(std::max(attempt, 0)) + 1;
        if (base.count() > 0 && times > cap.count() / base.count()) return cap;
        return std::min(std::chrono::milliseconds{base.count() * times}, cap);
    };
}

/**
 * @brief Exponential backoff — delay = base * 2^attempt, capped at cap.
 * @param base  Starting delay.
 * @param cap   Maximum delay (default: 30 s).
 */
[[nodiscard]] inline BackoffFn exponential(
    std::chrono::milliseconds base,
    std::chrono::milliseconds cap = 30s)
{
    return [base, cap](int attempt) -> std::chrono::milliseconds {
        return detail::doubled(base, attempt, cap);
    };
}

/**
 * @brief AWS Full Jitter backoff — delay = random(0, min(cap, base * 2^attempt)).
 *
 * Recommended strategy for distributed systems: avoids thundering-herd retries
 * by spreading retries uniformly across the window [0, cap].
 *
 * Reference: https://aws.amazon.com/blogs/architecture/exponential-backoff-and-jitter/
 *
 * @param base  Starting delay.
 * @param cap   Maximum delay (default: 30 s).
 */
[[nodiscard]] inline BackoffFn jitter(
    std::chrono::milliseconds base = 500ms,
    std::chrono::milliseconds cap  = 30s)
{
    return [base, cap](int attempt) -> std::chrono::milliseconds {
        const long long ceil = detail::doubled(base, attempt, cap).count();
        if (ceil <= 0) return std::chrono::milliseconds{0};
        return std::chrono::milliseconds{crypto::pooled_random_up_to(static_cast<uint64_t>(ceil))};
    };
}

/**
 * @brief Decorrelated jitter: a random time between `base` and three times the last one, at most `cap`.
 *
 * It remembers the last time, and starts again at attempt 0. So every loop that retries needs one
 * of its own; copies share the memory. Sharing it is safe but mixes the times.
 */
[[nodiscard]] inline BackoffFn decorrelated(
    std::chrono::milliseconds base = 500ms,
    std::chrono::milliseconds cap  = 30s)
{
    const long long low = std::clamp<long long>(base.count(), 0, std::max<long long>(cap.count(), 0));
    const long long high = std::max(low, static_cast<long long>(cap.count()));
    auto last = std::make_shared<std::atomic<long long>>(low);
    return [low, high, last](int attempt) -> std::chrono::milliseconds {
        const long long before = attempt <= 0 ? low : last->load(std::memory_order_relaxed);
        const long long top = before > high / 3 ? high : std::max(low, before * 3);
        const long long now = low + static_cast<long long>(crypto::pooled_random_up_to(static_cast<uint64_t>(top - low)));
        last->store(now, std::memory_order_relaxed);
        return std::chrono::milliseconds{now};
    };
}

// ─── RetryConfig ─────────────────────────────────────────────────────────────

/**
 * @brief Configuration passed to retry middleware / wrappers.
 */
struct RetryConfig {
    int       max_attempts = 3;        ///< Total attempts (initial + retries)
    BackoffFn policy       = jitter(); ///< Backoff strategy (default: AWS Full Jitter)

    /**
     * @brief Predicate that decides whether a given HTTP status is retryable.
     *
     * Default: retry on network error (status 0), 429 Too Many Requests, and
     * all 5xx server errors.
     */
    std::function<bool(int status)> retryable = [](int s) {
        return s == 0 || s == 429 || s >= 500;
    };
};

// ─── async_sleep ─────────────────────────────────────────────────────────────

/**
 * @brief Asynchronously sleep for `delay` without blocking the reactor thread.
 *
 * Uses `Reactor::register_timer()` so that other coroutines continue to run
 * during the wait — unlike `std::this_thread::sleep_for`.
 *
 * Falls back to blocking sleep when called without a running Reactor
 * (e.g., unit-test contexts).
 *
 * @param delay  How long to wait.
 */
inline Task<void> async_sleep(std::chrono::milliseconds delay) {
    if (delay.count() <= 0) co_return;

    if (Reactor::current() == nullptr) {
        // Off-reactor context: fall back to a blocking sleep.
        std::this_thread::sleep_for(delay);
        co_return;
    }

    const int ms = static_cast<int>(
        std::min<long long>(delay.count(),
                 static_cast<long long>(std::numeric_limits<int>::max())));
    co_await sleep(ms);
}

} // namespace qbuem::backoff

/** @} */
