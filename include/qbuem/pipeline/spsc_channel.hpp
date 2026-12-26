#pragma once

/**
 * @file qbuem/pipeline/spsc_channel.hpp
 * @brief A bounded queue between exactly one sender and one receiver.
 * @ingroup qbuem_async_channel
 *
 * `SpscChannel` can be awaited, `SpscQueue` is for two threads that spin.
 *
 * No compare-and-swap, and each side looks at the other's position only when its own copy of it
 * says that the queue is full or empty. With more than one sender or receiver use AsyncChannel.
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

namespace qbuem {

namespace detail {

/**
 * The ring, without waiting. `kSequential`: somebody looks for sleepers after each change, so it must
 * not be put off until after that look.
 */
template <typename T, bool kSequential>
class SpscRing {
  static_assert(std::is_nothrow_move_constructible_v<T>, "an exception would leave a hole in the queue");
  static constexpr auto kLoad = kSequential ? std::memory_order_seq_cst : std::memory_order_acquire;
  static constexpr auto kStore = kSequential ? std::memory_order_seq_cst : std::memory_order_release;

public:
  explicit SpscRing(size_t capacity)
      : mask_(std::bit_ceil(std::max(capacity, size_t{2})) - 1), slots_(std::make_unique<Slot[]>(mask_ + 1)) {}
  ~SpscRing() {
    while (pop()) {}
  }
  SpscRing(const SpscRing &) = delete;
  SpscRing &operator=(const SpscRing &) = delete;

  /// `item` is left alone if this fails.
  bool push(T &item) noexcept {
    const uint64_t tail = my_tail_;
    if (room(tail, 1) == 0) return false;
    ::new (static_cast<void *>(slots_[tail & mask_].storage)) T(std::move(item));
    my_tail_ = tail + 1;
    tail_.store(tail + 1, kStore);
    return true;
  }
  /// As many of the first as there is room for, all at once for the other side.
  size_t push(std::span<T> items) noexcept {
    const uint64_t tail = my_tail_;
    const size_t n = std::min<size_t>(items.size(), room(tail, items.size()));
    if (n == 0) return 0;
    for (size_t i = 0; i < n; ++i) ::new (static_cast<void *>(slots_[(tail + i) & mask_].storage)) T(std::move(items[i]));
    my_tail_ = tail + n;
    tail_.store(tail + n, kStore);
    return n;
  }
  std::optional<T> pop() noexcept {
    const uint64_t head = my_head_;
    if (there(head, 1) == 0) return std::nullopt;
    T *item = at(head);
    std::optional<T> out(std::move(*item));
    item->~T();
    my_head_ = head + 1;
    head_.store(head + 1, kStore);
    return out;
  }
  size_t pop(std::span<T> out) {
    static_assert(std::is_nothrow_move_assignable_v<T>, "an exception would leave items that are there twice");
    const uint64_t head = my_head_;
    const size_t n = std::min<size_t>(out.size(), there(head, out.size()));
    if (n == 0) return 0;
    for (size_t i = 0; i < n; ++i) {
      T *item = at(head + i);
      out[i] = std::move(*item);
      item->~T();
    }
    my_head_ = head + n;
    head_.store(head + n, kStore);
    return n;
  }

  /// For the receiver and the sender: they know their own position.
  [[nodiscard]] bool next_is_there() const noexcept { return tail_.load(std::memory_order_acquire) != my_head_; }
  [[nodiscard]] bool next_is_free() const noexcept { return my_tail_ - head_.load(std::memory_order_acquire) <= mask_; }
  [[nodiscard]] bool has_items() const noexcept { return tail_.load(kLoad) != head_.load(kLoad); }
  [[nodiscard]] bool has_room() const noexcept { return tail_.load(kLoad) - head_.load(kLoad) <= mask_; }
  [[nodiscard]] size_t size() const noexcept {
    const uint64_t head = head_.load(std::memory_order_relaxed);
    const uint64_t tail = tail_.load(std::memory_order_relaxed);
    return tail > head ? static_cast<size_t>(tail - head) : 0;
  }
  [[nodiscard]] size_t capacity() const noexcept { return mask_ + 1; }
  /// See Pace.
  bool sender_goes_on_too_long() noexcept { return sending_.turn_is_over(my_tail_); }
  bool receiver_goes_on_too_long() noexcept { return receiving_.turn_is_over(my_head_); }

private:
  struct Slot {
    alignas(T) std::byte storage[sizeof(T)]; // NOLINT(modernize-avoid-c-arrays)
  };
  T *at(uint64_t i) noexcept { return std::launder(reinterpret_cast<T *>(slots_[i & mask_].storage)); }

  /// Free places. Looks at the other side only if what it knew is not enough for `wanted`.
  size_t room(uint64_t tail, size_t wanted) noexcept {
    if (mask_ + 1 - (tail - seen_head_) < wanted) seen_head_ = head_.load(kLoad);
    return mask_ + 1 - (tail - seen_head_);
  }
  size_t there(uint64_t head, size_t wanted) noexcept {
    if (seen_tail_ - head < wanted) seen_tail_ = tail_.load(kLoad);
    return seen_tail_ - head;
  }

  const uint64_t mask_;
  const std::unique_ptr<Slot[]> slots_; // NOLINT(modernize-avoid-c-arrays)
  // 128: processors fetch lines in pairs, and those of Apple are that long.
  // Each side keeps its own position for itself, too: to read back what was just stored for the
  // other side takes several times as long as all the rest (Apple M, 15 ns instead of 2).
  alignas(kCacheLineSize) std::atomic<uint64_t> tail_{0};
  alignas(kCacheLineSize) std::atomic<uint64_t> head_{0};
  alignas(kCacheLineSize) uint64_t my_tail_ = 0; // only the sender
  uint64_t seen_head_ = 0;
  Pace sending_;
  alignas(kCacheLineSize) uint64_t my_head_ = 0; // only the receiver
  uint64_t seen_tail_ = 0;
  Pace receiving_;
};

} // namespace detail

/**
 * @brief The fastest way from one thread to another, for two threads that never sleep.
 *
 * Nobody can wait for it: both sides try again and again, or do something else meanwhile. That
 * saves the look for sleepers, which is most of the time of a `SpscChannel`.
 *
 * @tparam T Movable without exceptions. Need not be default constructible.
 */
template <typename T>
class SpscQueue {
public:
  using value_type = T;

  /// @param capacity Rounded up to a power of two, at least 2.
  explicit SpscQueue(size_t capacity) : ring_(capacity) {}

  /// False if the queue is full. Sender only.
  bool try_send(T item) noexcept { return ring_.push(item); }
  /// Send as many as there is room for. The others stay where they are. Sender only.
  /// @returns How many of the first have been sent.
  size_t send_batch(std::span<T> items) noexcept { return ring_.push(items); }
  /// Receiver only.
  std::optional<T> try_recv() noexcept { return ring_.pop(); }
  /// Receive what is there, up to `out.size()` items. Receiver only.
  size_t try_recv_batch(std::span<T> out) { return ring_.pop(out); }

  /// Of interest for statistics only: the other thread may be changing it.
  [[nodiscard]] size_t size_approx() const noexcept { return ring_.size(); }
  /// Items that it has room for.
  [[nodiscard]] size_t capacity() const noexcept { return ring_.capacity(); }

private:
  detail::SpscRing<T, false> ring_;
};

/// @tparam T Movable without exceptions. Need not be default constructible.
template <typename T>
class SpscChannel {
public:
  using value_type = T;

  /// @param capacity Rounded up to a power of two, at least 2.
  explicit SpscChannel(size_t capacity) : ring_(capacity) {}

  /// False if the channel is full or closed. Sender only.
  bool try_send(T item) { return push(item); }

  /// Send as many as there is room for, for little more than the price of one. The others stay
  /// where they are. Sender only. @returns How many of the first have been sent.
  size_t send_batch(std::span<T> items) {
    if (closed_.load(std::memory_order_relaxed)) [[unlikely]] return 0;
    const size_t n = ring_.push(items);
    if (n != 0) receivers_.wake_one(); // there is one receiver
    return n;
  }

  /// Receiver only.
  std::optional<T> try_recv() {
    std::optional<T> item = ring_.pop();
    if (item) senders_.wake_one();
    return item;
  }

  /// Receive what is there, up to `out.size()` items, for little more than the price of one. Receiver only.
  size_t try_recv_batch(std::span<T> out) {
    const size_t n = ring_.pop(out);
    if (n != 0) senders_.wake_one();
    return n;
  }

  /// `co_await` gives `Result<void>`: an error if the channel is closed.
  [[nodiscard]] detail::SendAwaiter<SpscChannel> send(T item) { return {*this, std::move(item)}; }

  /// `co_await` gives `std::optional<T>`: nothing if the channel is closed and empty.
  [[nodiscard]] detail::ReceiveAwaiter<SpscChannel> recv() noexcept {
    return detail::ReceiveAwaiter<SpscChannel>(*this);
  }

  /// The same, but gives up at `until`, to the millisecond. Needs a reactor.
  [[nodiscard]] detail::TimedReceiveAwaiter<SpscChannel> recv_until(std::chrono::steady_clock::time_point until) noexcept {
    return {*this, until};
  }

  /**
   * @brief Sending fails from now on. What has been sent can still be received.
   *
   * Any thread may close it. An item that the sender is sending at that moment, on another
   * thread, may get lost; if that matters let the sender close the channel.
   */
  void close() {
    closed_.store(true, std::memory_order_seq_cst);
    receivers_.wake_all();
    senders_.wake_all();
  }

  /// Has close() been called? There may still be items.
  [[nodiscard]] bool is_closed() const noexcept { return closed_.load(std::memory_order_seq_cst); }
  /// Items in it. The other thread may be changing it.
  [[nodiscard]] size_t size_approx() const noexcept { return ring_.size(); }
  /// Items that it has room for.
  [[nodiscard]] size_t capacity() const noexcept { return ring_.capacity(); }

private:
  friend class detail::ReceiveAwaiter<SpscChannel>;
  friend class detail::TimedReceiveAwaiter<SpscChannel>;
  friend class detail::SendAwaiter<SpscChannel>;

  bool push(T &item) {
    if (closed_.load(std::memory_order_relaxed)) [[unlikely]] return false;
    if (!ring_.push(item)) return false;
    receivers_.wake_one();
    return true;
  }
  [[nodiscard]] bool is_drained() const noexcept { return is_closed() && !ring_.has_items(); }
  [[nodiscard]] bool may_receive() const noexcept { return ring_.has_items() || is_closed(); }
  [[nodiscard]] bool may_send() const noexcept { return ring_.has_room() || is_closed(); }
  [[nodiscard]] bool next_is_there() const noexcept { return ring_.next_is_there(); }
  [[nodiscard]] bool next_is_free() const noexcept { return ring_.next_is_free(); }
  detail::WaitList &receivers() noexcept { return receivers_; }
  detail::WaitList &senders() noexcept { return senders_; }
  bool sender_goes_on_too_long() noexcept { return ring_.sender_goes_on_too_long(); }
  bool receiver_goes_on_too_long() noexcept { return ring_.receiver_goes_on_too_long(); }

  detail::SpscRing<T, true> ring_;
  alignas(kCacheLineSize) std::atomic<bool> closed_{false};
  detail::WaitList receivers_;
  detail::WaitList senders_;
};

} // namespace qbuem
