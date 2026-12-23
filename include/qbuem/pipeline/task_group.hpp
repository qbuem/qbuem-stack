#pragma once

/**
 * @file qbuem/pipeline/task_group.hpp
 * @brief Several tasks at the same time, and one wait for all of them.
 * @defgroup qbuem_task_group TaskGroup
 * @ingroup qbuem_pipeline
 *
 * @code
 * TaskGroup group;
 * for (int id : ids) group.spawn(load(id));       // Task<Result<User>>
 * auto users = co_await group.join_all<User>();   // in the order of spawn(), or the first error
 * @endcode
 *
 * The tasks run on the current reactor, one until it waits, then the next. The first error asks
 * the others to stop through stop_token(); they have to look at it themselves.
 * @{
 */

#include <qbuem/common.hpp>
#include <qbuem/core/reactor.hpp>
#include <qbuem/core/task.hpp>
#include <qbuem/pipeline/channel_wait.hpp>
#include <qbuem/pipeline/stage.hpp>
#include <qbuem/pipeline/stream.hpp>

#include <any>
#include <cstddef>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <utility>
#include <vector>

namespace qbuem {

/// If it is destroyed without join() the tasks go on by themselves.
class TaskGroup {
public:
  TaskGroup() : state_(std::make_shared<State>()) {}

  /// `T` is `void`, or the type that join_all() collects.
  template <typename T>
  void spawn(Task<Result<T>> task) {
    size_t place = 0;
    if constexpr (!std::is_void_v<T>) {
      const std::lock_guard lock(state_->mu);
      place = state_->results.size();
      state_->results.emplace_back();
    }
    state_->running.enter();
    detail::start_here(run(std::move(task), state_, place));
  }

  /// Wait until all have ended. The first error, if there was one.
  Task<Result<void>> join() { return join(state_); }

  /// join(), and the values in the order of spawn(). All tasks that have one must have type `T`.
  template <typename T>
  Task<Result<std::vector<T>>> join_all() {
    return collect<T>(state_);
  }

  /// Ask all tasks to stop.
  void cancel() { state_->stop.request_stop(); }
  [[nodiscard]] std::stop_token stop_token() const noexcept { return state_->stop.get_token(); }

private:
  struct State {
    detail::WorkerCount running;
    std::stop_source stop;
    std::mutex mu;
    std::error_code error;
    std::vector<std::any> results; ///< `std::shared_ptr<T>`, so that a `T` need not be copied.

    void failed(std::error_code e) {
      {
        const std::lock_guard lock(mu);
        if (!error) error = e;
      }
      stop.request_stop();
    }
  };

  template <typename T>
  static Task<void> run(Task<Result<T>> task, std::shared_ptr<State> st, size_t place) {
    try {
      Result<T> r = co_await task;
      if (!r) {
        st->failed(r.error());
      } else if constexpr (!std::is_void_v<T>) {
        auto value = std::make_shared<T>(std::move(*r));
        const std::lock_guard lock(st->mu);
        st->results[place] = std::move(value);
      }
    } catch (...) {
      st->failed(detail::error_of(std::current_exception()));
    }
    st->running.leave();
  }

  static Task<Result<void>> join(std::shared_ptr<State> st) {
    co_await st->running.idle();
    const std::lock_guard lock(st->mu);
    if (st->error) co_return unexpected(st->error);
    co_return Result<void>{};
  }

  template <typename T>
  static Task<Result<std::vector<T>>> collect(std::shared_ptr<State> st) {
    if (auto r = co_await join(st); !r) co_return unexpected(r.error());
    std::vector<T> values;
    const std::lock_guard lock(st->mu);
    values.reserve(st->results.size());
    for (auto &r : st->results) values.push_back(std::move(*std::any_cast<std::shared_ptr<T> &>(r)));
    st->results.clear();
    co_return values;
  }

  std::shared_ptr<State> state_;
};

} // namespace qbuem

/** @} */
