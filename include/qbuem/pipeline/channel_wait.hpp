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

struct ChannelWaiter : Reactor::Soon {
  std::coroutine_handle<> handle;
  Reactor *reactor = nullptr;
  ChannelWaiter *next = nullptr;
  void (*on_wake)(ChannelWaiter *) = nullptr;

  ChannelWaiter() noexcept {
    run_ = [](Soon *s) {
      auto *w = static_cast<ChannelWaiter *>(s);
      w->on_wake(w);
    };
  }
};

/**
 * First come, first served.
 *
 * Mostly nobody waits, or one. That one is in `first_`, without a lock. A list has the others, and
 * those without a reactor.
 */
class WaitList {
public:
  /// Put it in the list, unless `is_over()` then. After that nothing may touch it on behalf of
  /// this call: without a reactor another thread may already have resumed and destroyed it.
  template <typename IsOver>
  bool add_unless(ChannelWaiter *w, IsOver is_over) noexcept {
    // With a reactor it is resumed by this thread, so not before this is over.
    if (w->reactor != nullptr && more_.load(std::memory_order_seq_cst) == 0) {
      ChannelWaiter *nobody = nullptr;
      if (first_.compare_exchange_strong(nobody, w, std::memory_order_seq_cst)) {
        if (!is_over()) return true;
        ChannelWaiter *me = w;
        return !first_.compare_exchange_strong(me, nullptr, std::memory_order_seq_cst); // if not, it is being woken
      }
    }
    const std::lock_guard lock(mu_);
    more_.fetch_add(1, std::memory_order_seq_cst);
    if (is_over()) {
      more_.fetch_sub(1, std::memory_order_relaxed);
      return false;
    }
    w->next = nullptr;
    (list_last_ != nullptr ? list_last_->next : list_) = w;
    list_last_ = w;
    return true;
  }

  /// False if somebody has taken it out and will wake it.
  bool remove(ChannelWaiter *w) noexcept {
    ChannelWaiter *me = w;
    if (first_.compare_exchange_strong(me, nullptr, std::memory_order_seq_cst)) return true;
    // Whoever is waking it may still have to read which reactor it belongs to.
    for (Backoff wait; me == taking(); me = first_.load(std::memory_order_acquire)) wait();
    const std::lock_guard lock(mu_);
    ChannelWaiter *before = nullptr;
    for (ChannelWaiter *p = list_; p != nullptr; before = p, p = p->next) {
      if (p != w) continue;
      (before != nullptr ? before->next : list_) = p->next;
      if (list_last_ == p) list_last_ = before;
      more_.fetch_sub(1, std::memory_order_relaxed);
      return true;
    }
    return false;
  }

  /// To be called after a sequentially consistent change of the channel.
  void wake_one() {
    if (somebody_waits()) wake_first();
  }
  /// The two halves of wake_one(), for what can be done in between. The first one may come between
  /// the claim of a place and the write to it: who sees the claim does not go to sleep.
  [[nodiscard]] bool somebody_waits() const noexcept {
    return first_.load(std::memory_order_seq_cst) != nullptr || more_.load(std::memory_order_seq_cst) != 0;
  }
  [[gnu::noinline]] void wake_first() {
    if (wake_single() || more_.load(std::memory_order_seq_cst) == 0) return;
    ChannelWaiter *w = nullptr;
    {
      const std::lock_guard lock(mu_);
      w = list_;
      if (w == nullptr) return;
      list_ = w->next;
      if (list_ == nullptr) list_last_ = nullptr;
      more_.fetch_sub(1, std::memory_order_relaxed);
      if (w->reactor != nullptr) return post(w);
    }
    w->on_wake(w);
  }

  /// The same, for `n` items or places.
  void wake(size_t n) {
    for (; n != 0 && somebody_waits(); --n) wake_first();
  }

  void wake_all() {
    (void)wake_single();
    ChannelWaiter *w = nullptr;
    {
      const std::lock_guard lock(mu_);
      w = std::exchange(list_, nullptr);
      list_last_ = nullptr;
      more_.store(0, std::memory_order_relaxed);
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

  /// Does another thread change the channel? As far as is known: from the last one that had to wake somebody.
  [[nodiscard]] bool is_woken_from_afar() const noexcept { return from_afar_.load(std::memory_order_relaxed); }

private:
  /// Instead of a waiter in `first_`: somebody is waking the one that was there.
  static ChannelWaiter *taking() noexcept {
    alignas(ChannelWaiter) static constinit std::byte nobody{};
    return reinterpret_cast<ChannelWaiter *>(&nobody);
  }
  /// While `first_` is taking() or the lock is held: the waiter may be destroyed as soon as nobody
  /// has it any more, see remove().
  void post(ChannelWaiter *w) {
    const bool afar = w->reactor != Reactor::current();
    if (from_afar_.load(std::memory_order_relaxed) != afar) from_afar_.store(afar, std::memory_order_relaxed);
    if (afar) w->reactor->run_soon_from_any(w);
    else w->reactor->run_soon(w);
  }

  bool wake_single() {
    ChannelWaiter *w = first_.load(std::memory_order_relaxed);
    if (w == nullptr || w == taking() || !first_.compare_exchange_strong(w, taking(), std::memory_order_acq_rel)) return false;
    post(w);
    first_.store(nullptr, std::memory_order_release);
    return true;
  }
  std::atomic<ChannelWaiter *> first_{nullptr};
  std::atomic<uint32_t> more_{0}; ///< How many are in the list.
  std::atomic<bool> from_afar_{false};
  std::mutex mu_;
  ChannelWaiter *list_ = nullptr;
  ChannelWaiter *list_last_ = nullptr;
};

/**
 * The common part of the awaiters. `Derived` has
 *   bool attempt()        try it; true when there is a result
 *   bool glance()         a cheap look for the same, that may miss something, like the end
 *   bool worth_trying()   sequentially consistent look whether attempt() could succeed now
 *   WaitList &list()
 *   bool turn_is_over()   see Pace
 * and calls cancel() in its destructor.
 */
template <typename Derived>
struct ChannelAwaiter : ChannelWaiter, private Reactor::Poller {
  bool await_ready() {
    return !self().turn_is_over() && self().attempt();
  }

  bool await_suspend(std::coroutine_handle<> h) {
    handle = h;
    reactor = Reactor::current();
    on_wake = [](ChannelWaiter *w) {
      auto *me = static_cast<Derived *>(static_cast<ChannelAwaiter *>(w));
      if (me->attempt()) return me->go_on();
      me->state_ = State::Waiting;
      if (!me->park()) me->go_on();
    };
    if (reactor != nullptr && self().turn_is_over()) [[unlikely]] { // the others first, whether there is something or not
      state_ = State::Found;
      reactor->run_next_turn(this);
      return true;
    }
    if (reactor != nullptr && self().list().is_woken_from_afar() && reactor->prefers_to_look()) {
      state_ = State::Looking;
      reactor->add_poller(this);
      return true;
    }
    if (reactor != nullptr) state_ = State::Waiting; // else see add_unless()
    if (park()) return true;
    state_ = State::Idle;
    return false;
  }

protected:
  /// If the coroutine is destroyed while it waits, on the thread of its reactor.
  void cancel() noexcept {
    if (state_ != State::Idle) [[unlikely]] take_back();
  }
  void go_on() {
    state_ = State::Idle;
    this->handle.resume(); // last
  }
  /// Stop waiting, on the thread of the reactor. False if it is going on already.
  bool give_up() noexcept {
    if (state_ == State::Waiting) return self().list().remove(this);
    if (state_ != State::Looking) return false;
    this->reactor->remove_poller(this);
    return true;
  }
  /// Do not wait, but take what is there. @returns false
  bool too_late() {
    state_ = State::Idle;
    (void)self().attempt();
    return false;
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
  // The reactor polls: it looks at the channel, and nobody has to wake it.
  bool look() final {
    if (!((++looks_ & 15U) == 0 ? self().worth_trying() : self().glance())) return false;
    found();
    return true;
  }
  void before_sleep() final { // and be woken by others from now on
    state_ = State::Waiting;
    if (!self().list().add_unless(this, [this] { return self().worth_trying(); })) found();
  }
  void found() {
    state_ = State::Found; // but not taken: the coroutine may be destroyed before it goes on
    this->reactor->run_soon(this);
  }

  [[gnu::noinline]] void take_back() noexcept {
    if (state_ == State::Found) return this->reactor->cancel_soon(this);
    if (give_up()) return;
    // It has been chosen to be woken: that is on the way, and was meant for whoever is next now.
    this->reactor->cancel_soon(this);
    self().list().wake_one();
  }
  enum class State : uint8_t {
    Idle,
    Waiting, ///< In the channel's list, or about to be woken.
    Looking, ///< Asked by the reactor.
    Found,   ///< There was something, or this thread has gone on for long enough: it will be tried soon.
  } state_ = State::Idle;
  uint8_t looks_ = 0;
};

/// Awaits `std::optional<T>`: an item, or nothing once the channel is closed and empty.
template <typename Channel>
class [[nodiscard]] ReceiveAwaiter : public ChannelAwaiter<ReceiveAwaiter<Channel>> {
public:
  using T = typename Channel::value_type;
  explicit ReceiveAwaiter(Channel &c) noexcept : channel_(&c) {}
  bool await_suspend(std::coroutine_handle<> h) {
    has_waited_ = true;
    return ChannelAwaiter<ReceiveAwaiter>::await_suspend(h);
  }
  /// False if the item was there already, so that there may be more.
  [[nodiscard]] bool has_waited() const noexcept { return has_waited_; }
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
  [[nodiscard]] bool glance() const noexcept { return channel_->next_is_there(); }
  [[nodiscard]] bool worth_trying() const noexcept { return channel_->may_receive(); }
  WaitList &list() noexcept { return channel_->receivers(); }
  bool turn_is_over() noexcept { return channel_->receiver_goes_on_too_long(); }

private:
  Channel *channel_;
  std::optional<T> item_;
  bool has_waited_ = false;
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
    const nanoseconds left = until_ - steady_clock::now();
    if (left.count() <= 0) return this->too_late();
    Reactor *r = Reactor::current();
    if (!Base::await_suspend(h)) return false;
    // What wakes this coroutine is run by this reactor, so not before it is back in its loop.
    if (r != nullptr) {
      if (auto id = r->register_timer(left, [this](int) { expire(); }))
        timer_ = *id;
    }
    return true;
  }

  /// For code that wants a Task. This allocates; a plain `co_await` does not.
  operator Task<std::optional<T>>() && { // NOLINT(google-explicit-constructor)
    return [](Channel *c, std::chrono::steady_clock::time_point until) -> Task<std::optional<T>> {
      co_return co_await TimedReceiveAwaiter(*c, until);
    }(channel_, until_);
  }

  std::optional<T> await_resume() {
    if (timer_ != kNoTimer) (void)this->reactor->unregister_timer(std::exchange(timer_, kNoTimer));
    return std::move(item_);
  }

  bool attempt() {
    item_ = channel_->try_recv();
    return item_.has_value() || expired_ || channel_->is_drained();
  }
  [[nodiscard]] bool glance() const noexcept { return channel_->next_is_there(); }
  [[nodiscard]] bool worth_trying() const noexcept { return channel_->may_receive(); }
  WaitList &list() noexcept { return channel_->receivers(); }
  bool turn_is_over() noexcept { return channel_->receiver_goes_on_too_long(); }

private:
  static constexpr int kNoTimer = -1;

  void expire() {
    timer_ = kNoTimer;
    expired_ = true;
    if (this->give_up()) this->go_on(); // else it is being woken anyway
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
    [[nodiscard]] bool glance() const noexcept { return attempt(); }
    [[nodiscard]] bool worth_trying() const noexcept { return count->size() == 0; }
    [[nodiscard]] WaitList &list() const noexcept { return count->waiting_; }
    static bool turn_is_over() noexcept { return false; } // that is no loop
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
  /// Without an order between this and anything else, for a look at every item.
  [[nodiscard]] size_t size_approx() const noexcept { return n_.load(std::memory_order_relaxed); }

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
  [[nodiscard]] bool glance() const noexcept { return channel_->next_is_free(); }
  WaitList &list() noexcept { return channel_->senders(); }
  bool turn_is_over() noexcept { return channel_->sender_goes_on_too_long(); }

private:
  Channel *channel_;
  T item_;
  bool sent_ = false;
};

} // namespace qbuem::detail
