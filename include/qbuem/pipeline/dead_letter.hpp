#pragma once

/**
 * @file qbuem/pipeline/dead_letter.hpp
 * @brief Dead letter queue — DeadLetter, DeadLetterQueue, DlqAction
 * @defgroup qbuem_dead_letter DeadLetterQueue
 * @ingroup qbuem_pipeline
 *
 * Dead Letter Queue implementation that collects failed items for later reprocessing or auditing.
 *
 * ## Usage example
 * @code
 * auto dlq = std::make_shared<DeadLetterQueue<int>>();
 * DlqAction<int, int> action(my_fn, dlq, 3);
 * @endcode
 * @{
 */

#include <qbuem/common.hpp>
#include <qbuem/core/task.hpp>
#include <qbuem/pipeline/action_env.hpp>
#include <qbuem/pipeline/concepts.hpp>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <functional>
#include <iterator>
#include <list>
#include <memory>
#include <mutex>
#include <system_error>
#include <type_traits>
#include <vector>

namespace qbuem {

/**
 * @brief Dead letter entry — failed item + error + context + attempt count.
 *
 * @tparam T Item type.
 */
template <typename T>
struct DeadLetter {
    T item;                                                               ///< Failed item
    Context ctx;                                                          ///< Item context
    std::error_code error;                                                ///< Failure error code
    size_t attempt_count = 1;                                             ///< Total number of attempts
    std::chrono::system_clock::time_point failed_at =
        std::chrono::system_clock::now();                                 ///< Time of failure
};

/**
 * @brief Dead letter queue — collects failed items and supports reprocessing.
 *
 * Thread-safe. Drops the oldest entry when max_size is exceeded.
 *
 * @tparam T Item type.
 */
template <typename T>
class DeadLetterQueue {
public:
    /**
     * @brief Dead letter queue configuration.
     */
    struct Config {
        size_t max_size   = 10000; ///< Maximum number of entries (oldest entry dropped when exceeded)
    };

    /**
     * @brief Creates a DeadLetterQueue with the specified configuration.
     * @param cfg Configuration (defaults are usable as-is).
     */
    explicit DeadLetterQueue(Config cfg = {})
        : cfg_(std::move(cfg)) {}

    /**
     * @brief Adds a dead letter entry (thread-safe).
     *
     * Drops the oldest entry when max_size is exceeded.
     *
     * @param letter Dead letter entry to add.
     */
    void push(DeadLetter<T> letter) {
        std::lock_guard lock(mtx_);
        if constexpr (std::is_nothrow_move_assignable_v<DeadLetter<T>>) {
            if (cfg_.max_size > 0 && queue_.size() >= cfg_.max_size) { // the place of the oldest, which needs no memory
                queue_.front() = std::move(letter);
                queue_.splice(queue_.end(), queue_, queue_.begin());
                ++dropped_;
                return;
            }
        }
        queue_.push_back(std::move(letter)); // if there is no memory nothing has changed
        drop_oldest();
    }

    /**
     * @brief Adds a dead letter entry from an item and error information (thread-safe).
     *
     * @param item     Failed item.
     * @param ctx      Item context.
     * @param err      Failure error code.
     * @param attempts Total number of attempts (default 1).
     */
    void push(T item, Context ctx, std::error_code err, size_t attempts = 1) {
        push(DeadLetter<T>{
            std::move(item),
            std::move(ctx),
            err,
            attempts,
            std::chrono::system_clock::now()
        });
    }

    /**
     * @brief Removes and returns all dead letters (by move). Empties the queue.
     *
     * @returns Vector of all dead letters.
     */
    std::vector<DeadLetter<T>> drain() {
        std::lock_guard lock(mtx_);
        std::vector<DeadLetter<T>> result;
        result.reserve(queue_.size());
        for (auto& letter : queue_)
            result.push_back(std::move(letter));
        queue_.clear();
        return result;
    }

    /// Copies of the oldest letters, which stay in the queue.
    std::vector<DeadLetter<T>> peek(size_t max_n = 100) const {
        std::lock_guard lock(mtx_);
        const auto n = static_cast<std::ptrdiff_t>(std::min(max_n, queue_.size()));
        return {queue_.begin(), std::next(queue_.begin(), n)};
    }

    /// How many letters were thrown away because the queue was full.
    size_t dropped() const noexcept {
        std::lock_guard lock(mtx_);
        return dropped_;
    }

    /**
     * @brief Reprocesses dead letters.
     *
     * Applies fn to each entry and removes successfully processed ones from the queue.
     * Failed entries remain in the queue. An exception counts as an error.
     *
     * If the task is destroyed before it has ended, also by `with_timeout()`, all that has not been
     * processed goes back, with the one that was being worked on: that may be processed twice.
     *
     * @param fn    Reprocessing function.
     * @param max_n Maximum number of entries to reprocess (default SIZE_MAX = all).
     * @returns Number of successfully reprocessed entries.
     */
    Task<size_t> reprocess(
        std::function<Task<Result<void>>(T, Context)> fn,
        size_t max_n = SIZE_MAX)
    {
        // Taken out, so that another call does not work on the same. What is left goes back in any case.
        struct Taken {
            DeadLetterQueue &from;
            std::list<DeadLetter<T>> letters; // begins with those that have failed
            explicit Taken(DeadLetterQueue &q) : from(q) {}
            Taken(const Taken &) = delete;
            Taken &operator=(const Taken &) = delete;
            ~Taken() {
                std::lock_guard lock(from.mtx_);
                from.queue_.splice(from.queue_.begin(), letters); // needs no memory
                from.drop_oldest(); // new ones may have come in the meantime
            }
        } taken(*this);
        {
            std::lock_guard lock(mtx_);
            const auto n = static_cast<std::ptrdiff_t>(std::min(max_n, queue_.size()));
            taken.letters.splice(taken.letters.begin(), queue_, queue_.begin(), std::next(queue_.begin(), n));
        }

        size_t success_count = 0;
        for (auto next = taken.letters.begin(); next != taken.letters.end();) {
            const auto it = next;
            DeadLetter<T> &letter = *it;
            std::error_code error;
            try {
                if (auto result = co_await fn(letter.item, letter.ctx); !result) error = result.error();
            } catch (...) {
                error = detail::error_of(std::current_exception());
            }
            ++next;
            if (!error) {
                ++success_count;
                taken.letters.erase(it);
            } else {
                letter.error = error;
                ++letter.attempt_count;
            }
        }

        co_return success_count;
    }

    /**
     * @brief Returns the current queue size.
     */
    size_t size() const noexcept {
        std::lock_guard lock(mtx_);
        return queue_.size();
    }

    /**
     * @brief Returns true if the queue is empty.
     */
    bool empty() const noexcept {
        std::lock_guard lock(mtx_);
        return queue_.empty();
    }

    /**
     * @brief Clears the queue (thread-safe).
     */
    void clear() noexcept {
        std::lock_guard lock(mtx_);
        queue_.clear();
    }

private:
    /// With the lock.
    void drop_oldest() noexcept {
        while (cfg_.max_size > 0 && queue_.size() > cfg_.max_size) {
            queue_.pop_front();
            ++dropped_;
        }
    }

    Config                    cfg_;
    mutable std::mutex        mtx_;
    std::list<DeadLetter<T>>  queue_; ///< A list, so that letters can go out and back without memory.
    size_t                    dropped_ = 0;
};

/**
 * @brief DLQ-aware action wrapper.
 *
 * Sends failed items to the DeadLetterQueue when the inner action fails.
 * Items are sent to the DLQ only after max_attempts is exceeded.
 *
 * @tparam In  Input type.
 * @tparam Out Output type.
 */
template <typename In, typename Out>
class DlqAction {
public:
    /** @brief Inner action function type. */
    using InnerFn = StageFn<In, Out>;

    /**
     * @brief Creates a DlqAction.
     * @param fn           Inner action function to wrap.
     * @param dlq          Dead letter queue (shared pointer).
     * @param max_attempts Maximum number of attempts before sending to DLQ (default 3).
     */
    template <typename FnT>
      requires ActionFn<FnT, In, Out>
    DlqAction(FnT fn,
              std::shared_ptr<DeadLetterQueue<In>> dlq,
              size_t max_attempts = 3)
        : fn_(std::move(fn))
        , dlq_(std::move(dlq))
        , max_attempts_(max_attempts) {}

    /**
     * @brief Call the function, at most `max_attempts` times. What has failed that often goes to the queue.
     *
     * An exception counts as an error. No coroutine if the function does not wait.
     *
     * @param env Has to stay until the step is over.
     * @returns The result, the last error, or `errc::operation_canceled` when `env.stop` is requested.
     */
    StageStep<Out> operator()(In item, const ActionEnv &env) {
        Result<Out> last = unexpected(std::make_error_code(std::errc::operation_not_permitted));
        for (size_t tries = 0; tries < max_attempts_; ++tries) {
            if (env.stop.stop_requested()) return unexpected(std::make_error_code(std::errc::operation_canceled));
            auto step = detail::try_stage(fn_, In(item), env); // a copy: it may be needed again
            if (!step.start()) return rest(std::move(item), env, std::move(step), tries + 1);
            last = detail::result_of(step);
            if (last || is_no_result(last.error())) return last;
        }
        return give_up(std::move(item), env, std::move(last));
    }

private:
    /// From the end of the try number `tries` on.
    Task<Result<Out>> rest(In item, const ActionEnv &env, StageStep<Out> step, size_t tries) {
        for (;; ++tries) {
            auto result = co_await detail::settled(std::move(step));
            if (result || is_no_result(result.error())) co_return result;
            if (tries >= max_attempts_) co_return give_up(std::move(item), env, std::move(result));
            if (env.stop.stop_requested()) co_return unexpected(std::make_error_code(std::errc::operation_canceled));
            step = detail::try_stage(fn_, In(item), env);
        }
    }
    Result<Out> give_up(In item, const ActionEnv &env, Result<Out> last) {
        if (dlq_) dlq_->push(std::move(item), env.ctx, last.error(), max_attempts_);
        return last;
    }

    InnerFn                              fn_;
    std::shared_ptr<DeadLetterQueue<In>> dlq_;
    size_t                               max_attempts_;
};

} // namespace qbuem

/** @} */
