#pragma once

/**
 * @file qbuem/pipeline/join.hpp
 * @brief Bring together what belongs together: the parts of an item from several branches, or something fast and something slow.
 * @ingroup qbuem_pipeline
 *
 * | | waits | for |
 * |-|-------|-----|
 * | Gather | until all branches have done their part of an item | results that must belong to exactly this item |
 * | Beside | never | a slow function, whose latest result is good enough: a neural network beside live pictures |
 *
 * Both are functions of a stage, for one worker.
 */

#include <qbuem/core/task.hpp>
#include <qbuem/pipeline/stage.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <type_traits>
#include <utility>
#include <vector>

namespace qbuem {

/// Settings of a Gather.
struct GatherOptions {
  std::size_t most_open = 32;   ///< Items that wait for parts. When there is one more the oldest is given up.
  bool give_incomplete = false; ///< Pass on what is given up, as far as it is, instead of dropping it.
};

/**
 * @brief Makes one item of the parts that several branches have made of it.
 *
 * @code
 * auto gather = make_gather<Scene>(2, [](const Scene &s) { return s.number; },              // the same for all parts of an item
 *                                  [](Scene &all, Scene &&part) { all.take(std::move(part)); });
 * PipelineGraph<Scene> g;
 * g.node("split", split).node("look", look, 4).node("listen", listen)
 *     .node("gather", std::ref(gather))                                                      // with one worker
 *     .edge("split", "look").edge("split", "listen").edge("look", "gather").edge("listen", "gather")
 * @endcode
 *
 * The branches may be of different speed, and out of order. A part that never comes, because its branch has failed, costs a
 * place until `most_open` younger ones wait. So that must be more than a fast branch can be ahead of a slow one, which
 * is what their channels hold. Parts that come after their item has been given up are dropped.
 */
template <typename T, typename KeyFn, typename MergeFn>
class Gather {
  using Key = std::remove_cvref_t<std::invoke_result_t<KeyFn &, const T &>>;

public:
  /// @param parts How many belong to an item.
  Gather(std::size_t parts, KeyFn key, MergeFn merge, GatherOptions options = {})
      : parts_(std::max<std::size_t>(parts, 1)), key_(std::move(key)), merge_(std::move(merge)), options_(options) {
    options_.most_open = std::max<std::size_t>(options_.most_open, 1);
    open_.reserve(options_.most_open + 1); // no more memory from here on: a part that cannot be kept would be lost
    given_up_.reserve(options_.most_open + 1);
  }

  /// One part. Gives the item with its last part, and otherwise says that there is no result.
  Result<T> operator()(T part) {
    if (parts_ == 1) return part;
    Key key = key_(std::as_const(part));
    const auto it = std::ranges::find(open_, key, &Open::key);
    if (it != open_.end()) {
      merge_(it->all, std::move(part));
      if (++it->count < parts_) return no_result();
      T all = std::move(it->all);
      open_.erase(it);
      return all;
    }
    if (std::ranges::find(given_up_, key) != given_up_.end()) {
      late_.fetch_add(1, std::memory_order_relaxed);
      return no_result();
    }
    open_.push_back({std::move(key), std::move(part), 1});
    if (open_.size() <= options_.most_open) return no_result();
    T oldest = std::move(open_.front().all);
    given_up_.push_back(std::move(open_.front().key));
    if (given_up_.size() > options_.most_open) given_up_.erase(given_up_.begin());
    open_.erase(open_.begin());
    incomplete_.fetch_add(1, std::memory_order_relaxed);
    if (options_.give_incomplete) return oldest;
    return no_result();
  }

  /// Items that were given up. From any thread, as the next.
  [[nodiscard]] uint64_t incomplete() const noexcept { return incomplete_.load(std::memory_order_relaxed); }
  /// Parts that came after that.
  [[nodiscard]] uint64_t late() const noexcept { return late_.load(std::memory_order_relaxed); }

private:
  struct Open {
    Key key;
    T all;
    std::size_t count;
  };
  std::size_t parts_;
  KeyFn key_;
  MergeFn merge_;
  GatherOptions options_;
  std::vector<Open> open_; ///< The oldest first. Few, so that looking through them is the fastest.
  std::vector<Key> given_up_;
  std::atomic<uint64_t> incomplete_{0};
  std::atomic<uint64_t> late_{0};
};
/// A Gather whose types are worked out.
template <typename T, typename KeyFn, typename MergeFn>
[[nodiscard]] Gather<T, KeyFn, MergeFn> make_gather(std::size_t parts, KeyFn key, MergeFn merge, GatherOptions options = {}) {
  return Gather<T, KeyFn, MergeFn>(parts, std::move(key), std::move(merge), options);
}

/**
 * @brief Lets a slow function work on the newest item beside the pipeline, which never waits for it.
 *
 * @code
 * Beside<Frame, Boxes> look([&](Frame f) -> Task<Result<Boxes>> { ... co_await engine ... });
 *
 *   .add([&](Frame f) {
 *     look.offer(f);                                       // taken if the function is not busy, otherwise not
 *     if (const auto seen = look.latest()) draw(f, seen->value);
 *     return f;
 *   })
 * @endcode
 *
 * offer() is for one thread with a reactor, and the function runs there: let it wait for an engine or an OffloadPool, not
 * compute. The rest is for any thread. Destroy it in that thread, or when its reactor does not run any more; a function that
 * waits then is destroyed as well.
 */
template <typename In, typename R>
class Beside {
public:
  /// For the age of a result.
  using Clock = std::chrono::steady_clock;
  /// A result.
  struct Seen {
    /// What the function has given.
    R value;
    Clock::time_point offered; ///< When the item was there of which this is the result.
    uint64_t number = 0;       ///< Counts the results, from 1.
  };
  /// How often what has happened.
  struct Numbers {
    /// The function has given a result.
    uint64_t done = 0;
    uint64_t skipped = 0; ///< Offered while the function was busy.
    uint64_t failed = 0; ///< The function has given an error, or thrown.
  };
  /// The slow work.
  using Fn = std::function<Task<Result<R>>(In)>;

  /// @param fn See above.
  explicit Beside(Fn fn) : fn_(std::move(fn)) {}
  Beside(const Beside &) = delete;
  Beside &operator=(const Beside &) = delete;
  ~Beside() = default;

  /// @returns false if the function is still busy with an earlier one.
  bool offer(const In &item) {
    if (busy_) {
      skipped_.fetch_add(1, std::memory_order_relaxed);
      return false;
    }
    work_.emplace(work(item)); // may throw
    busy_ = true;
    work_->resume();
    return true;
  }
  /// Is the function at work? For the thread that offers.
  [[nodiscard]] bool busy() const noexcept { return busy_; }

  /// Null before the first. After a failure the one before it stays.
  [[nodiscard]] std::shared_ptr<const Seen> latest() const {
    const std::scoped_lock lock(mutex_);
    return latest_;
  }
  /// The same, but only if the item was offered not longer ago than that.
  [[nodiscard]] std::shared_ptr<const Seen> latest(std::chrono::nanoseconds not_older) const {
    auto l = latest();
    if (l && Clock::now() - l->offered > not_older) l.reset();
    return l;
  }
  /// Forget it, for example when the picture has changed completely.
  void forget() {
    const std::scoped_lock lock(mutex_);
    latest_.reset();
  }
  /// The numbers so far.
  [[nodiscard]] Numbers numbers() const noexcept {
    return {.done = done_.load(std::memory_order_relaxed), .skipped = skipped_.load(std::memory_order_relaxed), .failed = failed_.load(std::memory_order_relaxed)};
  }

private:
  Task<void> work(In item) {
    const auto offered = Clock::now();
    try {
      Result<R> r = co_await fn_(std::move(item));
      if (r) {
        const uint64_t number = done_.fetch_add(1, std::memory_order_relaxed) + 1;
        auto seen = std::make_shared<const Seen>(Seen{std::move(*r), offered, number});
        const std::scoped_lock lock(mutex_);
        latest_.swap(seen);
      } else if (!is_no_result(r.error())) {
        failed_.fetch_add(1, std::memory_order_relaxed);
      }
    } catch (...) {
      failed_.fetch_add(1, std::memory_order_relaxed);
    }
    busy_ = false;
  }

  Fn fn_;
  mutable std::mutex mutex_;
  std::shared_ptr<const Seen> latest_;
  std::atomic<uint64_t> done_{0};
  std::atomic<uint64_t> skipped_{0};
  std::atomic<uint64_t> failed_{0};
  std::atomic<bool> busy_{false};
  std::optional<Task<void>> work_; ///< Last: goes first.
};

} // namespace qbuem
