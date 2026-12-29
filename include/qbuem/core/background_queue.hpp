#pragma once

/**
 * @file qbuem/core/background_queue.hpp
 * @brief Records from any thread to one that writes them, without anybody waiting.
 * @ingroup qbuem_core
 */

#include <qbuem/core/task.hpp>
#include <qbuem/core/cpu_hints.hpp>
#include <qbuem/core/thread.hpp>

#include <atomic>
#include <bit>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <new>
#include <stop_token>
#include <type_traits>
#include <utility>

namespace qbuem::detail {

/**
 * @brief A ring of `T`s and the thread that empties it.
 *
 * To put a record in is a compare-exchange and the copy. If the ring is full the record is counted
 * and dropped. The thread looks every millisecond while there is something to do and then sleeps
 * until it is woken, which costs the thread that puts in the first record a few microseconds.
 */
template <typename T>
class BackgroundQueue {
  static_assert(std::is_trivially_copyable_v<T>);

public:
  /// @param capacity Rounded up to a power of two. Memory is used only once records come.
  explicit BackgroundQueue(size_t capacity)
      : mask_(std::bit_ceil(capacity < 2 ? size_t{2} : capacity) - 1),
        slots_(static_cast<Slot *>(std::calloc(mask_ + 1, sizeof(Slot)))) { // NOLINT(cppcoreguidelines-no-malloc)
    if (!slots_) throw std::bad_alloc{};
  }
  ~BackgroundQueue() { stop([] {}); }
  BackgroundQueue(const BackgroundQueue &) = delete;
  BackgroundQueue &operator=(const BackgroundQueue &) = delete;

  /** @param write Called as `write(T &)` with the memory of the record, which holds an older one. */
  template <typename F>
  bool push(F &&write) noexcept {
    uint64_t at = tail_.load(std::memory_order_relaxed);
    Slot *slot = nullptr;
    for (;;) {
      slot = &slots_.get()[at & mask_];
      // Even: free for round n / 2. Odd: full.
      const uint64_t state = slot->state.load(std::memory_order_acquire);
      const auto behind = static_cast<int64_t>(state - 2 * (at / (mask_ + 1)));
      if (behind == 0) {
        if (tail_.compare_exchange_weak(at, at + 1, std::memory_order_relaxed)) break;
      } else if (behind < 0) {
        dropped_.fetch_add(1, std::memory_order_relaxed);
        return false;
      } else {
        at = tail_.load(std::memory_order_relaxed);
      }
    }
    write(slot->value);
    // Sequentially consistent, so that either this sees that the thread sleeps or it sees the record.
    slot->state.store(2 * (at / (mask_ + 1)) + 1);
    if (asleep_.load() != 0) wake();
    return true;
  }

  /**
   * @param each `each(const T &)` for every record.
   * @param after `after()` when there are no more for now.
   */
  template <typename Each, typename After>
  void start(Each each, After after) {
    if (thread_.joinable()) return;
    thread_ = Thread([this, each = std::move(each), after = std::move(after)](const std::stop_token &st) mutable {
      Thread::set_current_name("qbuem-log");
      const std::stop_callback on_stop(st, [this] { wake(); });
      int idle = 0;
      while (!st.stop_requested()) {
        if (drain(each, after)) idle = 0;
        if (++idle <= kLooks) {
          std::this_thread::sleep_for(std::chrono::milliseconds(1));
          continue;
        }
        asleep_.store(1);
        if (!full(head_) && !st.stop_requested()) asleep_.wait(1);
        asleep_.store(0);
        idle = 0;
      }
    });
  }

  /** @param rest Called when the thread has ended, to write what is left with `drain()`. */
  template <typename F>
  void stop(F &&rest) {
    if (thread_.joinable()) {
      thread_.request_stop();
      thread_.join();
      thread_ = Thread{};
    }
    rest();
  }

  /// By the thread, or after stop().
  template <typename Each, typename After>
  bool drain(Each &each, After &after) {
    bool any = false;
    while (full(head_)) {
      Slot &slot = slots_.get()[head_ & mask_];
      (void)guarded([&] { each(std::as_const(slot.value)); }); // the next one may have more luck
      slot.state.store(2 * (head_ / (mask_ + 1)) + 2, std::memory_order_release);
      ++head_;
      any = true;
    }
    if (any) (void)guarded(after);
    return any;
  }

  [[nodiscard]] uint64_t dropped() const noexcept { return dropped_.load(std::memory_order_relaxed); }
  [[nodiscard]] size_t capacity() const noexcept { return mask_ + 1; }

private:
  static constexpr int kLooks = 10;
  struct Slot {
    std::atomic<uint64_t> state;
    T value;
  };
  struct Free {
    void operator()(Slot *p) const noexcept { std::free(p); } // NOLINT(cppcoreguidelines-no-malloc)
  };

  void wake() noexcept {
    if (asleep_.exchange(0) != 0) asleep_.notify_one();
  }
  [[nodiscard]] bool full(uint64_t at) const noexcept {
    return slots_.get()[at & mask_].state.load() == 2 * (at / (mask_ + 1)) + 1;
  }

  size_t mask_;
  std::unique_ptr<Slot, Free> slots_;
  alignas(kCacheLineSize) std::atomic<uint64_t> tail_{0};
  std::atomic<uint64_t> dropped_{0};
  alignas(kCacheLineSize) uint64_t head_ = 0;
  alignas(kCacheLineSize) std::atomic<int> asleep_{0};
  Thread thread_;
};

} // namespace qbuem::detail
