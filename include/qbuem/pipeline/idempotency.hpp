#pragma once

/**
 * @file qbuem/pipeline/idempotency.hpp
 * @brief Idempotency guarantee — IIdempotencyStore, InMemoryIdempotencyStore, IdempotencyFilter
 * @defgroup qbuem_idempotency Idempotency
 * @ingroup qbuem_pipeline
 *
 * In message-queue environments the same message may be delivered more than once (at-least-once).
 * This module detects and skips duplicate messages based on `IdempotencyKey`.
 *
 * ## Behavior overview
 * 1. `IdempotencyFilter::process(item, env)` reads the `IdempotencyKey` from `env.ctx`.
 * 2. If the key is absent or appears in the store for the first time, the item is returned as-is.
 * 3. If the key has already been processed (duplicate), `std::nullopt` is returned to skip further processing.
 *
 * ## Usage example
 * @code
 * auto store = std::make_shared<InMemoryIdempotencyStore>();
 * IdempotencyFilter<Order> filter(store);
 *
 * // Inside an Action function:
 * auto result = co_await filter.process(order, env);
 * if (!result || !result->has_value()) co_return ...; // skip if duplicate
 * auto item = std::move(**result);
 * @endcode
 * @{
 */

#include <qbuem/common.hpp>
#include <qbuem/core/task.hpp>
#include <qbuem/core/ticks.hpp>
#include <qbuem/pipeline/action_env.hpp>
#include <qbuem/pipeline/concepts.hpp>
#include <qbuem/pipeline/context.hpp>

#include <algorithm>
#include <chrono>
#include <functional>
#include <list>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>

namespace qbuem {

/**
 * @brief Pure virtual interface for an idempotency key store.
 *
 * In distributed environments, implementations backed by external stores such as
 * Redis or a database can be provided.
 * For single-process environments, use `InMemoryIdempotencyStore`.
 */
class IIdempotencyStore {
public:
    virtual ~IIdempotencyStore() = default;

    /**
     * @brief Inserts a key only if absent and returns the result.
     *
     * If the key is not in the store, inserts it and returns `true` (new key = first processing).
     * If the key already exists, does not insert and returns `false` (duplicate = already processed).
     *
     * @param key Idempotency key to insert.
     * @param ttl Key validity period. The same key may be processed again after expiry.
     * @returns `true` = new key (first processing), `false` = duplicate key.
     */
    virtual Step<bool> set_if_absent(std::string_view key, std::chrono::seconds ttl) = 0;

    /**
     * @brief Checks whether a key exists.
     *
     * Keys whose TTL has expired are treated as non-existent.
     *
     * @param key Idempotency key to look up.
     * @returns `true` = key exists and is valid, `false` = absent or expired.
     */
    virtual Step<bool> get(std::string_view key) = 0;

    /**
     * @brief Forget a key, so that the next with it is the first again.
     *
     * For work that has failed: otherwise a second try would count as a duplicate and nobody would ever do it.
     * @returns false if this store cannot do that (the default), or did not know the key.
     */
    virtual Step<bool> forget(std::string_view key) {
        (void)key;
        return false;
    }
};

/**
 * @brief Remembers keys in this process.
 *
 * With `max_entries` keys the oldest is forgotten for every new one, even if its time is not
 * over: choose it larger than the number of keys that come within the time to live.
 */
class InMemoryIdempotencyStore : public IIdempotencyStore {
public:
    /// @param max_entries Keys that it remembers.
    explicit InMemoryIdempotencyStore(size_t max_entries = size_t{1} << 20)
        : max_entries_(std::max<size_t>(max_entries, 1)) {}

    Step<bool> set_if_absent(std::string_view key, std::chrono::seconds ttl) override {
        const std::lock_guard lock(mutex_);
        const auto now = Clock::now();
        // Two at most, so that no call has to clear up after many others.
        for (int i = 0; i < 2 && !order_.empty() && order_.front()->second.until <= now; ++i) forget_oldest();
        if (const auto it = map_.find(key); it != map_.end()) {
            if (it->second.until > now) return false;
            order_.erase(it->second.place);
            map_.erase(it);
        }
        if (map_.size() >= max_entries_) forget_oldest();
        const auto it = map_.try_emplace(std::string(key)).first;
        it->second.until = detail::later(now, ttl);
        try {
            it->second.place = order_.insert(order_.end(), &*it);
        } catch (...) {
            map_.erase(it);
            throw;
        }
        return true;
    }

    Step<bool> get(std::string_view key) override {
        const std::lock_guard lock(mutex_);
        const auto it = map_.find(key);
        return it != map_.end() && it->second.until > Clock::now();
    }

    Step<bool> forget(std::string_view key) override {
        const std::lock_guard lock(mutex_);
        const auto it = map_.find(key);
        if (it == map_.end()) return false;
        order_.erase(it->second.place);
        map_.erase(it);
        return true;
    }

    /// Keys that it remembers, also those whose time is over and that have not been cleared up.
    [[nodiscard]] size_t size() const {
        const std::lock_guard lock(mutex_);
        return map_.size();
    }

private:
    using Clock = std::chrono::steady_clock;
    struct Entry;
    using Item = std::pair<const std::string, Entry>;
    struct Entry {
        Clock::time_point until;
        std::list<Item*>::iterator place;
    };
    struct Hash {
        using is_transparent = void;
        size_t operator()(std::string_view s) const noexcept { return std::hash<std::string_view>{}(s); }
    };

    void forget_oldest() {
        const auto it = map_.find(order_.front()->first);
        order_.pop_front();
        map_.erase(it);
    }

    mutable std::mutex mutex_;
    std::unordered_map<std::string, Entry, Hash, std::equal_to<>> map_;
    std::list<Item*> order_; ///< In the order in which they were added.
    size_t max_entries_;
};

/**
 * @brief Idempotency filter that discards duplicate items.
 *
 * Reads the `IdempotencyKey` from `env.ctx` and looks it up in the store.
 * - First-seen key: wraps the item in `optional<T>` and returns it.
 * - Duplicate key: returns `std::nullopt` to skip further processing.
 * - No key present: passes the item through without performing an idempotency check.
 *
 * The key is stored before the work is done, so each item is worked on once at most. If the work fails and shall be tried
 * again, call `forget(env)`.
 *
 * @tparam T Type of item to process.
 */
template <typename T>
class IdempotencyFilter {
public:
    /**
     * @brief Creates an IdempotencyFilter.
     *
     * @param store Idempotency key store. Must not be nullptr.
     * @param ttl   Key validity period (default: 24 hours).
     */
    explicit IdempotencyFilter(
        std::shared_ptr<IIdempotencyStore> store,
        std::chrono::seconds ttl = std::chrono::hours{24}
    )
        : store_(std::move(store)), ttl_(ttl) {}

    /**
     * @brief Checks the idempotency of an item and skips it if it is a duplicate.
     *
     * Reads the `IdempotencyKey` from `env.ctx` and queries the store.
     * - If no `IdempotencyKey` slot is present, skips the check and returns the item as-is.
     * - If the key is seen for the first time, registers it in the store and returns the item.
     * - If the key already exists (duplicate), returns `std::nullopt`.
     *
     * @param item Item to process.
     * @param env  Execution environment (`IdempotencyKey` is read from `env.ctx`). Must stay until this has ended.
     * @returns `Result<optional<T>>` containing the item if not a duplicate,
     *          or `Result<optional<T>>` containing `nullopt` if it is a duplicate.
     */
    StageStep<std::optional<T>> process(T item, const ActionEnv &env) {
        const auto* key_slot = env.ctx.get_ptr<IdempotencyKey>();

        // If no IdempotencyKey slot is present, skip the idempotency check.
        if (!key_slot || key_slot->value.empty()) {
            return Result<std::optional<T>>(std::move(item));
        }
        Step<bool> is_new = store_->set_if_absent(key_slot->value, ttl_);
        if (!is_new.await_ready()) return wait(store_, std::move(is_new), std::move(item));
        return Result<std::optional<T>>(is_new.await_resume() ? std::optional<T>(std::move(item)) : std::nullopt);
    }

    /// The work for this item has failed: the next with its key is not a duplicate. See IIdempotencyStore::forget().
    Step<bool> forget(const ActionEnv &env) {
        const auto *key = env.ctx.get_ptr<IdempotencyKey>();
        if (key == nullptr || key->value.empty()) return false;
        return store_->forget(key->value);
    }

private:
    /// The store has to live until it has answered.
    static Task<Result<std::optional<T>>> wait(std::shared_ptr<IIdempotencyStore> /*store*/, Step<bool> is_new, T item) {
        const bool first = co_await is_new;
        co_return first ? std::optional<T>(std::move(item)) : std::nullopt;
    }

    /** @brief Idempotency key store. */
    std::shared_ptr<IIdempotencyStore> store_;

    /** @brief Key validity period. */
    std::chrono::seconds ttl_;
};

} // namespace qbuem

/** @} */
