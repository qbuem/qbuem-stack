#pragma once

/**
 * @file qbuem/core/task.hpp
 * @brief Task<T>, the coroutine type of everything here.
 * @defgroup qbuem_task Task Coroutine
 * @ingroup qbuem_core
 * @{
 */

#include <atomic>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <new>
#include <optional>
#include <type_traits>
#include <utility>

namespace qbuem {

/**
 * @brief Global handler for unhandled coroutine exceptions.
 *
 * Default: nullptr (calls std::terminate()).
 * Set via `set_unhandled_exception_handler()` to invoke the handler instead
 * of terminating.
 *
 * ### Thread Safety
 * Set this once at application startup. Replacing the handler is not thread-safe.
 */
inline std::function<void(std::exception_ptr)> g_unhandled_exception_handler;

/**
 * @brief Set the global handler for unhandled coroutine exceptions.
 *
 * @param handler Function to receive the exception. Pass nullptr to revert
 *                to std::terminate() behavior.
 *
 * Example:
 * @code
 * qbuem::set_unhandled_exception_handler([](std::exception_ptr ep) {
 *   try { std::rethrow_exception(ep); }
 *   catch (const std::exception& e) {
 *     log_error("Unhandled coroutine exception: {}", e.what());
 *   }
 * });
 * @endcode
 */
inline void set_unhandled_exception_handler(
    std::function<void(std::exception_ptr)> handler) {
  g_unhandled_exception_handler = std::move(handler);
}

namespace detail {

/// An address that is different in every thread. Not inline: a coroutine may be in another thread
/// after a co_await, and the compiler must not use the address it had before.
[[gnu::noinline]] inline const void *this_thread() noexcept {
  static constinit thread_local char mark = 0;
  return &mark;
}

/// What the promises of all tasks have in common.
struct TaskPromise {
  std::coroutine_handle<> continuation;
  std::exception_ptr captured;    ///< For whoever awaits the task.
  const void *starter = nullptr;  ///< The thread in Task::await_suspend(), if that calls resume().
  enum class Meet : uint8_t { Nobody, First, Nested };
  std::atomic<Meet> meet{Meet::Nobody};
  bool started = false; ///< By resume() or an await: must not happen twice.
  bool detached = false;
  bool capture = false; ///< See Task::capture_exceptions().

  // Not left to the compiler: GCC would put frames on the stack that are used after it is gone.
  static void *operator new(std::size_t n) { return ::operator new(n); }
  static void operator delete(void *p) noexcept { ::operator delete(p); }

  std::suspend_always initial_suspend() noexcept { return {}; }

  struct Final {
    bool await_ready() noexcept { return false; }
    template <typename Promise>
    std::coroutine_handle<> await_suspend(std::coroutine_handle<Promise> h) noexcept {
      TaskPromise &p = h.promise();
      if (!p.continuation) {
        if (p.detached) h.destroy();
        return std::noop_coroutine();
      }
      if (p.starter == nullptr) return p.continuation;
      if (p.starter == this_thread()) {
        // Either it has never been away from the thread, which is still in await_suspend() ...
        if (p.meet.load(std::memory_order_relaxed) == Meet::Nobody) {
          p.meet.store(Meet::Nested, std::memory_order_relaxed);
          return std::noop_coroutine();
        }
        return p.continuation;
      }
      // ... or another thread may be there right now. Who comes second goes on.
      if (p.meet.exchange(Meet::First, std::memory_order_acq_rel) == Meet::Nobody) return std::noop_coroutine();
      return p.continuation;
    }
    void await_resume() noexcept {}
  };
  Final final_suspend() noexcept { return {}; }

  void unhandled_exception() {
    if (capture || continuation) captured = std::current_exception();
    else if (g_unhandled_exception_handler) g_unhandled_exception_handler(std::current_exception());
    else std::terminate();
  }
};

template <typename T>
struct TaskValue : TaskPromise {
  std::optional<T> value;
  void return_value(T v) { value.emplace(std::move(v)); }
};
template <>
struct TaskValue<void> : TaskPromise {
  void return_void() noexcept {}
};

} // namespace detail

/**
 * @brief A coroutine that gives a `T`. It starts when it is awaited, or with resume().
 *
 * The object owns the coroutine and destroys it, unless detach() was called: then the coroutine
 * destroys itself at its end.
 *
 * Any number of tasks that finish at once can be awaited in a loop, whatever the compiler and its
 * options: the stack does not grow.
 *
 * An exception goes to whoever awaits the task. Without anybody it goes to the handler of
 * set_unhandled_exception_handler(), and without that it ends the program.
 *
 * A coroutine may continue in another thread than the one it started in. But a Task object is not
 * thread-safe: do not call its functions while the coroutine is running elsewhere.
 */
template <typename T = void>
struct [[nodiscard]] Task {
  using value_type = T;

  struct promise_type : detail::TaskValue<T> {
    Task get_return_object() noexcept { return Task{std::coroutine_handle<promise_type>::from_promise(*this)}; }
  };

  std::coroutine_handle<promise_type> handle;

  explicit Task(std::coroutine_handle<promise_type> h) noexcept : handle(h) {}
  ~Task() { reset(); }
  Task(const Task &) = delete;
  Task &operator=(const Task &) = delete;
  Task(Task &&other) noexcept : handle(std::exchange(other.handle, nullptr)) {}
  Task &operator=(Task &&other) noexcept {
    if (this != &other) {
      reset();
      handle = std::exchange(other.handle, nullptr);
    }
    return *this;
  }

  /// Start it, without anybody who waits for it; it can be awaited later. Does nothing if it was
  /// started before. @returns False when it has finished.
  bool resume() const { // NOLINT(modernize-use-nodiscard)
    if (!handle || handle.done()) return false;
    if (!std::exchange(handle.promise().started, true)) handle.resume();
    return !handle.done();
  }

  /// Give up the ownership. The coroutine destroys itself when it ends.
  void detach() noexcept {
    if (!handle) return;
    if (handle.done()) handle.destroy(); // nothing will run that could do it later
    else handle.promise().detached = true;
    handle = nullptr;
  }

  /// Keep an exception for whoever awaits the task later, although nobody does now.
  void capture_exceptions() noexcept {
    if (handle) handle.promise().capture = true;
  }

  [[nodiscard]] bool await_ready() const noexcept { return !handle || handle.done(); }

#if defined(__clang__)
  [[nodiscard]] std::coroutine_handle<> await_suspend(std::coroutine_handle<> awaiting) const noexcept {
    handle.promise().continuation = awaiting;
    if (std::exchange(handle.promise().started, true)) return std::noop_coroutine(); // it is under way
    return handle;
  }
#else
  // Returning the handle needs a tail call, or every task that finishes at once leaves its frames
  // on the stack. GCC only does that from -O2, and never with a sanitizer. So call the task from
  // here, and see whether it has finished.
  [[nodiscard]] bool await_suspend(std::coroutine_handle<> awaiting) const noexcept {
    using Meet = detail::TaskPromise::Meet;
    auto &p = handle.promise();
    p.continuation = awaiting;
    if (std::exchange(p.started, true)) return true; // it is under way
    p.starter = detail::this_thread();
    handle.resume();
    if (p.meet.load(std::memory_order_relaxed) == Meet::Nested) return false;
    return p.meet.exchange(Meet::First, std::memory_order_acq_rel) == Meet::Nobody;
  }
#endif

  T await_resume() const { // NOLINT(modernize-use-nodiscard)
    if constexpr (std::is_void_v<T>) {
      if (handle && handle.promise().captured) std::rethrow_exception(handle.promise().captured);
    } else {
      auto &p = handle.promise();
      if (p.captured) std::rethrow_exception(p.captured);
      if (!p.value) std::terminate(); // it threw before anybody awaited it: there is no value
      return std::move(*p.value);
    }
  }

private:
  void reset() noexcept {
    if (handle && !handle.promise().detached) handle.destroy();
  }
};

} // namespace qbuem

/** @} */
