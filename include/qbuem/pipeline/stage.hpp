#pragma once

/**
 * @file qbuem/pipeline/stage.hpp
 * @brief What all stages of a pipeline have in common: an input channel, workers, an end.
 * @ingroup qbuem_pipeline
 */

#include <qbuem/common.hpp>
#include <qbuem/core/cancel.hpp>
#include <qbuem/core/dispatcher.hpp>
#include <qbuem/core/task.hpp>
#include <qbuem/core/ticks.hpp>
#include <qbuem/core/time_source.hpp>
#include <qbuem/pipeline/concepts.hpp>
#include <qbuem/pipeline/action_env.hpp>
#include <qbuem/channel/async_channel.hpp>
#include <qbuem/pipeline/context.hpp>
#include <qbuem/pipeline/service_registry.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <exception>
#include <functional>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <system_error>
#include <utility>

namespace qbuem {

/// Called when a stage's function failed and the item is lost.
using ItemErrorFn = std::function<void(std::error_code, const Context &)>;

namespace detail {

template <typename T>
using ItemChannel = AsyncChannel<ContextualItem<T>>;

/// AsyncChannel::recv_until() by a clock that a test moves. It looks once per millisecond.
template <typename Channel>
Task<std::optional<typename Channel::value_type>> recv_until(Channel &from, TimeSource &time, TimeSource::TimePoint until) {
  for (;;) {
    const bool is_last = from.is_closed() || time.now() >= until;
    if (auto item = from.try_recv(); item || is_last) co_return item;
    (void)co_await with_timeout(time.sleep_until(until), std::chrono::milliseconds(1));
  }
}

/// Asks to stop when another does. Workers copy their token for every item; with one of its own
/// each they do not fight for a single reference count.
class OwnStop {
public:
  explicit OwnStop(const std::stop_token &shared) noexcept : source_(make()), forward_(shared, Forward{this}), shared_(shared) {}
  OwnStop(const OwnStop &) = delete;
  OwnStop &operator=(const OwnStop &) = delete;
  /// The shared one if there is no memory for another.
  [[nodiscard]] std::stop_token token() const noexcept { return source_.stop_possible() ? source_.get_token() : shared_; }

private:
  static std::stop_source make() noexcept {
    try {
      return std::stop_source();
    } catch (const std::bad_alloc &) {
      return std::stop_source(std::nostopstate);
    }
  }
  struct Forward {
    OwnStop *self;
    void operator()() const noexcept { self->source_.request_stop(); }
  };
  std::stop_source source_;
  std::stop_callback<Forward> forward_;
  std::stop_token shared_;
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

  void enter(size_t n = 1) noexcept {
    active_.fetch_add(n, std::memory_order_relaxed);
    workers.enter(n);
  }
  /// For a worker that ends. The last one closes the output, before anybody hears that it is gone.
  void leave() {
    if (active_.fetch_sub(1, std::memory_order_acq_rel) == 1 && out) out->close();
    workers.leave();
  }
  /// Start `n` workers, `make(i)` gives one. If one cannot be started those that are missing do not count, and it throws.
  template <typename F>
  void start_workers(Dispatcher &dispatcher, size_t n, F make) {
    enter(n); // all of them before the first can leave
    size_t i = 0;
    try {
      for (; i < n; ++i) dispatcher.spawn(make(i));
    } catch (...) {
      for (; i < n; ++i) leave();
      throw;
    }
  }

private:
  std::atomic<size_t> active_{0};
};

/// Items in the hands of a worker, first in, first out. It is empty before anything is put in again.
template <typename T, size_t N>
class Group {
public:
  Group() = default;
  Group(const Group &) = delete;
  Group &operator=(const Group &) = delete;
  ~Group() { drop(size()); }

  [[nodiscard]] bool empty() const noexcept { return first_ == last_; }
  [[nodiscard]] size_t size() const noexcept { return last_ - first_; }
  [[nodiscard]] std::span<T> items() noexcept { return {at(first_), size()}; }
  void push(T &&item) noexcept {
    ::new (static_cast<void *>(memory_.data() + last_ * sizeof(T))) T(std::move(item));
    ++last_;
  }
  T pop() noexcept {
    T item(std::move(*at(first_)));
    drop(1);
    return item;
  }
  void drop(size_t n) noexcept {
    for (; n > 0; --n) std::destroy_at(at(first_++));
    if (empty()) first_ = last_ = 0;
  }

private:
  [[nodiscard]] T *at(size_t i) noexcept { return std::launder(reinterpret_cast<T *>(memory_.data() + i * sizeof(T))); }
  alignas(T) std::array<std::byte, N * sizeof(T)> memory_; // NOLINT(cppcoreguidelines-pro-type-member-init)
  size_t first_ = 0;
  size_t last_ = 0;
};
/// What it throws is reported, and does not stop the stage.
inline void tell(const ItemErrorFn &on_error, const std::error_code &error, const Context &ctx) noexcept {
  if (on_error && !is_no_result(error)) (void)guarded([&] { on_error(error, ctx); });
}

/// The largest group of such items: they lie in the frame of the worker.
template <typename T>
inline constexpr size_t kGroup = std::clamp<size_t>(1024 / sizeof(T), 1, 16);

/**
 * How many items a worker takes at once, and hands on at once.
 *
 * That saves most of the cost of a channel between two threads, but the first result waits for the last. So groups
 * grow only as long as a whole one takes less than a microsecond, shrink if it takes more than four, and there are none
 * for a while if two items are too much already. An item that comes alone never waits: there is nothing to wait for.
 */
class GroupPace {
public:
  explicit GroupPace(size_t most) noexcept : most_(most) {}

  /// How many to take besides the one that has come.
  [[nodiscard]] size_t others() noexcept {
    if (most_ < 2) return 0;
    if (pause_ == 0) return size_ - 1;
    --pause_;
    return 0;
  }
  void begin(size_t others) noexcept {
    is_full_ = others != 0 && others + 1 == size_;
    if (is_full_) began_ = Ticks::now();
  }
  void end() noexcept {
    if (!std::exchange(is_full_, false)) return;
    const uint64_t ns = Ticks::rough_ns(Ticks::now() - began_);
    if (ns < 1'000) size_ = std::min(size_ * 2, most_);
    else if (ns > 4'000 && size_ > 2) size_ = std::max<size_t>(size_ / 2, 2);
    else if (ns > 4'000) pause_ = 64;
  }

private:
  size_t most_;
  size_t size_ = 2;
  size_t pause_ = 0;
  bool is_full_ = false;
  uint64_t began_ = 0;
};

/**
 * Send as many of a group as there is room for. True if some are left: then wait with the first of them, and call it again.
 * A loop in the worker and no coroutine of its own, because that would need memory, and without it the items would be lost:
 *
 *     while (some_are_left(out, items))
 *       if (!co_await out.send(items.pop())) items.drop(items.size()); // nobody wants them any more
 */
template <typename T, size_t N>
[[nodiscard]] bool some_are_left(ItemChannel<T> &out, Group<ContextualItem<T>, N> &items) {
  if (items.empty()) return false;
  items.drop(out.send_batch(items.items()));
  return !items.empty();
}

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
    if (state_ && state_->in) stop(*state_); // none if the constructor of the stage has thrown
  }

  [[nodiscard]] std::shared_ptr<ItemChannel<In>> input() const { return state_->in; }
  /// Null if there is none.
  [[nodiscard]] std::shared_ptr<ItemChannel<Out>> output() const { return state_->out; }

protected:
  explicit StageHandle(std::shared_ptr<State> state) : state_(std::move(state)) {}
  /// For start(), before the first worker: if `dispatcher` goes first, it stops this.
  void runs_on(Dispatcher &dispatcher) {
    dispatcher.stop_at_end(state_, [](void *state) { stop(*static_cast<State *>(state)); });
  }

  std::shared_ptr<State> state_;

private:
  static void stop(State &st) noexcept {
    st.stop.request_stop();
    st.in->close();
  }
  static Task<void> drain(std::shared_ptr<State> st) {
    st->in->close();
    co_await st->workers.idle();
    if (st->out) st->out->close(); // it may never have been started
  }
};

} // namespace detail
} // namespace qbuem
