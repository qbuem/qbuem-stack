#pragma once

/**
 * @file qbuem/core/free_list.hpp
 * @brief The free slots of a pool, for any number of threads, without a lock.
 *
 * There are several stacks of slot numbers. A thread returns to the one that is its own, and takes
 * from there first: it gets what it has used just before, and does not fight with others for the
 * same few bytes. If that one is empty it takes from the others.
 *
 * The head of each carries a counter next to the number. Without it a thread that was interrupted in
 * pop() could succeed although the slot was taken and returned in the meantime, and leave the
 * list pointing to a slot in use. The counter has 32 bits: a thread would have to sleep through
 * exactly a multiple of 2^32 operations.
 */

#include <qbuem/core/cpu_hints.hpp>
#include <qbuem/core/striped.hpp>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>

namespace qbuem::detail {

/// @tparam Counts With size(), which costs another atomic operation each time.
template <bool Counts = false>
class FreeList {
public:
  static constexpr uint32_t kNone = UINT32_MAX;
  static constexpr size_t kStacks = kStripes;

  /// Spread `n` slots, all of them free, over the stacks. For the constructor of the pool.
  template <typename NextOf>
  void fill(uint32_t n, NextOf &&next_of) noexcept {
    for (uint32_t i = n; i-- > 0;) push_to(stacks_[static_cast<size_t>(uint64_t{i} * kStacks / n)], i, next_of);
  }

  /// @param next_of Gives the `std::atomic<uint32_t> &` in which a slot keeps the number after it.
  /// @returns kNone only if there was a moment in which no slot was free.
  template <typename NextOf>
  uint32_t pop(NextOf &&next_of) noexcept {
    const size_t mine = own_stripe();
    if (const uint32_t slot = pop_from(stacks_[mine], next_of); slot != kNone) [[likely]] return slot;
    std::array<uint64_t, kStacks> seen{};
    for (;;) {
      for (size_t i = 1; i <= kStacks; ++i) {
        const size_t at = (mine + i) % kStacks;
        if (const uint32_t slot = pop_from(stacks_[at], next_of, &seen[at]); slot != kNone) return slot;
      }
      // One may have been returned to a stack that was looked at already, before another was taken from the next.
      bool is_same = true;
      for (size_t i = 0; i < kStacks; ++i) is_same &= stacks_[i].head.load(std::memory_order_acquire) == seen[i];
      if (is_same) return kNone;
    }
  }

  template <typename NextOf>
  void push(uint32_t slot, NextOf &&next_of) noexcept {
    push_to(stacks_[own_stripe()], slot, next_of);
  }

  /// How many are free. Of interest for statistics only: other threads may be changing it.
  [[nodiscard]] size_t size() const noexcept
    requires Counts
  {
    int64_t n = 0;
    for (const Stack &s : stacks_) n += s.count.load(std::memory_order_relaxed);
    return n < 0 ? 0 : static_cast<size_t>(n);
  }

private:
  struct alignas(kCacheLineSize) Stack {
    std::atomic<uint64_t> head{kNone};
    std::atomic<int64_t> count{0};
  };

  template <typename NextOf>
  static uint32_t pop_from(Stack &s, NextOf &&next_of, uint64_t *seen = nullptr) noexcept {
    uint64_t head = s.head.load(std::memory_order_acquire);
    for (;;) {
      const auto slot = static_cast<uint32_t>(head);
      if (slot == kNone) {
        if (seen != nullptr) *seen = head;
        return kNone;
      }
      const uint32_t next = next_of(slot).load(std::memory_order_relaxed);
      // Also a release: who finds the stack empty because of this sees all that had been returned before it.
      if (s.head.compare_exchange_weak(head, after(head, next), std::memory_order_acq_rel, std::memory_order_acquire)) {
        if constexpr (Counts) s.count.fetch_sub(1, std::memory_order_relaxed);
        return slot;
      }
    }
  }

  template <typename NextOf>
  static void push_to(Stack &s, uint32_t slot, NextOf &&next_of) noexcept {
    if constexpr (Counts) s.count.fetch_add(1, std::memory_order_relaxed);
    uint64_t head = s.head.load(std::memory_order_relaxed);
    do next_of(slot).store(static_cast<uint32_t>(head), std::memory_order_relaxed);
    while (!s.head.compare_exchange_weak(head, after(head, slot), std::memory_order_release, std::memory_order_relaxed));
  }

  static constexpr uint64_t after(uint64_t head, uint32_t slot) noexcept {
    return ((head >> 32) + 1) << 32 | slot;
  }

  std::array<Stack, kStacks> stacks_;
};

} // namespace qbuem::detail
