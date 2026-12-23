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
#include <coroutine>
#include <cstddef>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <typeinfo>
#include <utility>
#include <vector>

namespace qbuem {

/// If it is destroyed without join() the tasks go on by themselves.
class TaskGroup {
public:
  TaskGroup() : state_(std::make_shared<State>()) {}

  /// `T` is `void`, or the type that join_all() collects. The task begins at once, in this thread,
  /// and costs no memory beyond its own if it ends without having to wait.
  template <typename T>
  void spawn(Task<Result<T>> task) {
    spawn(Step<Result<T>>(std::move(task)));
  }
  template <typename T>
  void spawn(Step<Result<T>> task) {
    size_t place = 0;
    if constexpr (!std::is_void_v<T>) {
      const std::lock_guard lock(state_->mu);
      place = state_->places++;
      if (!state_->values) state_->values = std::make_unique<ValuesOf<T>>();
      if (state_->values->type != typeid(T)) state_->is_mixed = true;
      else if (!state_->is_mixed) static_cast<ValuesOf<T> &>(*state_->values).all.resize(place + 1);
    }
    state_->running.enter();
    if (task.start()) {
      ended(task, *state_, place);
      state_->running.leave();
    } else {
      detail::start_here(run(std::move(task), state_, place));
    }
  }

  /// Wait until all have ended. The first error, if there was one.
  Step<Result<void>> join() {
    if (state_->running.size() == 0) return state_->result();
    return join(state_);
  }

  /// join(), and the values in the order of spawn(). All tasks that have one must have type `T`.
  template <typename T>
  Task<Result<std::vector<T>>> join_all() {
    return collect<T>(state_);
  }

  /// Ask all tasks to stop.
  void cancel() { state_->stop.request_stop(); }
  [[nodiscard]] std::stop_token stop_token() const noexcept { return state_->stop.get_token(); }

private:
  struct Values {
    explicit Values(const std::type_info &t) : type(t) {}
    Values(const Values &) = delete;
    Values &operator=(const Values &) = delete;
    virtual ~Values() = default;
    const std::type_info &type;
  };
  template <typename T>
  struct ValuesOf final : Values {
    ValuesOf() : Values(typeid(T)) {}
    std::vector<std::optional<T>> all; ///< In the order of spawn().
  };
  struct State {
    detail::WorkerCount running;
    std::stop_source stop;
    std::mutex mu;
    std::error_code error;
    std::unique_ptr<Values> values; ///< Of the type of the first task that has one.
    size_t places = 0;
    bool is_mixed = false; ///< There were other types as well: only join() is possible.

    Result<void> result() {
      const std::lock_guard lock(mu);
      if (error) return unexpected(error);
      return {};
    }
    void failed(std::error_code e) {
      {
        const std::lock_guard lock(mu);
        if (!error) error = e;
      }
      stop.request_stop();
    }
  };

  /// Keep what a task has given.
  template <typename T>
  static void ended(Step<Result<T>> &task, State &st, [[maybe_unused]] size_t place) {
    try {
      Result<T> r = task.await_resume();
      if (!r) {
        st.failed(r.error());
      } else if constexpr (!std::is_void_v<T>) {
        const std::lock_guard lock(st.mu);
        if (!st.is_mixed) static_cast<ValuesOf<T> &>(*st.values).all[place].emplace(std::move(*r));
      }
    } catch (...) {
      st.failed(detail::error_of(std::current_exception()));
    }
  }
  /// Waits for a task, and leaves the result in it.
  template <typename T>
  struct Ended {
    Step<Result<T>> &task;
    [[nodiscard]] bool await_ready() const noexcept { return task.await_ready(); }
    auto await_suspend(std::coroutine_handle<> h) const noexcept { return task.await_suspend(h); }
    void await_resume() const noexcept {}
  };
  template <typename T>
  static Task<void> run(Step<Result<T>> task, std::shared_ptr<State> st, size_t place) {
    co_await Ended<T>{task};
    ended(task, *st, place);
    st->running.leave();
  }

  static Task<Result<void>> join(std::shared_ptr<State> st) {
    co_await st->running.idle();
    co_return st->result();
  }

  template <typename T>
  static Task<Result<std::vector<T>>> collect(std::shared_ptr<State> st) {
    co_await st->running.idle();
    if (auto r = st->result(); !r) co_return unexpected(r.error());
    std::vector<T> values;
    const std::lock_guard lock(st->mu);
    if (!st->values) co_return values;
    if (st->is_mixed || st->values->type != typeid(T)) throw std::bad_any_cast();
    auto &all = static_cast<ValuesOf<T> &>(*st->values).all;
    values.reserve(all.size());
    for (auto &v : all) values.push_back(std::move(*v));
    st->values.reset();
    st->places = 0;
    co_return values;
  }

  std::shared_ptr<State> state_;
};

} // namespace qbuem

/** @} */
