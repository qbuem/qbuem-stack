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

/// The ring buffer, without waiting. The highest bit of the tail says that it is closed.
template <typename T>
class MpmcRing {
  static_assert(std::is_nothrow_move_constructible_v<T>, "an exception would leave a hole in the queue");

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

  /// `value` is left alone if this fails.
  bool push(T &value) {
    uint64_t pos = tail_.load(std::memory_order_relaxed);
    for (;;) {
      if ((pos & kClosed) != 0) [[unlikely]] return false;
      Slot &slot = slots_[pos & mask_];
      const auto ahead = static_cast<int64_t>(slot.sequence.load(std::memory_order_acquire) - pos);
      if (ahead == 0) {
        if (tail_.compare_exchange_weak(pos, pos + 1, std::memory_order_seq_cst, std::memory_order_relaxed)) {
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

  std::optional<T> pop() {
    uint64_t pos = head_.load(std::memory_order_relaxed);
    for (;;) {
      Slot &slot = slots_[pos & mask_];
      const auto ahead = static_cast<int64_t>(slot.sequence.load(std::memory_order_acquire) - (pos + 1));
      if (ahead == 0) {
        if (head_.compare_exchange_weak(pos, pos + 1, std::memory_order_seq_cst, std::memory_order_relaxed)) {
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
  [[nodiscard]] size_t size() const noexcept {
    const uint64_t head = head_.load(std::memory_order_relaxed);
    const uint64_t tail = tail_.load(std::memory_order_relaxed) & ~kClosed;
    return tail > head ? static_cast<size_t>(tail - head) : 0;
  }
  [[nodiscard]] size_t capacity() const noexcept { return mask_ + 1; }

private:
  static constexpr uint64_t kClosed = uint64_t{1} << 63;

  struct Slot {
    std::atomic<uint64_t> sequence{0};
    alignas(T) std::byte storage[sizeof(T)]; // NOLINT(modernize-avoid-c-arrays)
  };

  const uint64_t mask_;
  const std::unique_ptr<Slot[]> slots_; // NOLINT(modernize-avoid-c-arrays)
  alignas(64) std::atomic<uint64_t> tail_{0};
  alignas(64) std::atomic<uint64_t> head_{0};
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

  std::optional<T> try_recv() {
    std::optional<T> item = ring_.pop();
    if (item) senders_.wake_one();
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
    size_t n = 0;
    for (; n < max_n; ++n) {
      auto item = try_recv();
      if (!item) break;
      out[n] = std::move(*item);
    }
    return n;
  }

  /// Send as many as there is room for. The others stay where they are.
  /// @returns How many of the first have been sent.
  size_t send_batch(std::span<T> items) {
    size_t n = 0;
    while (n < items.size() && push(items[n])) ++n;
    return n;
  }

  /// Sending fails from now on. What has been sent can still be received.
  void close() {
    if (!ring_.close()) return;
    receivers_.wake_all();
    senders_.wake_all();
  }

  [[nodiscard]] bool is_closed() const noexcept { return ring_.is_closed(); }
  [[nodiscard]] size_t capacity() const noexcept { return ring_.capacity(); }
  /// Of interest for statistics only: other threads may be changing it.
  [[nodiscard]] size_t size_approx() const noexcept { return ring_.size(); }

private:
  friend class detail::ReceiveAwaiter<AsyncChannel>;
  friend class detail::TimedReceiveAwaiter<AsyncChannel>;
  friend class detail::SendAwaiter<AsyncChannel>;

  bool push(T &value) {
    if (!ring_.push(value)) return false;
    receivers_.wake_one();
    return true;
  }
  [[nodiscard]] bool is_drained() const noexcept { return ring_.is_drained(); }
  [[nodiscard]] bool may_receive() const noexcept { return ring_.has_items() || ring_.is_closed(); }
  [[nodiscard]] bool may_send() const noexcept { return ring_.has_room() || ring_.is_closed(); }
  detail::WaitList &receivers() noexcept { return receivers_; }
  detail::WaitList &senders() noexcept { return senders_; }

  detail::MpmcRing<T> ring_;
  alignas(64) detail::WaitList receivers_;
  detail::WaitList senders_;
};

} // namespace qbuem

/** @} */
