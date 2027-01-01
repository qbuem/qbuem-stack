#pragma once

/**
 * @file qbuem/core/dispatcher.hpp
 * @brief Multi-core event loop manager — owns one Reactor per core
 * @defgroup qbuem_dispatcher Dispatcher
 * @ingroup qbuem_core
 *
 * Dispatcher creates std::thread::hardware_concurrency() Reactors and
 * processes events independently on each core. Registered fds are
 * distributed to worker Reactors in round-robin fashion.
 * @{
 */

#include <qbuem/common.hpp>
#include <qbuem/core/platform_reactor.hpp>
#include <qbuem/core/reactor.hpp>
#include <qbuem/core/task.hpp>
#include <qbuem/core/thread.hpp>

#include <atomic>
#include <chrono>
#include <coroutine>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <system_error>
#include <thread>
#include <vector>

namespace qbuem {

/**
 * @brief Orchestrator managing multiple Reactor worker threads.
 *
 * Dispatcher is the entry point for concurrency in qbuem-stack.
 * Applications typically create a single Dispatcher, which handles all I/O.
 *
 * ### Core Responsibilities
 * 1. **Thread pool management**: Creates and manages `thread_count` worker threads.
 * 2. **Reactor assignment**: Assigns an independent Reactor to each worker thread.
 * 3. **Listener registration**: Registers incoming fds with specific worker Reactors.
 * 4. **Distribution**: a descriptor belongs to worker `fd % thread_count()`, spawned tasks go to the workers in turn.
 *
 * ### Usage Example
 * @code
 * qbuem::Dispatcher dispatcher; // creates workers equal to CPU core count
 *
 * // Register a listening socket — assigned to the appropriate worker Reactor
 * dispatcher.register_listener(listen_fd, [](int fd) {
 *     // handle new connection accept
 * });
 *
 * dispatcher.run(); // blocking: waits until all worker threads terminate
 * @endcode
 *
 * @note Dispatcher is thread-safe. `stop()` can be called from another thread.
 * @note Dispatcher itself is neither copyable nor movable.
 */
class Dispatcher {
public:
  /**
   * @brief Construct a Dispatcher with the specified number of worker threads.
   *
   * Reactor instances are created at construction, but worker threads do not
   * start until `run()` is called. This separates creation from startup so
   * initial configuration (listener registration, etc.) can occur before the
   * event loop begins.
   *
   * @param thread_count Number of worker threads. Defaults to the hardware
   *                     concurrency count (`std::thread::hardware_concurrency()`).
   *                     Passing 0 creates at least 1 thread.
   * @param kind         What to wait with, see `make_reactor()`.
   */
  explicit Dispatcher(size_t thread_count = std::thread::hardware_concurrency(),
                      ReactorKind kind = ReactorKind::Default);

  /**
   * @brief After run() has returned.
   *
   * Pipelines, graphs and actions that were started on it and are still there are stopped first. Coroutines that wait for
   * something else stay as they are, and whoever wakes them later does no harm: they do not go on.
   *
   * What was spawned and is resumed by a thread that is not one of these may still be on its last
   * steps then: `drain()` first, which waits for that.
   */
  ~Dispatcher();
  Dispatcher(const Dispatcher &) = delete;
  Dispatcher &operator=(const Dispatcher &) = delete;

  /**
   * @brief Start all worker threads and block until they complete.
   *
   * Each worker thread runs the event loop on its own Reactor.
   * Blocks until `stop()` is called or all worker threads terminate. What a callback throws goes to the handler of
   * `set_unhandled_exception_handler()`, or to stderr, and the thread goes on with the others.
   *
   * @throws std::system_error if the system has no more threads. None runs then.
   *
   * @note This function is typically called at the end of `main()` or the
   *       server entry point.
   */
  void run();

  /**
   * @brief Stop all worker threads and Reactors.
   *
   * Calls `stop()` on each Reactor to terminate its event loop.
   * This function is thread-safe and can be called from another thread.
   *
   * @note After `stop()` is called, `run()` returns once all worker threads finish.
   */
  void stop();

  /// `Reactor::set_busy_poll()` for all threads.
  void set_busy_poll(std::chrono::nanoseconds limit) noexcept {
    for (auto &r : reactors_) r->set_busy_poll(limit);
  }

  /**
   * @brief Before `run()`: its threads run at once when they have something to do, before those of other programs.
   *
   * For low latency on a machine that is busy otherwise. Do not combine it with `set_busy_poll()`; see `RealTime` and
   * `Thread::set_current_realtime()`. If the system refuses, the threads run as usual, and `realtime_error()` says why.
   */
  void set_realtime(const RealTime &need) noexcept { realtime_ = need; }
  /** @brief Why the last `run()` could not do what `set_realtime()` asks for. No error if it could, or has not begun. */
  [[nodiscard]] std::error_code realtime_error() const noexcept {
    return {realtime_error_.load(std::memory_order_acquire), std::system_category()};
  }

  /**
   * @brief Register an incoming fd with a worker Reactor.
   *
   * Assigns the fd to the appropriate worker Reactor and registers a read
   * event callback on that Reactor. The callback is invoked whenever new
   * data or a connection is available on the fd.
   *
   * The same fd is always assigned to the same worker Reactor (based on
   * fd % thread_count), ensuring processing occurs on the same thread
   * throughout the connection's lifetime.
   *
   * @param fd       File descriptor to watch (usually a listening socket).
   * @param callback Callback to invoke when an event occurs on fd.
   * @returns `Result<void>{}` on success, or an error code on failure.
   *
   * @note Register before calling `run()` to have the fd watched from the
   *       moment the event loop starts.
   */
  Result<void> register_listener(int fd, EventCallback callback);

  /**
   * @brief Return the worker Reactor assigned to the given fd.
   *
   * Uses the same assignment algorithm as `register_listener()`.
   * Used when direct Reactor access is needed for a specific connection.
   *
   * @param fd File descriptor to query the worker for.
   * @returns Pointer to the Reactor assigned to this fd. nullptr if no workers exist.
   */
  Reactor *get_worker_reactor(int fd);

  /**
   * @brief Return the number of worker threads (= number of Reactors).
   *
   * Used in SO_REUSEPORT multi-socket accept patterns to determine how many
   * per-reactor listening sockets to create.
   */
  [[nodiscard]] size_t thread_count() const noexcept { return reactors_.size(); }

  /**
   * @brief Register an incoming fd with a specific worker Reactor by index.
   *
   * Used in SO_REUSEPORT multi-socket mode so each reactor thread owns a
   * dedicated listening socket. Returns an error if reactor_idx is out of range.
   *
   * @param fd          File descriptor to watch (listening socket).
   * @param reactor_idx Worker index to register with (0 ~ thread_count()-1).
   * @param callback    Callback to invoke when an event occurs.
   * @returns `Result<void>{}` on success, or an error code on failure.
   */
  Result<void> register_listener_at(int fd, size_t reactor_idx,
                                    EventCallback callback);

  /**
   * @brief Select a worker Reactor in round-robin order and enqueue a callback.
   *
   * Safe to call from multiple threads. The selected Reactor's `post()`
   * implementation wakes the worker thread and executes the callback.
   *
   * @param fn Callback to run on the worker thread.
   */
  void post(PostCallback fn);

  /**
   * @brief Enqueue a callback on a specific worker Reactor by index.
   *
   * @param reactor_idx Worker index in the range 0 ~ thread_count()-1.
   * @param fn          Callback to run on the worker thread.
   */
  void post_to(size_t reactor_idx, PostCallback fn);

  /**
   * @brief Run a coroutine Task as fire-and-forget on a round-robin worker.
   *
   * The coroutine begins on a worker thread, through `post()`, and destroys itself when it ends. Beyond
   * its own frame nothing is allocated. What it throws goes to the handler of
   * `set_unhandled_exception_handler()`; without one the program ends. If there is no memory to begin with it
   * std::bad_alloc is thrown here, and the coroutine destroyed.
   *
   * @warning To wake another Reactor thread from within a coroutine, do NOT
   *          call `handle.resume()` directly. Always delegate via the target
   *          Reactor's `post()`.
   *
   * @param task Task<void> to run as fire-and-forget. Ownership is transferred.
   */
  void spawn(Task<void> task) { spawn_on(next_worker(), std::move(task)); }

  /**
   * @brief Task<Result<void>> overload — ignores the result and runs fire-and-forget.
   *
   * Errors inside the coroutine are silently discarded (handle them explicitly if logging is needed).
   */
  void spawn(Task<Result<void>> task) { spawn_on(next_worker(), std::move(task)); }

  /**
   * @brief Run a coroutine Task as fire-and-forget on a specific worker.
   *
   * @param reactor_idx Worker index in the range 0 ~ thread_count()-1.
   * @param task        Task<void> to run as fire-and-forget.
   */
  void spawn_on(size_t reactor_idx, Task<void> task);
  void spawn_on(size_t reactor_idx, Task<Result<void>> task); ///< The same. Ignores the result.

  /**
   * @brief Number of spawned coroutines that have not yet completed.
   *
   * Every `spawn()` / `spawn_on()` increments this; the count drops back when
   * a coroutine has ended, also with an exception, and its memory is free. Useful for observability and for
   * implementing graceful shutdown (see `drain()`).
   */
  [[nodiscard]] size_t in_flight() const noexcept {
    return kept_->in_flight.load(std::memory_order_acquire);
  }

  /**
   * @brief Wait for in-flight coroutines to finish, then stop the reactors.
   *
   * Graceful shutdown: blocks until `in_flight()` reaches 0 or @p timeout
   * elapses, then calls `stop()`. Unlike `stop()` alone, this lets already
   * accepted work run to completion instead of abandoning suspended coroutine
   * frames. Stop the listeners / source of new work BEFORE calling drain() so
   * the count can actually reach zero.
   *
   * @warning Must be called from a thread that does NOT run a reactor loop
   *          (e.g. the thread that owns the Dispatcher), otherwise the wait
   *          would block the very reactor that must make progress. This mirrors
   *          the constraint on `stop()`.
   *
   * @param timeout Maximum time to wait for outstanding coroutines.
   * @returns Coroutines still in flight when drain returned (0 == clean drain;
   *          >0 == timed out and `stop()` forced shutdown with work outstanding).
   */
  size_t drain(std::chrono::milliseconds timeout = std::chrono::seconds{5});

  /**
   * @brief `stop(what)` when this is about to be destroyed and `what` still exists: its coroutines can run to their end then.
   *
   * For whatever spawns coroutines that wait until they are told to end. From any thread.
   *
   * @param what What the coroutines have in common. It is not kept alive.
   * @throws std::bad_alloc
   */
  void stop_at_end(std::weak_ptr<void> what, void (*stop)(void *));

private:
  struct AtEnd {
    std::weak_ptr<void> what;
    void (*stop)(void *);
  };
  /// What spawned coroutines may still use when the dispatcher is gone. Kept as long as there are any.
  struct Kept {
    std::atomic<size_t> in_flight{0};
    std::atomic<size_t> detached{0}; ///< By Task::detach(), in one of the threads.
    std::vector<std::unique_ptr<Reactor>> reactors;
    Kept *next = nullptr; ///< In the list of those whose dispatcher is gone.
  };
  static void keep(std::unique_ptr<Kept> kept) noexcept;
  size_t next_worker() noexcept {
    const size_t n = next_post_idx_.fetch_add(1, std::memory_order_relaxed);
    return n % reactors_.size();
  }
  template <typename T>
  void spawn_at(size_t reactor_idx, Task<T> task);

  /** @brief Set by `stop()`, also before `run()`, which then returns at once. */
  std::atomic<bool> stopped_{false};
  std::optional<RealTime> realtime_;
  std::atomic<int> realtime_error_{0};

  /** @brief Round-robin counter for `post()`. */
  std::atomic<size_t> next_post_idx_{0};

  std::mutex at_end_mutex_;
  std::vector<AtEnd> at_end_;
  size_t look_through_at_ = 16; ///< With so many in the list those that are gone are taken out.

  std::unique_ptr<Kept> kept_ = std::make_unique<Kept>();
  /** @brief The reactor at index i is that of the worker thread at index i. */
  std::vector<std::unique_ptr<Reactor>> &reactors_ = kept_->reactors;
};

} // namespace qbuem

/** @} */
