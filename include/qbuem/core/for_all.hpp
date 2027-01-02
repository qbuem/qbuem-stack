#pragma once

/**
 * @file qbuem/core/for_all.hpp
 * @brief The same for many items, one after the other or several at once: `for_all()`, `try_all()`.
 * @defgroup qbuem_for_all The same for many items
 * @ingroup qbuem_core
 *
 * @code
 * Task<Result<User>> load(int id);
 *
 * auto one_by_one = co_await for_all(ids, load);                  // Result<std::vector<User>>
 * auto four       = co_await for_all(ids, load, {.at_once = 4});  // the same, but four at the same time
 * auto each       = co_await try_all(ids, load, {.at_once = 4});  // std::vector<Result<User>>: some may fail
 * @endcode
 *
 * The results have the order of the items, whatever `at_once` is. As soon as one has ended the next one begins.
 *
 * **When it helps.** All of them run in this thread, one until it waits, then the next. So it helps if they wait: for a database, another
 * service, a disk. It does not make computations faster, that is what `Team` is for. And whoever is asked has to bear it: a database
 * with 10 connections, or a GPU that does one thing after the other, is not faster with 100 questions.
 *
 * **How long things live.** The items, `f` and what it has captured are kept until the end. All that has begun has ended when this ends,
 * so `f` may refer to variables of the coroutine that waits for it. If that is destroyed, as by with_timeout(), what is under way is
 * destroyed with it, each where it waits.
 * @{
 */

#include <qbuem/common.hpp>
#include <qbuem/core/task.hpp>

#include <algorithm>
#include <atomic>
#include <concepts>
#include <cstddef>
#include <functional>
#include <iterator>
#include <mutex>
#include <optional>
#include <ranges>
#include <stop_token>
#include <system_error>
#include <type_traits>
#include <utility>
#include <vector>

namespace qbuem {

/// See for_all().
struct ForAllOptions {
  size_t at_once = 1;     ///< So many at the same time, at most. 1: one after the other. 0 counts as 1.
  std::stop_token stop{}; ///< No more are begun, and the others are asked to stop if `f` takes a token.
};

namespace detail {

template <typename T>
inline constexpr bool is_result = false;
template <typename T>
inline constexpr bool is_result<Result<T>> = true;

/// Items, function and results of one for_all() or try_all().
template <typename R, typename F, bool kEndsWithError>
class Many {
  /// Nobody else has the items: each can be moved to `f`.
  static constexpr bool kOwns = !std::ranges::view<R> && !std::ranges::borrowed_range<R>;
  using Ref = std::ranges::range_reference_t<R>;
  using Item = std::conditional_t<kOwns, std::ranges::range_rvalue_reference_t<R>, Ref>;
  static constexpr bool kTakesToken = std::invocable<F &, Item, std::stop_token>;

  static auto called() {
    if constexpr (kTakesToken) return std::type_identity<std::invoke_result_t<F &, Item, std::stop_token>>{};
    else return std::type_identity<std::invoke_result_t<F &, Item>>{};
  }
  using Called = typename decltype(called())::type;

public:
  /// What one gives.
  using One = std::remove_cvref_t<decltype(std::declval<Called &>().await_resume())>;
  static_assert(is_result<One>, "the function has to return a Task or Step with a Result");
  using Value = typename One::value_type;
  /// Results are kept, unless there is nothing but whether it went well.
  static constexpr bool kKeeps = !kEndsWithError || !std::is_void_v<Value>;

  Many(R items, F f, std::stop_token stop)
      : items_(std::move(items)), f_(std::move(f)), size_(static_cast<size_t>(std::ranges::size(items_))), stop_(std::move(stop)) {
    if constexpr (kKeeps) results_.resize(size_);
    if constexpr (kTakesToken) own_.emplace(stop_);
  }
  Many(const Many &) = delete;
  Many &operator=(const Many &) = delete;
  ~Many() = default;

  /// All, with so many at once.
  static Task<void> run(Many &many, size_t at_once) {
    const size_t n = std::clamp<size_t>(at_once, 1, std::max<size_t>(many.size_, 1));
    if (n == 1) {
      co_await work(many);
      co_return;
    }
    // First all the memory, then the work: nothing has begun if there is none. They belong to this coroutine and end with it.
    std::vector<Task<void>> workers;
    workers.reserve(n);
    for (size_t i = 0; i < n; ++i) workers.push_back(work(many));
    for (auto &w : workers) (void)w.start();
    for (auto &w : workers) co_await w;
  }

  /// The first error, or `operation_canceled` if some were not begun.
  [[nodiscard]] std::error_code error() const noexcept {
    if (error_) return error_;
    // All that were begun have ended by now.
    return next_.load(std::memory_order_relaxed) >= size_ ? std::error_code{} : std::make_error_code(std::errc::operation_canceled);
  }
  std::vector<std::optional<One>> &results() noexcept { return results_; }

private:
  /// Ask the others to stop, from outside or because one has failed.
  struct Own {
    explicit Own(const std::stop_token &outside) : passes_on(outside, Pass{&source}) {}
    Own(const Own &) = delete;
    Own &operator=(const Own &) = delete;
    ~Own() = default;
    struct Pass {
      std::stop_source *to;
      void operator()() const noexcept { to->request_stop(); }
    };
    std::stop_source source;
    std::stop_callback<Pass> passes_on;
  };

  static Task<void> work(Many &many) {
    for (;;) {
      if (many.is_over_.load(std::memory_order_relaxed) || many.stop_.stop_requested()) co_return;
      const size_t i = many.next_.fetch_add(1, std::memory_order_relaxed);
      if (i >= many.size_) co_return;
      std::error_code thrown;
      try {
        auto one = many.call(i);
        many.end(i, co_await std::move(one));
        continue;
      } catch (...) {
        thrown = error_of(std::current_exception());
      }
      many.end(i, One(std::unexpect, thrown));
    }
  }

  Called call(size_t i) {
    const auto at = std::ranges::begin(items_) + static_cast<std::ranges::range_difference_t<R>>(i);
    if constexpr (kTakesToken) return std::invoke(f_, static_cast<Item>(*at), own_->source.get_token());
    else return std::invoke(f_, static_cast<Item>(*at));
  }

  void end(size_t i, One one) {
    if constexpr (kEndsWithError)
      if (!one) {
        {
          const std::lock_guard lock(mutex_);
          if (!error_) error_ = one.error();
        }
        is_over_.store(true, std::memory_order_relaxed);
        if constexpr (kTakesToken) own_->source.request_stop();
        return;
      }
    if constexpr (kKeeps) results_[i].emplace(std::move(one));
  }

  R items_;
  F f_;
  size_t size_;
  std::stop_token stop_;
  std::optional<Own> own_; ///< Only if `f` takes a token.
  std::vector<std::optional<One>> results_;
  std::atomic<size_t> next_{0}; // what f waits for may go on in another thread
  std::atomic<bool> is_over_{false};
  std::mutex mutex_;
  std::error_code error_; ///< The first. With the mutex.
};

template <typename Many>
using AllOf = std::conditional_t<std::is_void_v<typename Many::Value>, Result<void>,
                                 Result<std::vector<std::conditional_t<std::is_void_v<typename Many::Value>, int, typename Many::Value>>>>;

} // namespace detail

/// What for_all() and try_all() take: a vector, an array, a span, `std::views::iota()`.
template <typename R>
concept ItemRange = std::ranges::random_access_range<R> && std::ranges::sized_range<R> && std::same_as<R, std::remove_cvref_t<R>>;

/**
 * @brief `f(item)` for all of them, which must all go well.
 *
 * After the first error none is begun any more. Those that are under way end first: then it is returned. An exception counts as an
 * error, as in a TaskGroup.
 *
 * @param items   Are kept here. A view, such as a `std::span`, refers to those of somebody else, which must stay until the end.
 * @param f       Gives a `Task` or `Step` with a `Result`. With a second parameter it gets a `std::stop_token`, which says that the result is
 *                not wanted any more.
 * @returns `Result<std::vector<T>>` in the order of the items, or `Result<void>` if there are no values. `operation_canceled` if
 *          `options.stop` came before all had begun.
 */
template <ItemRange R, typename F>
auto for_all(R items, F f, ForAllOptions options = {}) -> Task<detail::AllOf<detail::Many<R, F, true>>> {
  using Many = detail::Many<R, F, true>;
  Many many(std::move(items), std::move(f), std::move(options.stop));
  co_await Many::run(many, options.at_once);
  if (const auto e = many.error()) co_return unexpected(e);
  if constexpr (std::is_void_v<typename Many::Value>) {
    co_return Result<void>{};
  } else {
    std::vector<typename Many::Value> values;
    values.reserve(many.results().size());
    for (auto &r : many.results()) values.push_back(std::move(**r));
    co_return values;
  }
}

/**
 * @brief `f(item)` for all of them, of which some may fail. As for_all(), but an error stops nothing.
 * @returns `std::vector<Result<T>>` in the order of the items. `operation_canceled` for those that were not begun because of `options.stop`.
 */
template <ItemRange R, typename F>
auto try_all(R items, F f, ForAllOptions options = {}) -> Task<std::vector<typename detail::Many<R, F, false>::One>> {
  using Many = detail::Many<R, F, false>;
  Many many(std::move(items), std::move(f), std::move(options.stop));
  co_await Many::run(many, options.at_once);
  std::vector<typename Many::One> all;
  all.reserve(many.results().size());
  for (auto &r : many.results()) {
    if (r) all.push_back(std::move(*r));
    else all.emplace_back(std::unexpect, std::make_error_code(std::errc::operation_canceled));
  }
  co_return all;
}

} // namespace qbuem

/** @} */
