#pragma once

/**
 * @file qbuem/core/offload_pool.hpp
 * @brief Threads for work that would block a reactor, or keep it busy for long.
 * @ingroup qbuem_core
 *
 * @code
 * OffloadPool pool(4);                      // one for the application
 *
 * Task<Response> handler(const Request &req) {
 *   // In a thread of the pool. This thread goes on with its other connections meanwhile.
 *   std::string hash = co_await pool.run([password = std::string(req.body())] {
 *     return crypto::password_hash(password);
 *   });
 *   // here again in the thread of before
 * }
 * @endcode
 *
 * Going there and back costs two wake-ups of a thread, some 5 to 50 µs: not worth it for less
 * than about 50 µs of work. `set_busy_poll()` here and at the dispatcher saves both, for the
 * price of processors that are never idle.
 *
 * The coroutine may be destroyed while it waits. The function cannot be interrupted and runs to
 * its end; so it must not refer to variables of the coroutine then. Let it own what it needs.
 */

#include <qbuem/core/cpu_hints.hpp>
#include <qbuem/core/ticks.hpp>
#include <qbuem/core/reactor.hpp>
#include <qbuem/core/recycler.hpp>
#include <qbuem/core/ring_queue.hpp>
#include <qbuem/core/thread.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <mutex>
#include <optional>
#include <system_error>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

namespace qbuem {

/** @brief See the top of this file. May be used from any thread. */
class OffloadPool {
  using Job = UniqueFunction<void()>;

public:
  /**
   * @param threads How many functions can run at the same time. For work that computes the number
   *        of processors (the default), for work that waits as many as you want to have waiting.
   *        They are created when they are needed.
   */
  explicit OffloadPool(std::size_t threads = default_threads()) : limit_(std::max<std::size_t>(threads, 1)) {}
  ~OffloadPool() { shutdown(); }
  OffloadPool(const OffloadPool &) = delete;
  OffloadPool &operator=(const OffloadPool &) = delete;

  /// One for each CPU, at least one.
  static std::size_t default_threads() noexcept { return std::max(1U, std::thread::hardware_concurrency()); }

  /**
   * @brief Let a thread look for the next function for so long before it sleeps. 0, the default: not at all.
   *
   * Going there then costs well below a microsecond instead of a wake-up. For pools that have a
   * processor to spare for each of their threads.
   */
  void set_busy_poll(std::chrono::nanoseconds t) noexcept { busy_ns_.store(t.count(), std::memory_order_relaxed); }

  /** @brief How many threads there can be. */
  [[nodiscard]] std::size_t thread_count() const noexcept { return limit_; }

  /** @brief Functions that wait for a thread. */
  [[nodiscard]] std::size_t queued() const {
    const std::scoped_lock lock(mutex_);
    return queue_.size();
  }

  /**
   * @brief Run `job` some time. It must not throw.
   * @returns false after `shutdown()`: it will not run.
   * @throws std::system_error if the first thread cannot be created.
   */
  bool submit(Job job) {
    {
      const std::scoped_lock lock(mutex_);
      if (stopping_) return false;
      queue_.push_back(std::move(job));
      waiting_.store(queue_.size(), std::memory_order_release);
      if (queue_.size() > idle_ && workers_.size() < limit_) {
        try {
          workers_.emplace_back([this] { work(); });
        } catch (const std::system_error &) { // no more threads: go on with those there are
          if (workers_.empty()) {
            queue_.pop_back();
            waiting_.store(queue_.size(), std::memory_order_release);
            throw;
          }
        }
      }
      if (looking_ >= queue_.size()) return true; // enough are awake and will find it
    }
    wake_.notify_one();
    return true;
  }

  /**
   * @brief `co_await` the result of `fn()`, called in a thread of the pool.
   *
   * What it throws is thrown here. After `shutdown()` it throws `std::system_error` with
   * `operation_canceled`. The coroutine goes on in the reactor where it was, or in the thread of
   * the pool if there was none.
   */
  template <typename F>
  [[nodiscard]] auto run(F fn) {
    return Awaiter<F>(*this, std::move(fn));
  }

  /** @brief Take no more, do what is queued, and end the threads. Not from one of them. */
  void shutdown() {
    {
      const std::scoped_lock lock(mutex_);
      stopping_ = true;
      waiting_.store(queue_.size() + 1, std::memory_order_release); // for those that look
    }
    wake_.notify_all();
    workers_.clear(); // joins
  }

private:
  template <typename F>
  class [[nodiscard]] Awaiter {
    using R = std::invoke_result_t<F &>;
    struct Nothing {};
    using Value = std::conditional_t<std::is_void_v<R>, Nothing, R>;

    /// Shared with the thread that runs it, which cannot be stopped if the awaiter goes away.
    struct State {
      explicit State(F f) : fn(std::move(f)) {}
      std::optional<F> fn;
      std::optional<Value> value;
      std::exception_ptr error;
      std::coroutine_handle<> waiter;

      void call() noexcept {
        try {
          if constexpr (std::is_void_v<R>) {
            (*fn)();
            value.emplace();
          } else {
            value.emplace((*fn)());
          }
        } catch (...) {
          error = std::current_exception();
        }
        fn.reset(); // here, where it ran
      }
    };

    using Memory = std::conditional_t<alignof(State) <= __STDCPP_DEFAULT_NEW_ALIGNMENT__, detail::RecyclingAllocator<std::byte>, std::allocator<std::byte>>;

  public:
    Awaiter(OffloadPool &pool, F fn) : pool_(&pool), state_(std::allocate_shared<State>(Memory{}, std::move(fn))) {}
    Awaiter(const Awaiter &) = delete;
    Awaiter &operator=(const Awaiter &) = delete;
    Awaiter(Awaiter &&) noexcept = default; // before it is awaited
    Awaiter &operator=(Awaiter &&) = delete;
    ~Awaiter() {
      if (state_) state_->waiter = nullptr;
    }

    [[nodiscard]] bool await_ready() const noexcept { return false; }
    bool await_suspend(std::coroutine_handle<> h) {
      const auto state = state_; // without a reactor this may be gone before submit() returns
      state->waiter = h;
      const bool taken = pool_->submit([state = state_, reactor = Reactor::current() != nullptr ? Reactor::current()->link() : nullptr]() mutable {
        state->call();
        if (reactor == nullptr) return state->waiter.resume();
        (void)reactor->post([s = std::move(state)] {
          if (s->waiter) s->waiter.resume();
        });
      });
      if (!taken) state->error = std::make_exception_ptr(std::system_error(std::make_error_code(std::errc::operation_canceled)));
      return taken;
    }
    R await_resume() {
      const auto state = std::move(state_);
      state->waiter = nullptr;
      if (state->error) std::rethrow_exception(state->error);
      if constexpr (!std::is_void_v<R>) return std::move(*state->value);
    }

  private:
    OffloadPool *pool_;
    std::shared_ptr<State> state_;
  };

  void look_around(std::chrono::nanoseconds time) const noexcept {
    const auto until = detail::later(std::chrono::steady_clock::now(), time);
    do {
      std::this_thread::yield(); // to those that have something to do
      for (int i = 0; i < 32; ++i) {
        if (waiting_.load(std::memory_order_acquire) != 0) return;
        cpu_pause();
      }
    } while (std::chrono::steady_clock::now() < until);
  }

  void work() {
    while (true) {
      Job job;
      {
        std::unique_lock lock(mutex_);
        ++idle_;
        const auto is_over = [this] { return stopping_ || !queue_.empty(); };
        if (const auto busy = busy_ns_.load(std::memory_order_relaxed); busy > 0 && !is_over()) {
          ++looking_;
          lock.unlock();
          look_around(std::chrono::nanoseconds(busy));
          lock.lock();
          --looking_; // with the lock: who submits after this wakes somebody up
        }
        wake_.wait(lock, is_over);
        --idle_;
        if (queue_.empty()) return;
        job = std::move(queue_.front());
        queue_.pop_front();
        waiting_.store(queue_.size() + (stopping_ ? 1 : 0), std::memory_order_release);
      }
      job();
    }
  }

  mutable std::mutex mutex_;
  std::condition_variable wake_;
  detail::RingQueue<Job> queue_;
  bool stopping_ = false;
  std::size_t limit_;
  std::size_t idle_ = 0;    ///< Without work, asleep or not.
  std::size_t looking_ = 0; ///< Of these, those in look_around().
  std::atomic<std::size_t> waiting_{0}; ///< Size of the queue, for them. Not 0 after shutdown().
  std::atomic<std::int64_t> busy_ns_{0};
  std::vector<Thread> workers_;
};

} // namespace qbuem
