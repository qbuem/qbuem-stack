#pragma once

/**
 * @file qbuem/pipeline/channel_wait.hpp
 * @brief How coroutines wait for a channel. Shared by all channels.
 * @ingroup qbuem_async_channel
 *
 * A sender that finds a channel full and a receiver that finds it empty put themselves in a list,
 * then look again. Whoever makes room or adds an item looks at the list afterwards. Both sides
 * do this with sequentially consistent operations, so at least one sees the other and no wake-up
 * is lost. When nobody waits this costs one load.
 *
 * A woken coroutine tries again on its own thread before it is resumed. If another was faster it
 * goes on waiting.
 */

#include <qbuem/common.hpp>
#include <qbuem/core/reactor.hpp>
#include <qbuem/core/task.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>

#if defined(__x86_64__) || defined(__i386__)
#include <immintrin.h>
#endif

namespace qbuem::detail {

inline void cpu_relax() noexcept {
#if defined(__x86_64__) || defined(__i386__)
  _mm_pause();
#elif defined(__aarch64__) || defined(__arm__)
  __asm__ __volatile__("yield");
#endif
}

/// Waiting for something that another thread is about to finish.
class Backoff {
public:
  void operator()() noexcept {
    if (++rounds_ < 64) cpu_relax();
    else std::this_thread::yield();
  }

private:
  int rounds_ = 0;
};

struct ChannelWaiter {
  std::coroutine_handle<> handle;
  Reactor *reactor = nullptr;
  ChannelWaiter *next = nullptr;
  void (*on_wake)(ChannelWaiter *) = nullptr;
};

/// First come, first served.
class WaitList {
public:
  /// Put it in the list, unless `is_over()` then. After that nothing may touch it on behalf of
  /// this call: without a reactor another thread may already have resumed and destroyed it.
  template <typename IsOver>
  bool add_unless(ChannelWaiter *w, IsOver is_over) noexcept {
    const std::lock_guard lock(mu_);
    count_.fetch_add(1, std::memory_order_seq_cst);
    if (is_over()) {
      count_.fetch_sub(1, std::memory_order_relaxed);
      return false;
    }
    w->next = nullptr;
    (last_ != nullptr ? last_->next : first_) = w;
    last_ = w;
    return true;
  }

  /// False if somebody has taken it out and will wake it.
  bool remove(ChannelWaiter *w) noexcept {
    const std::lock_guard lock(mu_);
    ChannelWaiter *before = nullptr;
    for (ChannelWaiter *p = first_; p != nullptr; before = p, p = p->next) {
      if (p != w) continue;
      (before != nullptr ? before->next : first_) = p->next;
      if (last_ == p) last_ = before;
      count_.fetch_sub(1, std::memory_order_relaxed);
      return true;
    }
    return false;
  }

  /// To be called after a sequentially consistent change of the channel.
  void wake_one() {
    if (count_.load(std::memory_order_seq_cst) != 0) [[unlikely]] wake_first();
  }

  // Under the lock, because the waiter may be destroyed as soon as nobody has it any more.
  static void post(ChannelWaiter *w) {
    w->reactor->post([w, r = w->reactor] {
      if (!r->was_cancelled(w)) w->on_wake(w);
    });
  }

  void wake_all() {
    ChannelWaiter *w = nullptr;
    {
      const std::lock_guard lock(mu_);
      w = std::exchange(first_, nullptr);
      last_ = nullptr;
      count_.store(0, std::memory_order_relaxed);
      ChannelWaiter **end = &w; // those without a reactor stay in the list, they are waited for
      while (*end != nullptr) {
        if ((*end)->reactor != nullptr) post(std::exchange(*end, (*end)->next));
        else end = &(*end)->next;
      }
    }
    while (w != nullptr) {
      ChannelWaiter *next = w->next; // it may be gone afterwards
      w->on_wake(w);
      w = next;
    }
  }

private:
  [[gnu::noinline]] void wake_first() {
    ChannelWaiter *w = nullptr;
    {
      const std::lock_guard lock(mu_);
      w = first_;
      if (w == nullptr) return;
      first_ = w->next;
      if (first_ == nullptr) last_ = nullptr;
      count_.fetch_sub(1, std::memory_order_relaxed);
      if (w->reactor != nullptr) return post(w);
    }
    w->on_wake(w);
  }

  std::atomic<uint32_t> count_{0};
  std::mutex mu_;
  ChannelWaiter *first_ = nullptr;
  ChannelWaiter *last_ = nullptr;
};

/**
 * The common part of the awaiters. `Derived` has
 *   bool attempt()        try it; true when there is a result
 *   bool worth_trying()   sequentially consistent look whether attempt() could succeed now
 *   WaitList &list()
 * and calls cancel() in its destructor.
 */
template <typename Derived>
struct ChannelAwaiter : ChannelWaiter {
  bool await_ready() { return self().attempt(); }

  bool await_suspend(std::coroutine_handle<> h) {
    handle = h;
    reactor = Reactor::current();
    on_wake = [](ChannelWaiter *w) {
      auto *me = static_cast<Derived *>(static_cast<ChannelAwaiter *>(w));
      if (me->attempt() || !me->park()) me->go_on();
    };
    is_waiting_ = reactor != nullptr; // else see add_unless()
    if (park()) return true;
    is_waiting_ = false;
    return false;
  }

protected:
  /// If the coroutine is destroyed while it waits, on the thread of its reactor.
  void cancel() noexcept {
    if (is_waiting_) [[unlikely]] take_back();
  }
  void go_on() {
    is_waiting_ = false;
    this->handle.resume(); // last
  }
  Derived &self() noexcept { return static_cast<Derived &>(*this); }

  /// False if there is a result after all.
  bool park() {
    Backoff wait;
    while (!self().list().add_unless(this, [this] { return self().worth_trying(); })) {
      if (self().attempt()) return false;
      wait(); // another thread has claimed a place and is still writing or reading it
    }
    return true;
  }

private:
  [[gnu::noinline]] void take_back() noexcept {
    if (self().list().remove(this)) return;
    // It has been chosen to be woken: that is on the way, and was meant for whoever is next now.
    this->reactor->cancel_posted(static_cast<ChannelWaiter *>(this));
    self().list().wake_one();
  }
  bool is_waiting_ = false;
};

/// Awaits `std::optional<T>`: an item, or nothing once the channel is closed and empty.
template <typename Channel>
class [[nodiscard]] ReceiveAwaiter : public ChannelAwaiter<ReceiveAwaiter<Channel>> {
public:
  using T = typename Channel::value_type;
  explicit ReceiveAwaiter(Channel &c) noexcept : channel_(&c) {}
  ~ReceiveAwaiter() { this->cancel(); }

  std::optional<T> await_resume() { return std::move(item_); }

  /// For code that wants a Task. This allocates; a plain `co_await` does not.
  operator Task<std::optional<T>>() && { // NOLINT(google-explicit-constructor)
    return [](Channel *c) -> Task<std::optional<T>> { co_return co_await ReceiveAwaiter(*c); }(channel_);
  }

  bool attempt() {
    item_ = channel_->try_recv();
    return item_.has_value() || channel_->is_drained();
  }
  [[nodiscard]] bool worth_trying() const noexcept { return channel_->may_receive(); }
  WaitList &list() noexcept { return channel_->receivers(); }

private:
  Channel *channel_;
  std::optional<T> item_;
};

/**
 * Awaits an item for a limited time: also nothing if the time is over; `Channel::is_closed()` and
 * the clock tell the difference. Without a reactor there is no timer and it waits for an item.
 */
template <typename Channel>
class [[nodiscard]] TimedReceiveAwaiter : public ChannelAwaiter<TimedReceiveAwaiter<Channel>> {
  using Base = ChannelAwaiter<TimedReceiveAwaiter<Channel>>;

public:
  using T = typename Channel::value_type;
  TimedReceiveAwaiter(Channel &c, std::chrono::steady_clock::time_point until) noexcept : channel_(&c), until_(until) {}
  ~TimedReceiveAwaiter() {
    if (timer_ != kNoTimer) (void)this->reactor->unregister_timer(timer_);
    this->cancel();
  }

  bool await_suspend(std::coroutine_handle<> h) {
    using namespace std::chrono;
    const auto left = ceil<milliseconds>(until_ - steady_clock::now()).count();
    if (left <= 0) return false;
    Reactor *r = Reactor::current();
    if (!Base::await_suspend(h)) return false;
    // What wakes this coroutine is run by this reactor, so not before it is back in its loop.
    if (r != nullptr) {
      if (auto id = r->register_timer(static_cast<int>(std::min<int64_t>(left, 1 << 30)), [this](int) { expire(); }))
        timer_ = *id;
    }
    return true;
  }

  std::optional<T> await_resume() {
    if (timer_ != kNoTimer) (void)this->reactor->unregister_timer(std::exchange(timer_, kNoTimer));
    return std::move(item_);
  }

  bool attempt() {
    item_ = channel_->try_recv();
    return item_.has_value() || expired_ || channel_->is_drained();
  }
  [[nodiscard]] bool worth_trying() const noexcept { return channel_->may_receive(); }
  WaitList &list() noexcept { return channel_->receivers(); }

private:
  static constexpr int kNoTimer = -1;

  void expire() {
    timer_ = kNoTimer;
    expired_ = true;
    if (channel_->receivers().remove(this)) this->go_on(); // else it is being woken anyway
  }

  Channel *channel_;
  std::chrono::steady_clock::time_point until_;
  std::optional<T> item_;
  int timer_ = kNoTimer;
  bool expired_ = false;
};

/// Counts coroutines that belong together, and lets others wait until all have ended.
class WorkerCount {
  struct [[nodiscard]] Idle : ChannelAwaiter<Idle> {
    WorkerCount *count;
    explicit Idle(WorkerCount &c) noexcept : count(&c) {}
    ~Idle() { this->cancel(); }
    void await_resume() const noexcept {}
    [[nodiscard]] bool attempt() const noexcept { return count->size() == 0; }
    [[nodiscard]] bool worth_trying() const noexcept { return count->size() == 0; }
    [[nodiscard]] WaitList &list() const noexcept { return count->waiting_; }
  };

public:
  void enter(size_t n = 1) noexcept { n_.fetch_add(n, std::memory_order_seq_cst); }
  /// Whatever owns this must survive the call: somebody may be waiting to destroy it.
  /// @returns true for the last one.
  bool leave() {
    if (n_.fetch_sub(1, std::memory_order_seq_cst) != 1) return false;
    waiting_.wake_all();
    return true;
  }
  /// `co_await` it.
  Idle idle() noexcept { return Idle(*this); }
  [[nodiscard]] size_t size() const noexcept { return n_.load(std::memory_order_seq_cst); }

private:
  std::atomic<size_t> n_{0};
  WaitList waiting_;
};

/// Awaits `Result<void>`: `errc::broken_pipe` if the channel is closed.
template <typename Channel>
class [[nodiscard]] SendAwaiter : public ChannelAwaiter<SendAwaiter<Channel>> {
public:
  using T = typename Channel::value_type;
  SendAwaiter(Channel &c, T item) : channel_(&c), item_(std::move(item)) {}
  ~SendAwaiter() { this->cancel(); }

  Result<void> await_resume() const { // NOLINT(modernize-use-nodiscard)
    if (!sent_) return std::unexpected(std::make_error_code(std::errc::broken_pipe));
    return {};
  }

  /// For code that wants a Task. This allocates; a plain `co_await` does not.
  operator Task<Result<void>>() && { // NOLINT(google-explicit-constructor)
    return [](Channel *c, T item) -> Task<Result<void>> {
      co_return co_await SendAwaiter(*c, std::move(item));
    }(channel_, std::move(item_));
  }

  bool attempt() {
    return attempt_once() || channel_->is_closed();
  }
  /// Send without waiting.
  bool attempt_once() { return sent_ = channel_->push(item_); }
  [[nodiscard]] bool worth_trying() const noexcept { return channel_->may_send(); }
  WaitList &list() noexcept { return channel_->senders(); }

private:
  Channel *channel_;
  T item_;
  bool sent_ = false;
};

} // namespace qbuem::detail
