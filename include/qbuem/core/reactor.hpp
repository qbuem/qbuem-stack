#pragma once

/**
 * @file qbuem/core/reactor.hpp
 * @brief Platform-independent abstract interface for the event loop Reactor.
 * @ingroup qbuem_io
 *
 * This header provides the core I/O event loop abstraction for qbuem-stack.
 *
 * ### Shared-Nothing Design
 * Each `Reactor` instance runs on **exactly one thread**.
 * Minimizing data sharing between threads prevents lock contention and cache
 * invalidation. This pattern is a proven approach used by high-performance
 * servers such as Nginx, Redis, and Node.js.
 *
 * ### Platform Abstraction
 * Concrete implementations differ by platform:
 * - Linux: `epoll`-based implementation
 * - macOS/BSD: `kqueue`-based implementation
 * - Tests: mock implementation
 *
 * ### Thread-Local Access
 * The current thread's Reactor is accessed via `Reactor::current()`.
 * This allows coroutine awaiters to reach the Reactor without explicit
 * reference passing.
 */

/**
 * @defgroup qbuem_io I/O & Event Loop
 * @brief I/O event handling components: Reactor, Dispatcher, Connection, etc.
 *
 * This group forms the core infrastructure for asynchronous I/O:
 * - `Reactor`: single-threaded event loop abstraction
 * - `Dispatcher`: orchestrator managing multiple Reactors
 * - `Connection`: client connection lifetime management
 * @{
 */

#include <limits>
#include <qbuem/common.hpp>
#include <qbuem/core/ticks.hpp>
#include <qbuem/core/unique_function.hpp>
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string_view>
#include <vector>

namespace qbuem {

/**
 * @brief Enumeration of file descriptor or timer event types.
 *
 * Specifies which kind of event to watch when registering with the Reactor.
 *
 * - `Read`:  fd has data available to read (EPOLLIN / EVFILT_READ)
 * - `Write`: fd is ready for writing (EPOLLOUT / EVFILT_WRITE)
 * - `Error`: fd has an error condition (EPOLLERR / EVFILT_EXCEPT)
 */
enum class EventType { Read, Write, Error };

namespace detail {
std::atomic<std::size_t> *detached_here() noexcept; // see task.hpp, which does not know this file. NOLINT(readability-redundant-declaration)
std::atomic<std::size_t> *held_here() noexcept; // NOLINT(readability-redundant-declaration)
/// Calls that succeeded without waiting since the loop last ran something. See `AsyncIo`.
inline thread_local int t_immediate_io = 0;

/// How long this thread has gone on without a look at anything else.
struct Turn {
  static constexpr uint64_t kLongest = 100'000; ///< ns
  uint64_t began = 0;
  uint64_t looked = 0;
  bool is_endless = false; ///< At the end of a loop: there will be no other turn.
  int io_look_at = 0;      ///< After so many calls the clock is read.
  int io_step = 1;
};
inline thread_local Turn t_turn;

inline constexpr int kMaxImmediateIo = 128;
/// Reads the clock, and decides after how many calls to do so again.
[[gnu::noinline]] bool look_at_io_time() noexcept;
/// To be asked before each call that does not wait: files, sockets, shared memory. True after 100 us or 128 calls.
inline bool io_turn_is_over() noexcept { return t_immediate_io >= t_turn.io_look_at && look_at_io_time(); }

/// The same for a loop within one callback, which nothing else can interrupt: has it gone on for 100 us?
class Stopwatch {
public:
  [[nodiscard]] bool is_over() const noexcept { return Ticks::rough_ns(Ticks::now() - began_) >= Turn::kLongest; }
  void restart() noexcept { began_ = Ticks::now(); }

private:
  uint64_t began_ = Ticks::now();
};
/// The most that one call hands to the kernel, which may take long to copy it.
inline constexpr size_t kMaxAtOnce = size_t{1} << 20U;

/**
 * For one end of a queue. A queue that is never empty would otherwise keep its reader going for ever, and no timer and no
 * socket of the thread would have its turn.
 *
 * Goes by the position of that end, which has to be read anyway, and is next to it: with a counter of its own, or a
 * thread_local one, each item would cost 1 to 3 ns more. Several threads may be at the same end; then it is not exact, and
 * need not be.
 */
class Pace {
public:
  /// To be asked before each item, with its number. True after about 100 us, until the loop has had its turn.
  bool turn_is_over(uint64_t position) noexcept {
    return static_cast<int64_t>(position - look_at_.load(std::memory_order_relaxed)) >= 0 && look(position);
  }

private:
  /// Reads the clock, and decides after how many items to do so again.
  [[gnu::noinline]] bool look(uint64_t position) noexcept;
  std::atomic<uint64_t> look_at_{0};
  std::atomic<uint64_t> step_{1};
};
} // namespace detail

/** @brief Callback of an event, a timer or a signal. Up to 32 bytes of captures need no allocation. */
using EventCallback = UniqueFunction<void(int)>;
/** @brief Work for the loop's thread, see `Reactor::post()`. */
using PostCallback = UniqueFunction<void()>;

/**
 * @brief Platform-independent abstract event loop interface.
 *
 * `Reactor` handles asynchronous events on file descriptors and timers.
 * Each instance runs exclusively on a single thread (Shared-Nothing).
 *
 * Concrete classes implement this interface per platform.
 * Coroutine-based awaiters (`AsyncRead`, `AsyncWrite`, etc.) interact with
 * the Reactor through this interface.
 *
 * @note This is an abstract class and cannot be instantiated directly.
 *       Use a platform-specific concrete implementation or a mock for testing.
 *
 * ### Typical Usage Pattern
 * @code
 * // Reactor is usually created and managed by Dispatcher.
 * // Inside a coroutine, access the current thread's Reactor via current():
 * auto *reactor = qbuem::Reactor::current();
 * reactor->register_event(fd, EventType::Read, [](int f) {
 *     // called when fd becomes readable
 * });
 * @endcode
 */
class Reactor {
public:
  /** @brief Virtual destructor. Allows derived classes to release resources safely. */
  virtual ~Reactor() { unlink(); }

  /**
   * @brief Run what has been posted, and nothing else. For the time after the loop has ended.
   * @returns How much it was.
   */
  virtual size_t run_leftovers() noexcept { return 0; }

  /**
   * @brief There will be no loop any more: runs what has been posted, lets go of all callbacks and gives back what it has
   *        of the system.
   *
   * After that the object can still be called, and nothing comes of it. So what was waiting here can be destroyed, or be
   * woken, later than the loop has ended. Dispatcher does this for its reactors.
   */
  virtual void end() noexcept { (void)run_leftovers(); }

  /** @brief "kqueue", "epoll" or "io_uring". */
  [[nodiscard]] virtual std::string_view name() const noexcept { return "custom"; }

  /**
   * @brief Register a file descriptor with the Reactor and set an event callback.
   *
   * `callback` is called when the specified event occurs.
   * Registering the same fd/type combination again overwrites the existing callback.
   *
   * An fd is reported when it becomes ready, not for as long as it is: a callback that stays
   * registered must read or write until EAGAIN. It may also be called when there is nothing to
   * do, for example when the peer has closed or data was read in the meantime.
   *
   * @param fd       File descriptor to watch.
   * @param type     Event type to watch (`EventType::Read`, `Write`, or `Error`).
   * @param callback Callback invoked when the event fires. Receives the fd as argument.
   * @returns `Result<void>{}` on success, or an error code on failure, also without memory: the reactors here do not throw.
   *
   * @note This function must only be called from the thread running this Reactor.
   * @warning The fd must have the `O_NONBLOCK` flag set. Registering a blocking fd
   *          may cause the entire event loop to block.
   */
  virtual Result<void> register_event(int fd, EventType type,
                                      EventCallback callback) = 0;

  /**
   * @brief `register_event()` for the owner of an fd that waits for it again and again.
   *
   * The first call fills in `ticket`. A later one with the same ticket may find that the kernel
   * still watches the fd, and then needs no system call. Correct only right after a call that
   * failed with EAGAIN, or if `is_watching()` was true before a read that emptied the socket:
   * what was ready earlier is not reported again.
   *
   * @param ticket 0 at first. Belongs to the open file: do not keep it when the fd is closed.
   */
  virtual Result<void> wait_event(int fd, EventType type, EventCallback callback, uint64_t &ticket) {
    ticket = 0;
    return register_event(fd, type, std::move(callback));
  }

  /** @brief Whether everything that has happened to the fd since the last event will be reported. */
  [[nodiscard]] virtual bool is_watching(int /*fd*/, EventType /*type*/, uint64_t /*ticket*/) noexcept {
    return false;
  }

  /**
   * @brief The number of the last time that this reactor looked at its fds, other than that of any other reactor.
   *
   * A socket that was empty since then need not be tried before a wait: `register_event()` looks at it, for the
   * same price. After the next look it has to be, as something may have come. 0: `register_event()` costs more
   * than a read that fails.
   */
  [[nodiscard]] virtual uint64_t last_look() const noexcept { return 0; }

  /**
   * @brief Register a one-shot timer to call a callback after the specified delay.
   *
   * Timers are one-shot. For repeating timers, re-register inside the callback.
   *
   * @param timeout_ms Time to wait before the timer fires (milliseconds).
   * @param callback   Callback invoked on expiry. Receives the timer ID as argument.
   * @returns `Result<int>` containing the timer ID on success, or an error code.
   *          The returned ID is used with `unregister_timer()` to cancel the timer.
   *
   * @note If timeout_ms is 0, the callback is invoked immediately in the event loop.
   */
  virtual Result<int> register_timer(int timeout_ms,
                                     EventCallback callback) = 0;

  /**
   * @brief The same with any duration. Never early.
   *
   * The reactors here are exact to 1 µs, plus what the system takes to wake the thread; see
   * `set_busy_poll()` for that. The default, for others, rounds up to milliseconds.
   */
  virtual Result<int> register_timer(std::chrono::nanoseconds delay, EventCallback callback) {
    const auto ms = std::clamp<int64_t>(std::chrono::ceil<std::chrono::milliseconds>(delay).count(), 0, std::numeric_limits<int>::max());
    return register_timer(static_cast<int>(ms), std::move(callback));
  }

  /**
   * @brief Stop watching a file descriptor for the specified event type.
   *
   * Coroutine awaiters must call this after processing an event to prevent
   * duplicate handling in the next event cycle.
   *
   * @param fd   File descriptor to stop watching.
   * @param type Event type to unregister.
   * @returns `Result<void>{}` on success, or an error code on failure.
   */
  virtual Result<void> unregister_event(int fd, EventType type) = 0;

  /**
   * @brief Have nothing to do with the fd any more. Its tickets are worth nothing after that.
   *
   * After `unregister_event()` the kernel may still watch an fd that `wait_event()` was used for.
   * Call this, on the thread of the reactor, before an open fd is given to another thread.
   * Otherwise this one is woken for what happens there, and touches an fd that is not its own.
   */
  virtual void forget(int fd) noexcept {
    (void)unregister_event(fd, EventType::Read);
    (void)unregister_event(fd, EventType::Write);
  }

  /**
   * @brief Cancel a registered timer.
   *
   * Used to cancel a timer that has not yet expired.
   * Passing an already-expired timer ID is silently ignored.
   *
   * @param timer_id Timer ID returned by `register_timer()`.
   * @returns `Result<void>{}` on success, or an error code on failure.
   */
  virtual Result<void> unregister_timer(int timer_id) = 0;

  /// Call `callback(sig)` on the thread of the reactor when that signal comes, instead of what would happen otherwise.
  virtual Result<void> register_signal(int sig, EventCallback callback) = 0;
  /// Not any more: the signal does again what it did before.
  virtual Result<void> unregister_signal(int sig) = 0;

  /**
   * @brief Check whether the Reactor's event loop is currently running.
   * @returns true if running, false otherwise.
   */
  [[nodiscard]] virtual bool is_running() const = 0;

  /**
   * @brief Run a single iteration of the event loop.
   *
   * Processes registered events and returns. If no events occur within
   * `timeout_ms`, returns after the timeout.
   *
   * This function is called repeatedly by the Dispatcher's worker thread loop.
   *
   * @param timeout_ms Maximum time to wait for events (milliseconds).
   *                   -1 waits indefinitely until an event occurs.
   * @returns `Result<int>` containing the number of events processed, or an error code.
   * @throws What a callback throws. Nothing is lost by that: the next call goes on with the others.
   */
  virtual Result<int> poll(int timeout_ms) = 0;

  /**
   * @brief Stop the event loop.
   *
   * After this call, `is_running()` returns false and any in-progress
   * `poll()` call returns early.
   *
   * @note This function must be implemented in a thread-safe manner.
   *       It must be possible to call it from another thread to stop
   *       the current Reactor.
   */
  virtual void stop() = 0;

  /**
   * @brief Enqueue an arbitrary callback to run on the Reactor thread.
   *
   * Use this when you want to safely execute work on the Reactor's thread
   * from another thread (or the same thread). When waking a coroutine,
   * always delegate via this function rather than calling `handle.resume()`
   * directly.
   *
   * The implementation uses a platform-specific wakeup mechanism:
   * - epoll:    eventfd write → epoll_wait early return
   * - kqueue:   EVFILT_USER NOTE_TRIGGER
   * - io_uring: eventfd POLL_ADD (OpKind::Wake)
   *
   * @param fn Callback to execute. Called safely inside the `poll()` loop. What it throws comes out of `poll()`; a
   *           `Dispatcher` reports it, see `set_unhandled_exception_handler()`, and goes on.
   * @throws std::bad_alloc if there is no memory for it. It will not run then.
   * @note Thread-safe. Can be called from any thread.
   */
  virtual void post(PostCallback fn) = 0;

  /**
   * @brief How long to look for work again and again before the thread goes to sleep. Default: not at all.
   *
   * To wake a sleeping thread takes the system several to some hundred microseconds. A reactor that
   * is still looking finds a post(), a message or a packet within about one. The price is a CPU
   * that is busy for this long each time there is nothing to do, or always, if the limit is
   * longer than the pauses between the work. Other threads that want the CPU get it, but with more
   * busy threads than CPUs all get slower.
   *
   * On macOS this helps with post(), channels and shared memory. Sockets do not get faster there,
   * and may get slower: measure.
   *
   * @note Thread-safe, also while the loop runs.
   */
  virtual void set_busy_poll(std::chrono::nanoseconds limit) noexcept = 0;

  /**
   * @brief Something that waits for a change of memory, of which the kernel knows nothing.
   *
   * While the reactor is awake it looks by itself. Whoever makes the change needs a system call
   * only once the reactor has gone to sleep. All of this happens on the thread of the reactor.
   */
  class Poller {
  public:
    Poller() = default;
    Poller(const Poller &) = delete;
    Poller &operator=(const Poller &) = delete;
    /// @returns true if it has found what it waits for: it is not asked again. It must not resume
    ///          a coroutine but `post()` that.
    virtual bool look() = 0;
    /// The reactor is about to sleep and will not ask again: arrange to be woken.
    virtual void before_sleep() = 0;

  protected:
    ~Poller() = default;

  private:
    friend class ReactorBase;
    Poller *next_ = nullptr;
    Poller *before_ = nullptr;
  };
  /**
   * @brief Something that is to run on this very thread as soon as what runs now has returned.
   *
   * Like `post()`, but only for the thread of the reactor, and it costs next to nothing: the object
   * is put into a list as it is. For awaiters that are resumed by the thread they wait on.
   */
  class Soon {
  public:
    Soon() = default;
    Soon(const Soon &) = delete;
    Soon &operator=(const Soon &) = delete;

  protected:
    ~Soon() = default;
    void (*run_)(Soon *) = nullptr; ///< It is out of the list when this is called, and may be destroyed by it.

  private:
    friend class Reactor;
    friend class ReactorBase;
    Soon *next_ = nullptr;
    Soon *before_ = nullptr;
  };
  /// Run it soon on this thread, without memory for it. Only on the thread of the reactor.
  virtual void run_soon(Soon *s) {
    post([this, s] {
      if (!was_cancelled(s)) s->run_(s);
    });
  }
  /// The same, but the kernel is asked for events, and the timers that are due run, before it does.
  virtual void run_next_turn(Soon *s) { run_soon(s); }
  /// Like `run_soon()` from any thread. The object must stay until this returns, though it may have run by then.
  virtual void run_soon_from_any(Soon *s) {
    post([this, s] {
      if (!was_cancelled(s)) s->run_(s);
    });
  }
  /// On the thread of the reactor, after one of the three has returned and before it has run.
  virtual void cancel_soon(Soon *s) noexcept { cancel_posted(s); }

  /// Ask it for work in each round, until remove_poller(). On the thread of the reactor.
  virtual void add_poller(Poller *p) noexcept = 0;
  /// Is it better to look for something that another thread will do than to be told? If the reactor
  /// polls anyway, and does not have to look at much already.
  [[nodiscard]] virtual bool prefers_to_look() const noexcept { return false; }
  /// Only while it is still being asked.
  virtual void remove_poller(Poller *p) noexcept = 0;

  /** @brief `post()` for threads that do not know whether the reactor still exists. */
  class Link {
  public:
    /// Made by link().
    explicit Link(Reactor *r) noexcept : reactor_(r) {}
    /** @returns false if the reactor is gone; `fn` is destroyed then. */
    bool post(PostCallback fn) {
      const std::scoped_lock lock(mutex_);
      if (reactor_ == nullptr) return false;
      reactor_->post(std::move(fn));
      return true;
    }
    /** @brief `run_soon_from_any()`, which needs no memory. @returns false if the reactor is gone; `s` will not run then. */
    bool run_soon(Soon *s) {
      const std::scoped_lock lock(mutex_);
      if (reactor_ == nullptr) return false;
      reactor_->run_soon_from_any(s);
      return true;
    }

  private:
    friend class Reactor;
    std::mutex mutex_;
    Reactor *reactor_;
  };
  /** @brief Get one on this reactor's thread and give it to the other thread. */
  [[nodiscard]] std::shared_ptr<Link> link() {
    if (!link_) link_ = std::make_shared<Link>(this);
    return link_;
  }

  /**
   * @brief Set a write deadline for the given fd.
   *
   * If no write event occurs on fd within `timeout_ms`, calls `timeout_cb(fd)`.
   * When writing completes, cancel the timer via `unregister_timer(timer_id)`.
   *
   * The default implementation combines `register_timer()` with
   * `unregister_event(fd, Write)` inside the callback.
   *
   * @param fd          File descriptor to watch.
   * @param timeout_ms  Deadline in milliseconds.
   * @param timeout_cb  Callback invoked on timeout. Argument is the fd.
   * @returns Timer ID on success (use for cancellation). Error code on failure.
   */
  Result<int> register_write_timeout(int fd, int timeout_ms,
                                     EventCallback timeout_cb) {
    return register_timer(timeout_ms, [this, fd,
                                       cb = std::move(timeout_cb)](int) mutable {
      unregister_event(fd, EventType::Write);
      cb(fd);
    });
  }

  /**
   * @brief Return the Reactor associated with the current thread.
   *
   * Returns the unique Reactor instance for each thread via thread-local storage.
   *
   * Coroutine awaiters use this function to access the current thread's
   * Reactor without explicit reference passing.
   *
   * @returns Pointer to the current thread's Reactor. nullptr if `set_current()`
   *          has not been called.
   * @note Dispatcher calls `set_current()` when starting each worker thread.
   */
  static Reactor *current();

  /**
   * @brief Set the Reactor for the current thread.
   *
   * Called by Dispatcher at the start of each worker thread.
   * After this call, `current()` on that thread returns `r`.
   *
   * @param r Reactor pointer to associate with the current thread. nullptr is allowed.
   */
  static void set_current(Reactor *r);

  /**
   * @brief What was posted for `who` is not to run: `who` is being destroyed. On this reactor's
   *        thread, once for each callback that is still to come, now or later.
   *
   * For awaiters, so that a coroutine can be destroyed while it waits. The callback has to ask
   * `was_cancelled()` before it touches anything.
   */
  void cancel_posted(const void *who) { cancelled_.push_back(who); }
  /// Asks for a callback that `who` has posted, and forgets it: true once for each cancel_posted().
  [[nodiscard]] bool was_cancelled(const void *who) noexcept {
    if (cancelled_.empty()) [[likely]] return false;
    const auto it = std::find(cancelled_.begin(), cancelled_.end(), who);
    if (it == cancelled_.end()) return false;
    cancelled_.erase(it);
    return true;
  }

protected:
  /// Implementations call this first when they are destroyed.
  void unlink() noexcept {
    if (!link_) return;
    const std::scoped_lock lock(link_->mutex_);
    link_->reactor_ = nullptr;
  }

private:
  friend class Dispatcher;
  friend std::atomic<std::size_t> *detail::detached_here() noexcept;
  friend std::atomic<std::size_t> *detail::held_here() noexcept;
  std::atomic<std::size_t> *detached_ = nullptr; ///< Of the dispatcher, if it has one.
  std::atomic<std::size_t> held_{0}; ///< Coroutines that wait, began here and belong to a Task object.
  std::vector<const void *> cancelled_;
  std::shared_ptr<Link> link_;
};

namespace detail {
/**
 * For what a coroutine and another thread have in common while the coroutine waits: the way back to its reactor, for which
 * no memory is needed, so that it cannot fail. `State` derives from this and has `come_back()`, which is called there.
 */
template <typename State>
class ComesBack : private Reactor::Soon {
public:
  /// Once. @returns false if the reactor is gone.
  static bool to(Reactor::Link &link, std::shared_ptr<State> state) {
    ComesBack &me = *state;
    me.keep_ = std::move(state);
    me.run_ = [](Reactor::Soon *s) {
      const std::shared_ptr<State> keep = std::move(static_cast<ComesBack *>(s)->keep_);
      keep->come_back();
    };
    if (link.run_soon(&me)) return true;
    me.keep_.reset(); // last
    return false;
  }

protected:
  ComesBack() = default;
  ~ComesBack() = default;

private:
  std::shared_ptr<State> keep_; ///< From to() until it is back.
};
} // namespace detail

} // namespace qbuem

/** @} */ // end of qbuem_io
