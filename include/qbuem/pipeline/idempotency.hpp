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
    virtual Task<bool> set_if_absent(std::string_view key, std::chrono::seconds ttl) = 0;

    /**
     * @brief The same, for stores that can answer at once. Others need not have it.
     * @returns Nothing if the answer takes time: then set_if_absent() is called.
     */
    virtual std::optional<bool> try_set_if_absent(std::string_view key, std::chrono::seconds ttl) {
        (void)key;
        (void)ttl;
        return std::nullopt;
    }

    /**
     * @brief Checks whether a key exists.
     *
     * Keys whose TTL has expired are treated as non-existent.
     *
     * @param key Idempotency key to look up.
     * @returns `true` = key exists and is valid, `false` = absent or expired.
     */
    virtual Task<bool> get(std::string_view key) = 0;
};

/**
 * @brief Remembers keys in this process.
 *
 * With `max_entries` keys the oldest is forgotten for every new one, even if its time is not
 * over: choose it larger than the number of keys that come within the time to live.
 */
class InMemoryIdempotencyStore : public IIdempotencyStore {
public:
    explicit InMemoryIdempotencyStore(size_t max_entries = size_t{1} << 20)
        : max_entries_(std::max<size_t>(max_entries, 1)) {}

    Task<bool> set_if_absent(std::string_view key, std::chrono::seconds ttl) override {
        co_return *try_set_if_absent(key, ttl);
    }

    std::optional<bool> try_set_if_absent(std::string_view key, std::chrono::seconds ttl) override {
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
        it->second.until = now + ttl;
        it->second.place = order_.insert(order_.end(), &*it);
        return true;
    }

    Task<bool> get(std::string_view key) override {
        const std::lock_guard lock(mutex_);
        const auto it = map_.find(key);
        co_return it != map_.end() && it->second.until > Clock::now();
    }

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
     * @param env  Execution environment (`IdempotencyKey` is read from `env.ctx`).
     * @returns `Result<optional<T>>` containing the item if not a duplicate,
     *          or `Result<optional<T>>` containing `nullopt` if it is a duplicate.
     */
    StageStep<std::optional<T>> process(T item, const ActionEnv &env) {
        const auto* key_slot = env.ctx.get_ptr<IdempotencyKey>();

        // If no IdempotencyKey slot is present, skip the idempotency check.
        if (!key_slot || key_slot->value.empty()) {
            return Result<std::optional<T>>(std::move(item));
        }
        if (const auto is_new = store_->try_set_if_absent(key_slot->value, ttl_)) {
            return Result<std::optional<T>>(*is_new ? std::optional<T>(std::move(item)) : std::nullopt);
        }
        return ask(store_, ttl_, std::move(item), key_slot->value);
    }

private:
    static Task<Result<std::optional<T>>> ask(std::shared_ptr<IIdempotencyStore> store, std::chrono::seconds ttl, T item,
                                              std::string key) {
        const bool is_new = co_await store->set_if_absent(key, ttl);
        co_return is_new ? std::optional<T>(std::move(item)) : std::nullopt;
    }

    /** @brief Idempotency key store. */
    std::shared_ptr<IIdempotencyStore> store_;

    /** @brief Key validity period. */
    std::chrono::seconds ttl_;
};

} // namespace qbuem

/** @} */
