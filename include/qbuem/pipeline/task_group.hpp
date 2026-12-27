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
  TaskGroup() : state_(std::allocate_shared<State>(detail::RecyclingAllocator<State>())) {}

  /// `T` is `void`, or the type that join_all() collects. The task begins at once, in this thread,
  /// and costs no allocation beyond its own, once some have ended here. If there is no memory it has not begun, the group
  /// has failed with `not_enough_memory`, and this throws std::bad_alloc.
  template <typename T>
  void spawn(Task<Result<T>> task) {
    spawn(Step<Result<T>>(std::move(task)));
  }
  /// The same for a Step.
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
    if (task.await_ready()) { // it is only a value
      ended(task, *state_, place);
      state_->running.leave();
      return;
    }
    try {
      // First all the memory, then the task: one that has begun may have others that refer to it, and must not be destroyed.
      Task<void> all = run(std::move(task), state_, place);
      const auto h = all.handle;
      all.detach();
      h.resume();
    } catch (...) {
      state_->cancel(std::make_error_code(std::errc::not_enough_memory));
      state_->running.leave();
      throw;
    }
  }

  /// `co_await` it: waits until all have ended, and gives the first error, if there was one. Needs no memory: what the
  /// tasks refer to can be gone afterwards in any case.
  [[nodiscard]] auto join() noexcept {
    return Joining<void>(state_);
  }

  /// `co_await` it: the same without the result. Needs no memory, so it cannot fail.
  [[nodiscard]] auto wait() noexcept { return state_->running.idle(); }

  /// join(), and the values in the order of spawn(). All tasks that have one must have type `T`.
  /// If there is no memory for the values it throws, but not before all have ended.
  template <typename T>
  [[nodiscard]] auto join_all() noexcept {
    return Joining<std::vector<T>>(state_);
  }

  /// Ask all tasks to stop.
  void cancel() { state_->cancel({}); }
  /// Asked to stop by cancel(), and when a task fails.
  [[nodiscard]] std::stop_token stop_token() const { return state_->stop_token(); }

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
    ValuesOf() : Values(typeid(T)) { all.reserve(8); }
    std::vector<std::optional<T>> all; ///< In the order of spawn().
  };
  struct State {
    detail::WorkerCount running;
    std::mutex mu;
    std::stop_source stop{std::nostopstate}; ///< Made when somebody asks for a token.
    bool is_cancelled = false;
    std::error_code error;
    std::unique_ptr<Values> values; ///< Of the type of the first task that has one.
    size_t places = 0;
    bool is_mixed = false; ///< There were other types as well: only join() is possible.

    Result<void> result() {
      const std::lock_guard lock(mu);
      if (error) return unexpected(error);
      return {};
    }
    void cancel(std::error_code reason) {
      std::stop_source to_stop(std::nostopstate);
      {
        const std::lock_guard lock(mu);
        if (!error) error = reason;
        is_cancelled = true;
        to_stop = stop;
      }
      to_stop.request_stop(); // calls others, so without the lock
    }
    std::stop_token stop_token() {
      const std::lock_guard lock(mu);
      if (!stop.stop_possible()) {
        stop = std::stop_source();
        if (is_cancelled) stop.request_stop();
      }
      return stop.get_token();
    }
  };

  /// Keep what a task has given.
  template <typename T>
  static void ended(Step<Result<T>> &task, State &st, [[maybe_unused]] size_t place) {
    try {
      Result<T> r = task.await_resume();
      if (!r) {
        st.cancel(r.error());
      } else if constexpr (!std::is_void_v<T>) {
        const std::lock_guard lock(st.mu);
        if (!st.is_mixed) static_cast<ValuesOf<T> &>(*st.values).all[place].emplace(std::move(*r));
      }
    } catch (...) {
      st.cancel(detail::error_of(std::current_exception()));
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
    co_await Ended<T>{task}; // begins it
    ended(task, *st, place);
    st->running.leave();
  }

  struct Holds { // a base, so that it is there longer than the one that waits
    std::shared_ptr<State> state;
  };
  template <typename T>
  class [[nodiscard]] Joining : Holds, public decltype(std::declval<detail::WorkerCount &>().idle()) {
    using Idle = decltype(std::declval<detail::WorkerCount &>().idle());

  public:
    explicit Joining(const std::shared_ptr<TaskGroup::State> &st) noexcept : Holds{st}, Idle(st->running) {}
    Result<T> await_resume() const { return give(*this->state); } // NOLINT(modernize-use-nodiscard): it may be only waited for
    /// For what takes a Step or a Task. This one needs memory.
    operator Step<Result<T>>() && { return later(this->state); } // NOLINT(google-explicit-constructor)

  private:
    static Result<T> give(TaskGroup::State &st) {
      if constexpr (std::is_void_v<T>) return st.result();
      else return values_of<typename T::value_type>(st);
    }
    static Task<Result<T>> later(std::shared_ptr<TaskGroup::State> st) {
      co_await st->running.idle();
      co_return give(*st);
    }
  };

  template <typename T>
  static Result<std::vector<T>> values_of(State &st) {
    const std::lock_guard lock(st.mu);
    if (st.error) return unexpected(st.error);
    std::vector<T> values;
    if (!st.values) return values;
    if (st.is_mixed || st.values->type != typeid(T)) throw std::bad_any_cast();
    auto &all = static_cast<ValuesOf<T> &>(*st.values).all;
    values.reserve(all.size());
    for (auto &v : all) values.push_back(std::move(*v));
    st.values.reset();
    st.places = 0;
    return values;
  }

  std::shared_ptr<State> state_;
};

} // namespace qbuem

/** @} */
