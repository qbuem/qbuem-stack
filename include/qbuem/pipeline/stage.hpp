#pragma once

/**
 * @file qbuem/pipeline/stage.hpp
 * @brief What all stages of a pipeline have in common: an input channel, workers, an end.
 * @ingroup qbuem_pipeline
 */

#include <qbuem/common.hpp>
#include <qbuem/core/dispatcher.hpp>
#include <qbuem/core/task.hpp>
#include <qbuem/pipeline/action_env.hpp>
#include <qbuem/pipeline/async_channel.hpp>
#include <qbuem/pipeline/context.hpp>
#include <qbuem/pipeline/service_registry.hpp>

#include <atomic>
#include <cstddef>
#include <exception>
#include <functional>
#include <memory>
#include <new>
#include <stop_token>
#include <system_error>
#include <utility>

namespace qbuem {

/// Called when a stage's function failed and the item is lost.
using ItemErrorFn = std::function<void(std::error_code, const Context &)>;

namespace detail {

template <typename T>
using ItemChannel = AsyncChannel<ContextualItem<T>>;

/// What an exception thrown by a stage's function is reported as.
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

/// Asks to stop when another does. Workers copy their token for every item; with one of its own
/// each they do not fight for a single reference count.
class OwnStop {
public:
  explicit OwnStop(const std::stop_token &shared) : forward_(shared, Forward{this}) {}
  OwnStop(const OwnStop &) = delete;
  OwnStop &operator=(const OwnStop &) = delete;
  [[nodiscard]] std::stop_token token() const noexcept { return source_.get_token(); }

private:
  struct Forward {
    OwnStop *self;
    void operator()() const noexcept { self->source_.request_stop(); }
  };
  std::stop_source source_;
  std::stop_callback<Forward> forward_;
};

/**
 * Shared by a stage and its workers, so it lives until both are gone.
 */
template <typename In, typename Out>
struct StageState {
  std::shared_ptr<ItemChannel<In>> in;
  std::shared_ptr<ItemChannel<Out>> out; ///< Null: results are thrown away.
  std::stop_source stop;
  WorkerCount workers;

  void enter() noexcept {
    active_.fetch_add(1, std::memory_order_relaxed);
    workers.enter();
  }
  /// For a worker that ends. The last one closes the output, before anybody hears that it is gone.
  void leave() {
    if (active_.fetch_sub(1, std::memory_order_acq_rel) == 1 && out) out->close();
    workers.leave();
  }

private:
  std::atomic<size_t> active_{0};
};

/// The part of the interface that is the same for all stages.
template <typename State, typename In, typename Out>
class StageHandle {
public:
  StageHandle(const StageHandle &) = delete;
  StageHandle &operator=(const StageHandle &) = delete;
  StageHandle(StageHandle &&) noexcept = default;
  StageHandle &operator=(StageHandle &&o) noexcept {
    if (this != &o) {
      stop();
      state_ = std::move(o.state_);
    }
    return *this;
  }
  /// Stops it. Call drain() before if what it has received shall be finished.
  ~StageHandle() { stop(); }

  /// `co_await` gives `Result<void>`: an error after drain() or stop(). Waits while the input is full.
  [[nodiscard]] SendAwaiter<ItemChannel<In>> push(In item, Context ctx = {}) {
    return state_->in->send(ContextualItem<In>{std::move(item), std::move(ctx)});
  }
  /// False if the input is full or closed.
  bool try_push(In item, Context ctx = {}) {
    return state_->in->try_send(ContextualItem<In>{std::move(item), std::move(ctx)});
  }

  /**
   * @brief No more input. Waits until everything received has been processed, then the output is closed.
   *
   * Somebody has to take the results out of the output meanwhile, if there are more than fit.
   */
  Task<void> drain() { return drain(state_); }

  /// No more input, and what has not been started is thrown away. Does not wait.
  void stop() noexcept {
    if (!state_) return;
    state_->stop.request_stop();
    state_->in->close();
  }

  [[nodiscard]] std::shared_ptr<ItemChannel<In>> input() const { return state_->in; }
  /// Null if there is none.
  [[nodiscard]] std::shared_ptr<ItemChannel<Out>> output() const { return state_->out; }

protected:
  explicit StageHandle(std::shared_ptr<State> state) : state_(std::move(state)) {}

  std::shared_ptr<State> state_;

private:
  static Task<void> drain(std::shared_ptr<State> st) {
    st->in->close();
    co_await st->workers.idle();
    if (st->out) st->out->close(); // it may never have been started
  }
};

} // namespace detail
} // namespace qbuem
