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
 * auto i = co_await with_timeout(channel.recv(), 1s);             // Result<std::optional<T>>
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
#include <qbuem/core/ticks.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <coroutine>
#include <cstddef>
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
// Not [[nodiscard]], which with_timeout() and the like are: with it GCC 14 ends with an internal error if T is a std::string.
class GivingUp : private Reactor::Soon {
public:
  using Value = typename OrError<T>::Type;

  GivingUp(Step<T> task, std::chrono::nanoseconds limit, std::stop_token stop)
      : task_(std::move(task)), limit_(limit), stop_(std::move(stop)) {}
  /// Before it is awaited.
  GivingUp(GivingUp &&o) noexcept(std::is_nothrow_move_constructible_v<Step<T>>)
      : task_(std::move(o.task_)), limit_(o.limit_), stop_(std::move(o.stop_)) {}
  GivingUp &operator=(GivingUp &&) = delete;
  GivingUp(const GivingUp &) = delete;
  GivingUp &operator=(const GivingUp &) = delete;
  ~GivingUp() { disarm(); }

  /// Not longer than @p limit either.
  GivingUp within(std::chrono::nanoseconds limit) && {
    limit_ = std::min(limit_, limit);
    return std::move(*this);
  }

  bool await_ready() {
    if (task_->await_ready()) return true;
    if (stop_.stop_requested()) error_ = std::errc::operation_canceled;
    else if (limit_ <= std::chrono::nanoseconds(0)) error_ = std::errc::timed_out;
    if (error_) {
      drop_task();
      return true;
    }
    return task_->start(); // no timer for what does not wait
  }
  auto await_suspend(std::coroutine_handle<> h) {
    reactor_ = Reactor::current();
    if (reactor_ != nullptr) {
      waiter_ = h;
      this->run_ = [](Reactor::Soon *s) {
        auto *const me = static_cast<GivingUp *>(s);
        me->forget_stop(); // it may not have come back yet, and only then writes is_told_
        me->is_told_ = false;
        me->give_up(std::errc::operation_canceled);
      };
      if (limit_ != std::chrono::nanoseconds::max()) {
        if (auto t = reactor_->register_timer(limit_, [this](int) {
              timer_ = -1;
              give_up(std::errc::timed_out);
            })) {
          timer_ = *t;
        } else { // it might wait for ever: it gives up as soon as it is this one's turn, which needs no memory
          this->run_ = [](Reactor::Soon *s) {
            auto *const me = static_cast<GivingUp *>(s);
            me->is_told_ = false;
            me->give_up(std::errc::not_enough_memory);
          };
          is_told_ = true;
          reactor_->run_soon(this);
          return task_->await_suspend(h);
        }
      }
      if (stop_.stop_possible()) {
        on_stop_ = std::construct_at(reinterpret_cast<Callback *>(memory_.data()), stop_, OnStop{reactor_->link(), this});
      }
    }
    return task_->await_suspend(h);
  }
  Value await_resume() {
    disarm();
    if (error_) return std::unexpected(std::make_error_code(*error_));
    if constexpr (std::is_void_v<T>) {
      task_->await_resume();
      return {};
    } else {
      return task_->await_resume();
    }
  }

  operator Task<Value>() && { // NOLINT(google-explicit-constructor)
    return [](GivingUp g) -> Task<Value> { co_return co_await g; }(std::move(*this));
  }

private:
  struct OnStop { // in any thread
    std::shared_ptr<Reactor::Link> reactor;
    GivingUp *waiting; // disarm() waits for this call
    void operator()() const {
      waiting->is_told_ = reactor->run_soon(waiting);
    }
  };

  void drop_task() { task_.reset(); }
  void give_up(std::errc why) {
    disarm();
    error_ = why;
    drop_task();
    waiter_.resume(); // last
  }
  /// Waits for OnStop if it is running.
  void forget_stop() noexcept {
    if (on_stop_ != nullptr) std::destroy_at(std::exchange(on_stop_, nullptr));
  }
  void disarm() noexcept {
    if (timer_ >= 0) (void)reactor_->unregister_timer(std::exchange(timer_, -1));
    forget_stop();
    if (std::exchange(is_told_, false)) reactor_->cancel_soon(this);
  }

  std::optional<Step<T>> task_;
  std::chrono::nanoseconds limit_;
  std::stop_token stop_;
  Reactor *reactor_ = nullptr;
  std::coroutine_handle<> waiter_;
  int timer_ = -1;
  std::optional<std::errc> error_;
  bool is_told_ = false; ///< By OnStop, or without a timer: this is in the list of the reactor.
  using Callback = std::stop_callback<OnStop>;
  Callback *on_stop_ = nullptr;
  alignas(Callback) std::array<std::byte, sizeof(Callback)> memory_{}; ///< Of on_stop_. GCC warns of a std::optional.
};

template <typename T>
struct Awaited {};
template <typename T>
struct Awaited<Task<T>> {
  using Type = Step<T>;
};
template <typename T>
struct Awaited<Step<T>> {
  using Type = Step<T>;
};
template <typename T>
struct Awaited<GivingUp<T>> {
  using Type = Step<typename GivingUp<T>::Value>;
};

/// What can be awaited as a Step. An awaiter that has to wait does it in a coroutine.
template <typename A>
auto to_step(A &&from) { // not by value: those of the channels cannot be moved
  auto &awaitable = from;
  using Awaitable = std::remove_reference_t<A>;
  if constexpr (requires { typename Awaited<Awaitable>::Type; }) return typename Awaited<Awaitable>::Type(std::move(awaitable));
  else if constexpr (std::is_move_constructible_v<Awaitable>) return step_of(std::move(awaitable));
  else {
    using Value = std::remove_cvref_t<decltype(awaitable.await_resume())>;
    return Step<Value>(static_cast<Task<Value>>(std::move(awaitable)));
  }
}
template <typename T>
auto give_up(Step<T> task, std::chrono::nanoseconds limit, std::stop_token stop) {
  return GivingUp<T>(std::move(task), limit, std::move(stop));
}

} // namespace detail

/**
 * @brief Await `task`, but not longer than `limit`: then it is destroyed and the result is
 *        `errc::timed_out`.
 *
 * Gives `Result<T>` for a `Task<T>`, and also for a `Task<Result<T>>` and for a `Step` or an awaiter of either, such as
 * that of `channel.recv()`: an item that has been taken out of the channel is never lost by it. Needs
 * a reactor in this thread; without one it waits as long as it takes. The task has to stay on this thread.
 */
template <typename A, typename Rep, typename Period>
[[nodiscard]] auto with_timeout(A task, std::chrono::duration<Rep, Period> limit) {
  return detail::give_up(detail::to_step(task), detail::in_nanoseconds(limit), {});
}
/// The same for what has a limit or a stop token already: both hold.
template <typename T, typename Rep, typename Period>
[[nodiscard]] auto with_timeout(detail::GivingUp<T> task, std::chrono::duration<Rep, Period> limit) {
  return std::move(task).within(detail::in_nanoseconds(limit));
}

/** @brief Await `task` until `stop` is requested, from any thread: `errc::operation_canceled`. */
template <typename A>
[[nodiscard]] auto with_stop(A task, std::stop_token stop) {
  return detail::give_up(detail::to_step(task), std::chrono::nanoseconds::max(), std::move(stop));
}

} // namespace qbuem
