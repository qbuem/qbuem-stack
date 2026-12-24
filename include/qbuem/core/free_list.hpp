#pragma once

/**
 * @file qbuem/core/free_list.hpp
 * @brief Lock-free stack of slot numbers, the base of the pools.
 *
 * The head carries a counter next to the number. Without it a thread that was interrupted in
 * pop() could succeed although the slot was taken and returned in the meantime, and leave the
 * list pointing to a slot in use. The counter has 32 bits: a thread would have to sleep through
 * exactly a multiple of 2^32 operations.
 */

#include <qbuem/core/cpu_hints.hpp>

#include <atomic>
#include <cstdint>

namespace qbuem::detail {

class FreeList {
public:
  static constexpr uint32_t kNone = UINT32_MAX;

  /// @param next_of Gives the `std::atomic<uint32_t> &` in which a slot keeps the number after it.
  template <typename NextOf>
  uint32_t pop(NextOf &&next_of) noexcept {
    uint64_t head = head_.load(std::memory_order_acquire);
    for (;;) {
      const auto slot = static_cast<uint32_t>(head);
      if (slot == kNone) return kNone;
      const uint32_t next = next_of(slot).load(std::memory_order_relaxed);
      if (head_.compare_exchange_weak(head, after(head, next), std::memory_order_acquire, std::memory_order_acquire))
        return slot;
    }
  }

  template <typename NextOf>
  void push(uint32_t slot, NextOf &&next_of) noexcept {
    uint64_t head = head_.load(std::memory_order_relaxed);
    do next_of(slot).store(static_cast<uint32_t>(head), std::memory_order_relaxed);
    while (!head_.compare_exchange_weak(head, after(head, slot), std::memory_order_release, std::memory_order_relaxed));
  }

private:
  static constexpr uint64_t after(uint64_t head, uint32_t slot) noexcept {
    return ((head >> 32) + 1) << 32 | slot;
  }

  alignas(kCacheLineSize) std::atomic<uint64_t> head_{kNone};
};

} // namespace qbuem::detail
