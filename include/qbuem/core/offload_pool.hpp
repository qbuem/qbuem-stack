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
 * Going there and back costs two wake-ups of a thread, some 10 to 20 µs: not worth it for less
 * than about 50 µs of work.
 *
 * The coroutine may be destroyed while it waits. The function cannot be interrupted and runs to
 * its end; so it must not refer to variables of the coroutine then. Let it own what it needs.
 */

#include <qbuem/core/reactor.hpp>
#include <qbuem/core/thread.hpp>

#include <algorithm>
#include <condition_variable>
#include <coroutine>
#include <cstddef>
#include <deque>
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

/** @brief See the top of this file. May be used from any thread. Must outlive the reactors that wait for it. */
class OffloadPool {
  using Job = UniqueFunction<void()>;

public:
  /**
   * @param threads How many functions can run at the same time. For work that computes the number
   *        of processors (the default), for work that waits as many as you want to have waiting.
   */
  explicit OffloadPool(std::size_t threads = default_threads()) {
    workers_.reserve(std::max<std::size_t>(threads, 1));
    for (std::size_t i = 0; i < std::max<std::size_t>(threads, 1); ++i) workers_.emplace_back([this] { work(); });
  }
  ~OffloadPool() { shutdown(); }
  OffloadPool(const OffloadPool &) = delete;
  OffloadPool &operator=(const OffloadPool &) = delete;

  static std::size_t default_threads() noexcept { return std::max(1U, std::thread::hardware_concurrency()); }

  [[nodiscard]] std::size_t thread_count() const noexcept { return workers_.size(); }

  /** @brief Functions that wait for a thread. */
  [[nodiscard]] std::size_t queued() const {
    const std::scoped_lock lock(mutex_);
    return queue_.size();
  }

  /**
   * @brief Run `job` some time. It must not throw.
   * @returns false after `shutdown()`: it will not run.
   */
  bool submit(Job job) {
    {
      const std::scoped_lock lock(mutex_);
      if (stopping_) return false;
      queue_.push_back(std::move(job));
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

  public:
    Awaiter(OffloadPool &pool, F fn) : pool_(&pool), state_(std::make_shared<State>(std::move(fn))) {}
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
      const bool taken = pool_->submit([state, reactor = Reactor::current()]() mutable {
        state->call();
        if (reactor == nullptr) return state->waiter.resume();
        reactor->post([s = std::move(state)] {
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

  void work() {
    while (true) {
      Job job;
      {
        std::unique_lock lock(mutex_);
        wake_.wait(lock, [this] { return stopping_ || !queue_.empty(); });
        if (queue_.empty()) return;
        job = std::move(queue_.front());
        queue_.pop_front();
      }
      job();
    }
  }

  mutable std::mutex mutex_;
  std::condition_variable wake_;
  std::deque<Job> queue_;
  bool stopping_ = false;
  std::vector<Thread> workers_;
};

} // namespace qbuem
