#pragma once

/**
 * @file qbuem/pipeline/async_channel.hpp
 * @brief A bounded queue between coroutines, for any number of senders and receivers.
 * @defgroup qbuem_async_channel AsyncChannel
 * @ingroup qbuem_pipeline
 *
 * The queue is Dmitry Vyukov's ring buffer. A sender or receiver claims a place with one
 * compare-and-swap; it never takes a lock unless somebody has to wait or be woken.
 *
 * @code
 * AsyncChannel<int> chan(1024);
 * co_await chan.send(42);                          // waits while the channel is full
 * while (auto item = co_await chan.recv()) { ... } // until it is closed and empty
 * @endcode
 *
 * Coroutines are resumed on the reactor they waited on. The channel has to outlive them. What
 * waits without a reactor is resumed on the thread that wakes it.
 * @{
 */

#include <qbuem/core/cpu_hints.hpp>
#include <qbuem/common.hpp>
#include <qbuem/pipeline/channel_wait.hpp>

#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <type_traits>
#include <utility>

#if defined(__SANITIZE_THREAD__)
#  define QBUEM_RING_TSAN 1
#elif defined(__has_feature)
#  if __has_feature(thread_sanitizer)
#    define QBUEM_RING_TSAN 1
#  endif
#endif

namespace qbuem {

namespace detail {

/// The ring buffer, without waiting. The highest bit of the tail says that it is closed.
template <typename T>
class MpmcRing {
  static_assert(std::is_nothrow_move_constructible_v<T>, "an exception would leave a hole in the queue");

  struct Nothing {
    void operator()() const noexcept {}
  };

public:
  explicit MpmcRing(size_t capacity)
      : mask_(std::bit_ceil(std::max(capacity, size_t{2})) - 1), slots_(std::make_unique<Slot[]>(mask_ + 1)) {
    for (size_t i = 0; i <= mask_; ++i) slots_[i].sequence.store(i, std::memory_order_relaxed);
  }
  ~MpmcRing() {
    while (pop()) {}
  }
  MpmcRing(const MpmcRing &) = delete;
  MpmcRing &operator=(const MpmcRing &) = delete;

  // All four call `claimed()` when they have moved their end and before they touch the slots. To look
  // at something of another CPU only after that would mean to wait until the slot has come from there.

  /// `value` is left alone if this fails.
  template <typename Claimed = Nothing>
  bool push(T &value, Claimed claimed = {}) {
    uint64_t pos = tail_.load(std::memory_order_relaxed);
    for (;;) {
      if ((pos & kClosed) != 0) [[unlikely]] return false;
      Slot &slot = slots_[pos & mask_];
      const auto ahead = static_cast<int64_t>(slot.sequence.load(std::memory_order_acquire) - pos);
      if (ahead == 0) {
        if (claim(tail_, pos, 1)) {
          claimed();
          ::new (static_cast<void *>(slot.storage)) T(std::move(value));
          slot.sequence.store(pos + 1, std::memory_order_release);
          return true;
        }
      } else if (ahead < 0) {
        return false;
      } else {
        pos = tail_.load(std::memory_order_relaxed);
      }
    }
  }

  template <typename Claimed = Nothing>
  std::optional<T> pop(Claimed claimed = {}) {
    uint64_t pos = head_.load(std::memory_order_relaxed);
    for (;;) {
      Slot &slot = slots_[pos & mask_];
      const auto ahead = static_cast<int64_t>(slot.sequence.load(std::memory_order_acquire) - (pos + 1));
      if (ahead == 0) {
        if (claim(head_, pos, 1)) {
          claimed();
          T *item = std::launder(reinterpret_cast<T *>(slot.storage));
          std::optional<T> out(std::move(*item));
          item->~T();
          slot.sequence.store(pos + mask_ + 1, std::memory_order_release);
          return out;
        }
      } else if (ahead < 0) {
        return std::nullopt;
      } else {
        pos = head_.load(std::memory_order_relaxed);
      }
    }
  }

  /// Up to `items.size()`, claimed together. @returns How many of the first have been moved.
  template <typename Claimed = Nothing>
  size_t push(std::span<T> items, Claimed claimed = {}) {
    uint64_t pos = tail_.load(std::memory_order_relaxed);
    for (;;) {
      if ((pos & kClosed) != 0) [[unlikely]] return 0;
      const size_t n = ready(pos, 0, items.size());
      if (n == 0) {
        const uint64_t now = tail_.load(std::memory_order_relaxed);
        if (now == pos) return 0;
        pos = now;
      } else if (claim(tail_, pos, n)) {
        claimed();
        for (size_t i = 0; i < n; ++i) {
          Slot &slot = slots_[(pos + i) & mask_];
          ::new (static_cast<void *>(slot.storage)) T(std::move(items[i]));
          slot.sequence.store(pos + i + 1, std::memory_order_release);
        }
        return n;
      }
    }
  }
  template <typename Claimed = Nothing>
  size_t pop(std::span<T> out, Claimed claimed = {}) {
    static_assert(std::is_nothrow_move_assignable_v<T>, "an exception would leave items that nobody gets");
    uint64_t pos = head_.load(std::memory_order_relaxed);
    for (;;) {
      const size_t n = ready(pos, 1, out.size());
      if (n == 0) {
        const uint64_t now = head_.load(std::memory_order_relaxed);
        if (now == pos) return 0;
        pos = now;
      } else if (claim(head_, pos, n)) {
        claimed();
        for (size_t i = 0; i < n; ++i) {
          Slot &slot = slots_[(pos + i) & mask_];
          T *item = std::launder(reinterpret_cast<T *>(slot.storage));
          out[i] = std::move(*item);
          item->~T();
          slot.sequence.store(pos + i + mask_ + 1, std::memory_order_release);
        }
        return n;
      }
    }
  }

  /// Up to `most`, claimed together. `take(T &&)` gets one after the other, and must not throw.
  template <typename Take, typename Claimed>
  size_t pop_each(size_t most, Take &take, Claimed claimed) {
    uint64_t pos = head_.load(std::memory_order_relaxed);
    for (;;) {
      const size_t n = ready(pos, 1, most);
      if (n == 0) {
        const uint64_t now = head_.load(std::memory_order_relaxed);
        if (now == pos) return 0;
        pos = now;
      } else if (claim(head_, pos, n)) {
        claimed();
        for (size_t i = 0; i < n; ++i) {
          Slot &slot = slots_[(pos + i) & mask_];
          T *item = std::launder(reinterpret_cast<T *>(slot.storage));
          take(std::move(*item));
          item->~T();
          slot.sequence.store(pos + i + mask_ + 1, std::memory_order_release);
        }
        return n;
      }
    }
  }

  /// No push succeeds afterwards. False if it was closed already.
  bool close() noexcept { return (tail_.fetch_or(kClosed, std::memory_order_seq_cst) & kClosed) == 0; }

  [[nodiscard]] bool is_closed() const noexcept { return (tail_.load(std::memory_order_seq_cst) & kClosed) != 0; }
  /// Closed, and everything has been received.
  [[nodiscard]] bool is_drained() const noexcept {
    const uint64_t head = head_.load(std::memory_order_seq_cst);
    return tail_.load(std::memory_order_seq_cst) == (head | kClosed);
  }
  /// Is something claimed that has not been received? Not necessarily written yet.
  [[nodiscard]] bool has_items() const noexcept {
    const uint64_t head = head_.load(std::memory_order_seq_cst);
    return (tail_.load(std::memory_order_seq_cst) & ~kClosed) != head;
  }
  [[nodiscard]] bool has_room() const noexcept {
    const uint64_t tail = tail_.load(std::memory_order_seq_cst) & ~kClosed;
    return static_cast<int64_t>(tail - head_.load(std::memory_order_seq_cst)) <= static_cast<int64_t>(mask_);
  }
  /// Look only at one's own end and at the slot: not at what the other side writes all the time.
  [[nodiscard]] bool next_is_there() const noexcept {
    const uint64_t pos = head_.load(std::memory_order_relaxed);
    return slots_[pos & mask_].sequence.load(std::memory_order_acquire) == pos + 1;
  }
  [[nodiscard]] bool next_is_free() const noexcept {
    const uint64_t pos = tail_.load(std::memory_order_relaxed);
    return slots_[pos & mask_].sequence.load(std::memory_order_acquire) == pos;
  }
  [[nodiscard]] size_t size() const noexcept {
    const uint64_t head = head_.load(std::memory_order_relaxed);
    const uint64_t tail = tail_.load(std::memory_order_relaxed) & ~kClosed;
    return tail > head ? static_cast<size_t>(tail - head) : 0;
  }
  [[nodiscard]] size_t capacity() const noexcept { return mask_ + 1; }
  /// See Pace.
  bool sender_goes_on_too_long() noexcept { return sending_.turn_is_over(tail_.load(std::memory_order_relaxed)); }
  bool receiver_goes_on_too_long() noexcept { return receiving_.turn_is_over(received()); }
  [[nodiscard]] uint64_t received() const noexcept { return head_.load(std::memory_order_relaxed); }

private:
  static constexpr uint64_t kClosed = uint64_t{1} << 63;

  /**
   * Moves an end. Whoever looks for sleepers afterwards must not do so before this can be seen, or both sides miss each
   * other. x86 has that with every CAS. On ARM a fence after a plain one costs half as much as one with an order:
   * 7 instead of 13 ns for sending and receiving on one thread (Apple M), and about the same on a Neoverse N2.
   */
  static bool claim(std::atomic<uint64_t> &end, uint64_t &pos, uint64_t n) noexcept {
#if defined(__aarch64__) && !defined(QBUEM_RING_TSAN) // TSan knows nothing of fences, so it checks the other way
    if (!end.compare_exchange_weak(pos, pos + n, std::memory_order_relaxed)) return false;
    std::atomic_thread_fence(std::memory_order_seq_cst);
    return true;
#else
    return end.compare_exchange_weak(pos, pos + n, std::memory_order_seq_cst, std::memory_order_relaxed);
#endif
  }

  /// How many slots from `pos` on can be written (0) or read (1). They stay so until `pos` is claimed.
  [[nodiscard]] size_t ready(uint64_t pos, uint64_t what, size_t most) const noexcept {
    most = std::min<size_t>(most, mask_ + 1);
    size_t n = 0;
    while (n < most && slots_[(pos + n) & mask_].sequence.load(std::memory_order_acquire) == pos + n + what) ++n;
    return n;
  }

  struct Slot {
    std::atomic<uint64_t> sequence{0};
    alignas(T) std::byte storage[sizeof(T)]; // NOLINT(modernize-avoid-c-arrays)
  };

  const uint64_t mask_;
  const std::unique_ptr<Slot[]> slots_; // NOLINT(modernize-avoid-c-arrays)
  alignas(kCacheLineSize) std::atomic<uint64_t> tail_{0};
  Pace sending_;
  alignas(kCacheLineSize) std::atomic<uint64_t> head_{0};
  Pace receiving_;
};

} // namespace detail

/**
 * @tparam T Movable without exceptions. Need not be default constructible.
 */
template <typename T>
class AsyncChannel {
public:
  using value_type = T;

  /// @param capacity Rounded up to a power of two, at least 2.
  explicit AsyncChannel(size_t capacity) : ring_(capacity) {}

  /// False if the channel is full or closed.
  bool try_send(T value) { return push(value); }

  /// The next item if there is one.
  std::optional<T> try_recv() {
    bool wake = false;
    std::optional<T> item = ring_.pop([&] { wake = senders_.somebody_waits(); });
    if (wake) [[unlikely]] senders_.wake_first();
    return item;
  }

  /// `co_await` gives `Result<void>`: an error if the channel is closed.
  [[nodiscard]] detail::SendAwaiter<AsyncChannel> send(T value) { return {*this, std::move(value)}; }

  /// `co_await` gives `std::optional<T>`: nothing if the channel is closed and empty.
  [[nodiscard]] detail::ReceiveAwaiter<AsyncChannel> recv() noexcept {
    return detail::ReceiveAwaiter<AsyncChannel>(*this);
  }

  /// The same, but gives up at `until`, to the millisecond. Needs a reactor.
  [[nodiscard]] detail::TimedReceiveAwaiter<AsyncChannel> recv_until(std::chrono::steady_clock::time_point until) noexcept {
    return {*this, until};
  }

  /// Receive what is there, up to `out.size()` items, or `max_n` if that is less and not 0.
  size_t try_recv_batch(std::span<T> out, size_t max_n = 0) {
    if (max_n == 0 || max_n > out.size()) max_n = out.size();
    bool wake = false;
    const size_t n = ring_.pop(out.first(max_n), [&] { wake = senders_.somebody_waits(); });
    if (wake) [[unlikely]] senders_.wake(n);
    return n;
  }

  /// The same for items that cannot be made without a value: `take(T &&)` gets one after the other. It must not throw.
  template <typename Take>
  size_t try_recv_each(size_t most, Take take) {
    bool wake = false;
    const size_t n = ring_.pop_each(most, take, [&] { wake = senders_.somebody_waits(); });
    if (wake) [[unlikely]] senders_.wake(n);
    return n;
  }

  /// Send as many as there is room for. The others stay where they are.
  /// @returns How many of the first have been sent.
  size_t send_batch(std::span<T> items) {
    bool wake = false;
    const size_t n = ring_.push(items, [&] { wake = receivers_.somebody_waits(); });
    if (wake) [[unlikely]] receivers_.wake(n);
    return n;
  }

  /// Sending fails from now on. What has been sent can still be received.
  void close() {
    if (!ring_.close()) return;
    receivers_.wake_all();
    senders_.wake_all();
  }

  /// For loops of the library that use try_recv(): after about 100 us they shall `co_await recv()`, which lets others go first.
  bool receiver_goes_on_too_long() noexcept { return ring_.receiver_goes_on_too_long(); }

  /// Has close() been called? There may still be items.
  [[nodiscard]] bool is_closed() const noexcept { return ring_.is_closed(); }
  /// Items that it has room for.
  [[nodiscard]] size_t capacity() const noexcept { return ring_.capacity(); }
  /// Of interest for statistics only: other threads may be changing it.
  [[nodiscard]] size_t size_approx() const noexcept { return ring_.size(); }

private:
  friend class detail::ReceiveAwaiter<AsyncChannel>;
  friend class detail::TimedReceiveAwaiter<AsyncChannel>;
  friend class detail::SendAwaiter<AsyncChannel>;

  bool push(T &value) {
    bool wake = false;
    if (!ring_.push(value, [&] { wake = receivers_.somebody_waits(); })) return false;
    if (wake) [[unlikely]] receivers_.wake_first();
    return true;
  }
  [[nodiscard]] bool is_drained() const noexcept { return ring_.is_drained(); }
  [[nodiscard]] bool may_receive() const noexcept { return ring_.has_items() || ring_.is_closed(); }
  [[nodiscard]] bool may_send() const noexcept { return ring_.has_room() || ring_.is_closed(); }
  [[nodiscard]] bool next_is_there() const noexcept { return ring_.next_is_there(); }
  [[nodiscard]] bool next_is_free() const noexcept { return ring_.next_is_free(); }
  detail::WaitList &receivers() noexcept { return receivers_; }
  detail::WaitList &senders() noexcept { return senders_; }
  bool sender_goes_on_too_long() noexcept { return ring_.sender_goes_on_too_long(); }

  detail::MpmcRing<T> ring_;
  alignas(kCacheLineSize) detail::WaitList receivers_;
  detail::WaitList senders_;
};

} // namespace qbuem

#undef QBUEM_RING_TSAN

/** @} */
