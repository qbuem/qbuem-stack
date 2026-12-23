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

#include <atomic>
#include <coroutine>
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
  void add(ChannelWaiter *w) noexcept {
    const std::lock_guard lock(mu_);
    w->next = nullptr;
    (last_ != nullptr ? last_->next : first_) = w;
    last_ = w;
    count_.fetch_add(1, std::memory_order_seq_cst);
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

  void wake_all() {
    ChannelWaiter *w = nullptr;
    {
      const std::lock_guard lock(mu_);
      w = std::exchange(first_, nullptr);
      last_ = nullptr;
      count_.store(0, std::memory_order_relaxed);
    }
    while (w != nullptr) wake(std::exchange(w, w->next)); // it may be gone afterwards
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
    }
    wake(w);
  }

  static void wake(ChannelWaiter *w) {
    if (Reactor *r = w->reactor) r->post([w] { w->on_wake(w); });
    else w->on_wake(w);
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
 */
template <typename Derived>
struct ChannelAwaiter : ChannelWaiter {
  bool await_ready() { return self().attempt(); }

  bool await_suspend(std::coroutine_handle<> h) {
    handle = h;
    reactor = Reactor::current();
    on_wake = [](ChannelWaiter *w) {
      auto *me = static_cast<Derived *>(static_cast<ChannelAwaiter *>(w));
      if (me->attempt() || !me->park()) me->handle.resume();
    };
    return park();
  }

private:
  Derived &self() noexcept { return static_cast<Derived &>(*this); }

  /// False if there is a result after all.
  bool park() {
    Backoff wait;
    for (;;) {
      self().list().add(this);
      // From here on somebody may wake it. With a reactor that happens on this thread, later.
      if (!self().worth_trying() || !self().list().remove(this)) return true;
      if (self().attempt()) return false;
      wait(); // another thread has claimed a place and is still writing or reading it
    }
  }
};

/// Awaits `std::optional<T>`: an item, or nothing once the channel is closed and empty.
template <typename Channel>
class [[nodiscard]] ReceiveAwaiter : public ChannelAwaiter<ReceiveAwaiter<Channel>> {
public:
  using T = typename Channel::value_type;
  explicit ReceiveAwaiter(Channel &c) noexcept : channel_(&c) {}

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

/// Awaits `Result<void>`: `errc::broken_pipe` if the channel is closed.
template <typename Channel>
class [[nodiscard]] SendAwaiter : public ChannelAwaiter<SendAwaiter<Channel>> {
public:
  using T = typename Channel::value_type;
  SendAwaiter(Channel &c, T item) : channel_(&c), item_(std::move(item)) {}

  Result<void> await_resume() const {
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
    sent_ = channel_->push(item_);
    return sent_ || channel_->is_closed();
  }
  [[nodiscard]] bool worth_trying() const noexcept { return channel_->may_send(); }
  WaitList &list() noexcept { return channel_->senders(); }

private:
  Channel *channel_;
  T item_;
  bool sent_ = false;
};

} // namespace qbuem::detail
