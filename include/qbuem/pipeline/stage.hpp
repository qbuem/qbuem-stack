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
#include <qbuem/pipeline/action_env.hpp>
#include <qbuem/pipeline/async_channel.hpp>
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
class NoResult final : public std::error_category {
public:
  [[nodiscard]] const char *name() const noexcept override { return "qbuem.no_result"; }
  [[nodiscard]] std::string message(int /*value*/) const override { return "nothing to pass on"; }
};
} // namespace detail

/**
 * @brief What a stage gives when it has nothing to pass on for this item: `return no_result();`
 *
 * The item ends here. That is not a failure, so `on_error` does not hear of it. For a function that gives a `Result`, or a
 * `Task` of one, in any kind of pipeline.
 */
[[nodiscard]] inline std::unexpected<std::error_code> no_result() noexcept {
  static const detail::NoResult kind;
  return std::unexpected(std::error_code(1, kind));
}
/// Is it what a stage says that has no result for this item? Not an error.
[[nodiscard]] inline bool is_no_result(const std::error_code &e) noexcept { return e.value() == 1 && e.category() == no_result().error().category(); }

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

/// Send all of a group. False if nobody wants them any more; then those that are left are gone.
template <typename T, size_t N>
Step<bool> hand_on(ItemChannel<T> &out, Group<ContextualItem<T>, N> &items) {
  items.drop(out.send_batch(items.items()));
  if (items.empty()) return true;
  return [](ItemChannel<T> &to, Group<ContextualItem<T>, N> &rest) -> Task<bool> {
    while (!rest.empty()) {
      if (!co_await to.send(rest.pop())) {
        rest.drop(rest.size());
        co_return false;
      }
      rest.drop(to.send_batch(rest.items()));
    }
    co_return true;
  }(out, items);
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
