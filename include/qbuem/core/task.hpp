#pragma once

/**
 * @file qbuem/core/task.hpp
 * @brief Task<T>, the coroutine type of everything here.
 * @defgroup qbuem_task Task Coroutine
 * @ingroup qbuem_core
 * @{
 */

#include <qbuem/core/recycler.hpp>

#include <atomic>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <functional>
#include <new>
#include <optional>
#include <system_error>
#include <type_traits>
#include <utility>
#include <variant>

namespace qbuem {

/**
 * @brief Global handler for exceptions that nobody can catch any more: of a coroutine that nobody awaits, of a callback.
 *
 * Default: nullptr, which writes a line on stderr. The program goes on in both cases.
 * Set it with `set_unhandled_exception_handler()`.
 *
 * ### Thread Safety
 * Set this once at application startup. Replacing the handler is not thread-safe.
 */
inline std::function<void(std::exception_ptr)> g_unhandled_exception_handler;

/**
 * @brief Set the global handler for exceptions that nobody can catch any more.
 *
 * @param handler Function to receive the exception, in the thread where it was thrown. What it throws itself is
 *                ignored. It may end the program, with `std::abort()` for example, if that is the better choice.
 *                Pass nullptr to go back to a line on stderr.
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

/// What a function has thrown, as an error.
inline std::error_code error_of(const std::exception_ptr &e) {
  try {
    std::rethrow_exception(e);
  } catch (const std::system_error &s) {
    return s.code();
  } catch (const std::bad_alloc &) {
    return std::make_error_code(std::errc::not_enough_memory);
  } catch (...) {
    return std::make_error_code(std::errc::state_not_recoverable);
  }
}
/**
 * Tells of the exception being handled, which nobody can catch any more: to the handler of
 * set_unhandled_exception_handler(), or with a line on stderr if there is none.
 */
[[gnu::noinline]] inline void report_exception() noexcept {
  try {
    if (g_unhandled_exception_handler) return g_unhandled_exception_handler(std::current_exception());
    try {
      throw;
    } catch (const std::exception &e) {
      std::fprintf(stderr, "qbuem: nobody caught: %s\n", e.what());
    } catch (...) {
      std::fprintf(stderr, "qbuem: nobody caught something that is no std::exception\n");
    }
  } catch (...) { // NOLINT(bugprone-empty-catch): the handler throws as well
  }
}
/**
 * Calls something of the application that only looks on, or that serves one of many: a log, an observer, a handler of
 * events. If it throws, that is reported and the rest goes on. @returns Whether it did not throw.
 */
template <typename F>
bool guarded(F &&f) noexcept {
  try {
    std::forward<F>(f)();
    return true;
  } catch (...) {
    report_exception();
    return false;
  }
}

/// An address that is different in every thread. Not inline: a coroutine may be in another thread
/// after a co_await, and the compiler must not use the address it had before.
[[gnu::noinline]] inline const void *this_thread() noexcept {
  static constinit thread_local char mark = 0;
  return &mark;
}

/// Where coroutines are counted that wait in this thread. Set by Reactor::set_current(), and null without a dispatcher.
struct Counters {
  std::atomic<std::size_t> *detached = nullptr; ///< Those that belong to nobody.
  std::atomic<std::size_t> *held = nullptr;     ///< Those that belong to a Task object.
};
inline constinit thread_local Counters t_counters;
// Not inline, like this_thread(). And here, so that a program that uses only tasks needs no library for them.
[[gnu::noinline]] inline std::atomic<std::size_t> *detached_here() noexcept { return t_counters.detached; }
[[gnu::noinline]] inline std::atomic<std::size_t> *held_here() noexcept { return t_counters.held; }

/// What the promises of all tasks have in common.
struct TaskPromise {
  union {
    std::coroutine_handle<> continuation = {};
    std::atomic<std::size_t> *running; ///< If `counted`: nobody awaits it, but its end is counted here.
  };
  std::exception_ptr captured;    ///< For whoever awaits the task.
  union {
    const void *starter = nullptr;    ///< By await_suspend(), if that calls resume(): its thread.
    std::atomic<std::size_t> *holder; ///< By start() and resume(): where to count it if it has to wait, or null.
  };
  enum class Meet : uint8_t { Nobody, First, Nested };
  std::atomic<Meet> meet{Meet::Nobody};
  bool started = false; ///< By resume(), start() or an await: must not happen twice.
  bool split = false;   ///< By start(): whoever awaits it may be anywhere. Not changed afterwards.
  bool meets = false;   ///< Who has started it may be there when it ends: see `meet`.
  bool ahead : 1 = false; ///< By start(), and not awaited so far. Of no concern to the coroutine, like the next.
  bool held : 1 = false;  ///< Counted in `holder` until the Task object destroys it.
  bool detached = false;
  bool counted = false; ///< See Task::release_counted() and detach().
  bool capture = false; ///< See Task::capture_exceptions().

  // Not left to the compiler: GCC would put frames on the stack that are used after it is gone.
  // From the memory of coroutines that have ended, so that one more usually costs no allocation.
  static void *operator new(std::size_t n) { return recycled_new(n); }
  static void operator delete(void *p, std::size_t n) noexcept { recycled_delete(p, n); }

  std::suspend_always initial_suspend() noexcept { return {}; }

  struct Final {
    bool await_ready() noexcept { return false; }
    template <typename Promise>
    std::coroutine_handle<> await_suspend(std::coroutine_handle<Promise> h) noexcept {
      TaskPromise &p = h.promise();
      if (!p.meets) {
        if (p.counted) {
          std::atomic<std::size_t> &n = *p.running;
          h.destroy();
          n.fetch_sub(1, std::memory_order_acq_rel); // last: what is counted may go away with that
          return std::noop_coroutine();
        }
        if (p.continuation) return p.continuation;
        if (p.detached) h.destroy();
        return std::noop_coroutine();
      }
#if !defined(__clang__) // see await_suspend()
      if (!p.split && p.starter == this_thread()) {
        // Either it has never been away from the thread, which is still in await_suspend() ...
        // (Acquire: that one may have ended, and this be a new thread with the same address.)
        if (p.meet.load(std::memory_order_acquire) == Meet::Nobody) {
          p.meet.store(Meet::Nested, std::memory_order_relaxed);
          return std::noop_coroutine();
        }
        return p.continuation;
      }
#endif
      // ... or another thread may be there right now. Who comes second goes on.
      if (p.meet.exchange(Meet::First, std::memory_order_acq_rel) == Meet::Nobody) return std::noop_coroutine();
      if (p.detached) [[unlikely]] { // after start()
        end_detached(h, p);
        return std::noop_coroutine();
      }
      return p.continuation;
    }
    void await_resume() noexcept {} // not covered: nobody resumes a coroutine from its end
  };
  Final final_suspend() noexcept { return {}; }

  void unhandled_exception() noexcept {
    const bool is_for_somebody = capture || (!counted && continuation);
    if (is_for_somebody || !(counted || detached)) captured = std::current_exception(); // or who awaits it later
    if (!is_for_somebody) report_exception();
  }
  /// For one that was detached after start(). Not inline, for this is in every coroutine otherwise.
  [[gnu::noinline]] static void end_detached(std::coroutine_handle<> h, const TaskPromise &p) noexcept {
    std::atomic<std::size_t> *const n = p.counted ? p.running : nullptr;
    p.report_captured();
    h.destroy();
    if (n != nullptr) n->fetch_sub(1, std::memory_order_acq_rel);
  }
  /// It was kept for whoever awaits the task, and nobody will.
  void report_captured() const noexcept {
    if (!captured) return;
    try {
      std::rethrow_exception(captured);
    } catch (...) {
      report_exception();
    }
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
 * set_unhandled_exception_handler(), or with a line to stderr if there is none, and the program goes on.
 *
 * A coroutine may continue in another thread than the one it started in. But a Task object is not
 * thread-safe: do not call its functions while the coroutine is running elsewhere.
 */
template <typename T = void>
struct [[nodiscard]] Task {
  using value_type = T;

  /// For the compiler: how the coroutine behaves.
  struct promise_type : detail::TaskValue<T> {
    Task get_return_object() noexcept { return Task{std::coroutine_handle<promise_type>::from_promise(*this)}; }
  };

  /// The coroutine. Null if there is none, or not any more.
  std::coroutine_handle<promise_type> handle;

  /// For the compiler: takes over the coroutine.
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
    auto &p = handle.promise();
    if (std::exchange(p.started, true)) return true;
    p.holder = detail::held_here();
    handle.resume();
    if (handle.done()) return false;
    hold(p);
    return true;
  }

  /**
   * Run it up to the point where it has to wait. For callers that need no coroutine of their own if
   * it does not. @returns True if it has finished; else `co_await` it, now or later. It may be
   * running in another thread by then. An exception is kept until then.
   */
  bool start() const { // NOLINT(modernize-use-nodiscard)
    using Meet = detail::TaskPromise::Meet;
    if (!handle) return true;
    auto &p = handle.promise();
    if (p.started) return await_ready();
    p.started = true;
    p.capture = p.split = p.meets = p.ahead = true;
    p.holder = detail::held_here();
    handle.resume();
    if (p.meet.load(std::memory_order_acquire) != Meet::Nobody) return true;
    hold(p);
    return false;
  }

  /// Give up the ownership. The coroutine destroys itself when it ends.
  void detach() noexcept {
    if (!handle) return;
    if (auto &p = handle.promise(); p.ahead) { // it may be ending right now, in another thread: who comes second destroys it
      let_go(p);
      if (!meet()) detail::TaskPromise::end_detached(handle, p);
    } else if (handle.done()) {
      destroy(); // nothing will run that could do it later
    } else {
      let_go(p);
    }
    handle = nullptr;
  }

  /**
   * Internal, for Dispatcher::spawn(): like detach(), and `running` becomes one less when it has ended,
   * in whatever way. @returns What to resume, or null, and nothing has changed, if it was started before.
   */
  [[nodiscard]] std::coroutine_handle<> release_counted(std::atomic<std::size_t> &running) noexcept {
    if (!handle || handle.promise().started || handle.promise().detached) return nullptr;
    auto &p = handle.promise();
    p.started = p.detached = p.counted = true;
    p.capture = false;
    p.running = &running;
    return std::exchange(handle, nullptr);
  }

  /// Keep an exception for whoever awaits the task later, although nobody does now.
  void capture_exceptions() noexcept {
    if (handle) handle.promise().capture = true;
  }

  [[nodiscard]] bool await_ready() const noexcept {
    if (!handle) return true;
    const auto &p = handle.promise(); // done() cannot be asked while another thread may be in it
    return p.ahead ? p.meet.load(std::memory_order_acquire) != detail::TaskPromise::Meet::Nobody : handle.done();
  }

#if defined(__clang__)
  [[nodiscard]] std::coroutine_handle<> await_suspend(std::coroutine_handle<> awaiting) const noexcept {
    handle.promise().continuation = awaiting;
    if (handle.promise().ahead) return meet() ? std::noop_coroutine() : awaiting;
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
    if (p.ahead) return meet();
    if (std::exchange(p.started, true)) return true; // it is under way
    p.starter = detail::this_thread();
    p.meets = true;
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
  /// After start(): false if it has finished in the meantime.
  bool meet() const noexcept { // NOLINT(modernize-use-nodiscard)
    using Meet = detail::TaskPromise::Meet;
    auto &p = handle.promise();
    p.ahead = false; // not read by the coroutine
    return p.meet.exchange(Meet::First, std::memory_order_acq_rel) == Meet::Nobody;
  }
  void reset() noexcept {
    if (handle && !handle.promise().detached) destroy();
  }
  void destroy() noexcept {
    if (handle.promise().held) [[unlikely]] destroy_held(handle, handle.promise().holder);
    else handle.destroy();
  }
  /// Not inline: then compilers go on to do without memory for a coroutine that is awaited at once.
  [[gnu::noinline]] static void destroy_held(std::coroutine_handle<> h, std::atomic<std::size_t> *holder) noexcept {
    h.destroy();
    holder->fetch_sub(1, std::memory_order_acq_rel); // last: what is counted may go away with that
  }
  /// It waits, and nobody awaits it: what it waits with has to stay until it is destroyed.
  static void hold(detail::TaskPromise &p) noexcept {
    if (p.holder == nullptr) return;
    p.holder->fetch_add(1, std::memory_order_relaxed);
    p.held = true;
  }
  /// Counted, so that the dispatcher knows that what it may use has to stay.
  static void let_go(detail::TaskPromise &p) noexcept {
    p.detached = true;
    if (p.counted || (p.meets && !p.ahead) || p.continuation) return;
    if (p.held) { // it is counted already
      p.running = p.holder;
      p.counted = true;
    } else if (auto *const n = detail::detached_here()) {
      n->fetch_add(1, std::memory_order_relaxed);
      p.running = n;
      p.counted = true;
    }
  }
};

/**
 * @brief A `T` that is there already, or a `Task` that will give it. `co_await` it, once.
 *
 * What functions return that seldom have to wait: only then is there a coroutine, and memory for
 * it. The work begins with the call and not with the `co_await`, but only that brings it to an end.
 * Turns into a `Task<T>` for code that wants one.
 *
 * A function with this result can be a coroutine, or a plain one that returns the value, an error,
 * or what another gave it. A coroutine begins with the `co_await`, like a `Task`.
 */
template <typename T = void>
class [[nodiscard]] Step {
public:
  using value_type = T;

  /// From a `T`, or what turns into one.
  template <typename U = T>
    requires(std::is_convertible_v<U, T> && !std::is_same_v<std::remove_cvref_t<U>, Step> &&
             !std::is_same_v<std::remove_cvref_t<U>, Task<T>>)
  Step(U &&value) : state_(std::in_place_index<0>, std::forward<U>(value)) {} // NOLINT(google-explicit-constructor)
  /// What has to wait for its value.
  Step(Task<T> task) : state_(std::in_place_index<1>, std::move(task)) {} // NOLINT(google-explicit-constructor)

  [[nodiscard]] bool await_ready() const { return state_.index() == 0 || std::get<1>(state_).await_ready(); }
  auto await_suspend(std::coroutine_handle<> h) { return std::get<1>(state_).await_suspend(h); }
  /// See Task::start().
  bool start() const { return state_.index() == 0 || std::get<1>(state_).start(); } // NOLINT(modernize-use-nodiscard)
  /// See Task::resume().
  bool resume() const { return state_.index() == 1 && std::get<1>(state_).resume(); } // NOLINT(modernize-use-nodiscard)
  T await_resume() {
    return state_.index() == 0 ? std::move(std::get<0>(state_)) : std::get<1>(state_).await_resume();
  }

  /// For code that wants a Task. If the value is there already a coroutine is made for it.
  operator Task<T>() && { // NOLINT(google-explicit-constructor)
    if (state_.index() == 1) return std::move(std::get<1>(state_));
    return [](T value) -> Task<T> { co_return value; }(std::move(std::get<0>(state_)));
  }

private:
  std::variant<T, Task<T>> state_;
};

/// Without a value: done, or a `Task` that still has to be awaited.
template <>
class [[nodiscard]] Step<void> {
public:
  using value_type = void;

  Step() noexcept : task_(nullptr) {}
  /// What has to be waited for.
  Step(Task<void> task) noexcept : task_(std::move(task)) {} // NOLINT(google-explicit-constructor)

  [[nodiscard]] bool await_ready() const noexcept { return task_.await_ready(); }
  auto await_suspend(std::coroutine_handle<> h) noexcept { return task_.await_suspend(h); }
  /// See Task::start().
  bool start() const { return task_.start(); } // NOLINT(modernize-use-nodiscard)
  /// See Task::resume().
  bool resume() const { return task_.resume(); } // NOLINT(modernize-use-nodiscard)
  void await_resume() { task_.await_resume(); }

  /// For code that wants a Task. If it is done already a coroutine is made for it.
  operator Task<void>() && { // NOLINT(google-explicit-constructor)
    if (task_.handle) return std::move(task_);
    return []() -> Task<void> { co_return; }();
  }

private:
  Task<void> task_;
};

namespace detail {
/// What an awaiter gives, if it is there already. A coroutine, in which it is asked once more, only to wait.
template <typename A>
auto step_of(A awaiter) -> Step<std::remove_cvref_t<decltype(awaiter.await_resume())>> {
  if (awaiter.await_ready()) {
    if constexpr (std::is_void_v<decltype(awaiter.await_resume())>) {
      awaiter.await_resume();
      return {};
    } else {
      return awaiter.await_resume();
    }
  }
  return [](A a) -> Task<std::remove_cvref_t<decltype(a.await_resume())>> { co_return co_await a; }(std::move(awaiter));
}
} // namespace detail

} // namespace qbuem

/// A coroutine can return a `Step`, too. It is a `Task` then, that has not begun.
template <typename T, typename... Args>
struct std::coroutine_traits<qbuem::Step<T>, Args...> {
  using promise_type = typename qbuem::Task<T>::promise_type;
};

/** @} */
