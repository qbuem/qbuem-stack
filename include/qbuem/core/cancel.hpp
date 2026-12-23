#pragma once

/**
 * @file qbuem/core/cancel.hpp
 * @brief Give up waiting for a task: after a time, or when somebody says so.
 * @ingroup qbuem_task
 *
 * @code
 * auto n = co_await with_timeout(stream.read(buf), 500ms);        // Result<size_t>: timed_out
 * auto r = co_await with_stop(client.fetch(url), stop_token);   // ... operation_canceled
 * auto s = co_await with_timeout(with_stop(work(), token), 1s);
 * @endcode
 *
 * The task is destroyed where it waits, like by an exception: its local variables go away, with
 * what they own. Nothing else happens to an operation that has begun; a query that was sent to a
 * database is not taken back by it.
 *
 * All awaiters of this library allow that. One of your own has to, too: when it is destroyed
 * while the coroutine is suspended it must see to it that nobody resumes it.
 */

#include <qbuem/common.hpp>
#include <qbuem/core/reactor.hpp>
#include <qbuem/core/task.hpp>

#include <chrono>
#include <coroutine>
#include <memory>
#include <optional>
#include <stop_token>
#include <system_error>
#include <type_traits>
#include <utility>

namespace qbuem {

namespace detail {

template <typename T>
struct OrError {
  using Type = Result<T>;
};
template <typename T>
struct OrError<Result<T>> {
  using Type = Result<T>;
};

/// Awaits a task and gives what it gives, or an error if it was given up.
template <typename T>
class [[nodiscard]] GivingUp {
public:
  using Value = typename OrError<T>::Type;

  GivingUp(Task<T> task, std::chrono::nanoseconds limit, std::stop_token stop)
      : task_(std::move(task)), limit_(limit), stop_(std::move(stop)) {}
  GivingUp(GivingUp &&) = default; // before it is awaited
  GivingUp &operator=(GivingUp &&) = delete;
  GivingUp(const GivingUp &) = delete;
  GivingUp &operator=(const GivingUp &) = delete;
  ~GivingUp() { disarm(); }

  bool await_ready() {
    if (task_.await_ready()) return true;
    if (stop_.stop_requested()) error_ = std::errc::operation_canceled;
    else if (limit_ <= std::chrono::nanoseconds(0)) error_ = std::errc::timed_out;
    if (error_) drop_task();
    return error_.has_value();
  }
  auto await_suspend(std::coroutine_handle<> h) {
    reactor_ = Reactor::current();
    if (reactor_ != nullptr) {
      waiter_ = h;
      if (limit_ != std::chrono::nanoseconds::max()) {
        if (auto t = reactor_->register_timer(limit_, [this](int) {
              timer_ = -1;
              give_up(std::errc::timed_out);
            }))
          timer_ = *t;
      }
      if (stop_.stop_possible()) {
        self_ = std::make_shared<GivingUp *>(this);
        on_stop_ = std::make_unique<std::stop_callback<OnStop>>(stop_, OnStop{reactor_->link(), self_});
      }
    }
    return task_.await_suspend(h);
  }
  Value await_resume() {
    disarm();
    if (error_) return std::unexpected(std::make_error_code(*error_));
    if constexpr (std::is_void_v<T>) {
      task_.await_resume();
      return {};
    } else {
      return task_.await_resume();
    }
  }

  operator Task<Value>() && { // NOLINT(google-explicit-constructor)
    return [](GivingUp g) -> Task<Value> { co_return co_await g; }(std::move(*this));
  }

private:
  struct OnStop { // in any thread
    std::shared_ptr<Reactor::Link> reactor;
    std::shared_ptr<GivingUp *> self;
    void operator()() const {
      (void)reactor->post([s = self] {
        if (*s != nullptr) (*s)->give_up(std::errc::operation_canceled);
      });
    }
  };

  void drop_task() { const Task<T> gone = std::move(task_); }
  void give_up(std::errc why) {
    disarm();
    error_ = why;
    drop_task();
    waiter_.resume(); // last
  }
  void disarm() noexcept {
    if (timer_ >= 0) (void)reactor_->unregister_timer(std::exchange(timer_, -1));
    if (on_stop_) {
      on_stop_.reset(); // waits for one that is running
      *self_ = nullptr;
    }
  }

  Task<T> task_;
  std::chrono::nanoseconds limit_;
  std::stop_token stop_;
  Reactor *reactor_ = nullptr;
  std::coroutine_handle<> waiter_;
  int timer_ = -1;
  std::optional<std::errc> error_;
  std::shared_ptr<GivingUp *> self_;
  std::unique_ptr<std::stop_callback<OnStop>> on_stop_;
};

template <typename T>
struct IsTask : std::false_type {};
template <typename T>
struct IsTask<Task<T>> : std::true_type {};

/// A task from a task, or from an awaiter: then it is awaited in one.
template <typename A>
auto to_task(A awaitable) {
  if constexpr (IsTask<A>::value) {
    return awaitable;
  } else if constexpr (requires { requires std::is_convertible_v<A, Task<typename A::value_type>>; }) {
    return Task<typename A::value_type>(std::move(awaitable)); // a Step
  } else {
    using Value = std::decay_t<decltype(awaitable.await_resume())>;
    return [](A a) -> Task<Value> { co_return co_await a; }(std::move(awaitable));
  }
}
/// The longest there is instead of an overflow.
template <typename Rep, typename Period>
std::chrono::nanoseconds in_nanoseconds(std::chrono::duration<Rep, Period> d) noexcept {
  using Ns = std::chrono::nanoseconds;
  const std::chrono::duration<double> s(d);
  if (s >= std::chrono::duration<double>(Ns::max())) return Ns::max();
  if (s <= std::chrono::duration<double>(Ns::min())) return Ns::min();
  return std::chrono::duration_cast<Ns>(d);
}
template <typename T>
auto give_up(Task<T> task, std::chrono::nanoseconds limit, std::stop_token stop) {
  return GivingUp<T>(std::move(task), limit, std::move(stop));
}

} // namespace detail

/**
 * @brief Await `task`, but not longer than `limit`: then it is destroyed and the result is
 *        `errc::timed_out`.
 *
 * Gives `Result<T>` for a `Task<T>`, and also for a `Task<Result<T>>`. What is not a task gets
 * wrapped in one. Needs a reactor in this thread; without one it waits as long as it takes. The
 * task has to stay on this thread.
 */
template <typename A, typename Rep, typename Period>
[[nodiscard]] auto with_timeout(A task, std::chrono::duration<Rep, Period> limit) {
  return detail::give_up(detail::to_task(std::move(task)), detail::in_nanoseconds(limit), {});
}

/** @brief Await `task` until `stop` is requested, from any thread: `errc::operation_canceled`. */
template <typename A>
[[nodiscard]] auto with_stop(A task, std::stop_token stop) {
  return detail::give_up(detail::to_task(std::move(task)), std::chrono::nanoseconds::max(), std::move(stop));
}

} // namespace qbuem
