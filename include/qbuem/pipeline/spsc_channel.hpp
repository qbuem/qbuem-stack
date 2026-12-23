#pragma once

/**
 * @file qbuem/pipeline/spsc_channel.hpp
 * @brief A bounded queue between exactly one sender and one receiver.
 * @ingroup qbuem_async_channel
 *
 * No compare-and-swap, and each side looks at the other's position only when its own copy of it
 * says that the queue is full or empty. With more than one sender or receiver use AsyncChannel.
 */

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
#include <type_traits>
#include <utility>

namespace qbuem {

template <typename T>
class SpscChannel {
  static_assert(std::is_nothrow_move_constructible_v<T>, "an exception would leave a hole in the queue");

public:
  using value_type = T;

  /// @param capacity Rounded up to a power of two, at least 2.
  explicit SpscChannel(size_t capacity)
      : mask_(std::bit_ceil(std::max(capacity, size_t{2})) - 1), slots_(std::make_unique<Slot[]>(mask_ + 1)) {}
  ~SpscChannel() {
    while (try_recv()) {}
  }
  SpscChannel(const SpscChannel &) = delete;
  SpscChannel &operator=(const SpscChannel &) = delete;

  /// False if the channel is full or closed. Sender only.
  bool try_send(T item) { return push(item); }

  /// Receiver only.
  std::optional<T> try_recv() {
    const uint64_t head = head_.load(std::memory_order_relaxed);
    if (head == seen_tail_) {
      seen_tail_ = tail_.load(std::memory_order_seq_cst);
      if (head == seen_tail_) return std::nullopt;
    }
    T *item = std::launder(reinterpret_cast<T *>(slots_[head & mask_].storage));
    std::optional<T> out(std::move(*item));
    item->~T();
    head_.store(head + 1, std::memory_order_seq_cst);
    senders_.wake_one();
    return out;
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

  [[nodiscard]] bool is_closed() const noexcept { return closed_.load(std::memory_order_seq_cst); }
  [[nodiscard]] size_t size_approx() const noexcept {
    const uint64_t head = head_.load(std::memory_order_relaxed);
    const uint64_t tail = tail_.load(std::memory_order_relaxed);
    return tail > head ? static_cast<size_t>(tail - head) : 0;
  }
  [[nodiscard]] size_t capacity() const noexcept { return mask_ + 1; }

private:
  friend class detail::ReceiveAwaiter<SpscChannel>;
  friend class detail::TimedReceiveAwaiter<SpscChannel>;
  friend class detail::SendAwaiter<SpscChannel>;

  struct Slot {
    alignas(T) std::byte storage[sizeof(T)]; // NOLINT(modernize-avoid-c-arrays)
  };

  bool push(T &item) {
    if (closed_.load(std::memory_order_relaxed)) [[unlikely]] return false;
    const uint64_t tail = tail_.load(std::memory_order_relaxed);
    if (tail - seen_head_ > mask_) {
      seen_head_ = head_.load(std::memory_order_seq_cst);
      if (tail - seen_head_ > mask_) return false;
    }
    ::new (static_cast<void *>(slots_[tail & mask_].storage)) T(std::move(item));
    tail_.store(tail + 1, std::memory_order_seq_cst);
    receivers_.wake_one();
    return true;
  }

  [[nodiscard]] bool has_items() const noexcept {
    return tail_.load(std::memory_order_seq_cst) != head_.load(std::memory_order_seq_cst);
  }
  [[nodiscard]] bool is_drained() const noexcept { return is_closed() && !has_items(); }
  [[nodiscard]] bool may_receive() const noexcept { return has_items() || is_closed(); }
  [[nodiscard]] bool may_send() const noexcept {
    return tail_.load(std::memory_order_seq_cst) - head_.load(std::memory_order_seq_cst) <= mask_ || is_closed();
  }
  detail::WaitList &receivers() noexcept { return receivers_; }
  detail::WaitList &senders() noexcept { return senders_; }

  const uint64_t mask_;
  const std::unique_ptr<Slot[]> slots_; // NOLINT(modernize-avoid-c-arrays)
  std::atomic<bool> closed_{false};
  alignas(64) std::atomic<uint64_t> tail_{0}; // the sender writes this line
  uint64_t seen_head_ = 0;
  alignas(64) std::atomic<uint64_t> head_{0}; // and the receiver this one
  uint64_t seen_tail_ = 0;
  alignas(64) detail::WaitList receivers_;
  detail::WaitList senders_;
};

} // namespace qbuem
