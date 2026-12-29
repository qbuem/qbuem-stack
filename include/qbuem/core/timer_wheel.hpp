#pragma once

/**
 * @file qbuem/core/timer_wheel.hpp
 * @brief Hierarchical timing wheel: O(1) schedule and cancel.
 * @defgroup qbuem_timer TimerWheel
 * @ingroup qbuem_core
 *
 * Four levels of 256 slots, of 1, 256, 65536 and 16.7 million units each. A timer waits on the
 * level that fits its delay and moves down when its slot comes up, so it fires in exactly the
 * unit it was scheduled for. Bitmaps of the occupied slots let the clock jump over empty time.
 *
 * A unit is what its owner takes it for. The functions say milliseconds, which suits most; the
 * reactors count in 1.024 µs.
 *
 * Not thread-safe: use a wheel from the thread that owns it.
 * @{
 */

#include <qbuem/core/slab.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <type_traits>
#include <utility>

namespace qbuem {

/**
 * @brief The wheel, for callbacks of type `Fn`: called with the timer's id if it takes one.
 *
 * Callbacks may schedule and cancel any timer, their own included.
 */
template <typename Fn>
class BasicTimerWheel {
public:
  /// What is called when the time is over.
  using Callback = Fn;
  /// To cancel a timer.
  using TimerId = uint64_t;

  /// Wheels: each turns 256 times as slowly as the one before.
  static constexpr size_t LEVELS = 4;
  /// Of each wheel.
  static constexpr size_t SLOTS_PER_LEVEL = 256;
  /** @brief Never returned for a scheduled timer. */
  static constexpr TimerId kInvalid = 0;

  BasicTimerWheel() noexcept { heads_.fill(kNil); }
  /** @brief The argument is accepted for compatibility: the wheel grows as needed. */
  explicit BasicTimerWheel(size_t /*pool_capacity*/) noexcept : BasicTimerWheel() {}

  BasicTimerWheel(const BasicTimerWheel &) = delete;
  BasicTimerWheel &operator=(const BasicTimerWheel &) = delete;
  BasicTimerWheel(BasicTimerWheel &&) = delete;
  BasicTimerWheel &operator=(BasicTimerWheel &&) = delete;
  ~BasicTimerWheel() = default;

  /**
   * @brief Run `fn` once, `delay_ms` from the wheel's current time.
   *
   * With a delay of 0 it runs in the next call of `tick()`, whatever its argument.
   *
   * @param limit Fail instead of holding more timers than this.
   * @returns The timer's id, or `kInvalid` if there is no memory.
   */
  [[nodiscard]] TimerId schedule(uint64_t delay_ms, Callback fn, uint32_t limit = Pool::kNone) {
    const uint32_t i = nodes_.allocate(limit);
    if (i == kNil) [[unlikely]] return kInvalid;
    Node &n = nodes_[i];
    n.fn = std::move(fn);
    n.expiry = delay_ms < kNever - 1 - current_ms_ ? current_ms_ + delay_ms : kNever - 1;
    first_ = std::min(first_, n.expiry);
    if (delay_ms == 0) link(kDue, i);
    else wake_at_ = std::min(wake_at_, place(i));
    return make_id(i);
  }

  /** @returns true if the timer was still waiting; false if it fired, was cancelled or never existed. */
  bool cancel(TimerId id) {
    const auto i = static_cast<uint32_t>(id);
    if (!nodes_.used(i) || make_id(i) != id) return false;
    unlink(i);
    if (heads_[nodes_[i].list] == kNil) wake_known_ = false; // it may have been the first
    if (nodes_[i].expiry == first_) first_known_ = false;
    const Callback released = std::move(nodes_[i].fn); // destroyed last: it may call back
    nodes_.free(i);
    return true;
  }

  /**
   * @brief Move the clock and run what has expired, in order of expiry.
   * @returns Number of callbacks that ran.
   */
  size_t tick(uint64_t elapsed_ms) {
    const uint64_t target = current_ms_ + elapsed_ms;
    size_t fired = run_firing(); // left over if a callback threw
    fired += fire(kDue);
    while (current_ms_ < target) {
      const uint64_t stop = wake_at();
      if (stop > target) {
        current_ms_ = target;
        break;
      }
      current_ms_ = stop;
      wake_known_ = false;
      for (size_t lv = LEVELS - 1; lv > 0; --lv) {
        const uint64_t mask = (uint64_t{1} << (8 * lv)) - 1;
        if ((current_ms_ & mask) == 0) cascade(lv, slot_at(current_ms_, lv));
      }
      fired += fire(slot_at(current_ms_, 0));
    }
    return fired;
  }

  /**
   * @returns Milliseconds until the first timer expires, or UINT64_MAX without timers.
   *
   * The answer is kept until that timer has fired or was cancelled. Then it is looked for: at once
   * if a timer expires within 256 ms, else among those that expire at about the same time.
   */
  [[nodiscard]] uint64_t next_expiry_ms() const noexcept {
    if (heads_[kDue] != kNil || heads_[kFiring] != kNil) return 0;
    if (!first_known_) {
      first_ = find_first();
      first_known_ = true;
    }
    return first_ == kNever ? kNever : first_ - current_ms_;
  }

  /**
   * @brief When `tick()` next has something to do, at the latest at the next expiry.
   *
   * Constant time, unlike `next_expiry_ms()`. May be early for a timer that is more than
   * 256 ms away, which then only moves down a level.
   */
  [[nodiscard]] uint64_t next_wakeup_ms() const noexcept {
    if (heads_[kDue] != kNil || heads_[kFiring] != kNil) return 0;
    const uint64_t at = wake_at();
    return at == kNever ? kNever : at - current_ms_;
  }

  /** @returns The id of the waiting timer stored at an index (the low 32 bits of its id), or `kInvalid`. */
  [[nodiscard]] TimerId id_at(uint32_t index) const noexcept {
    return nodes_.used(index) ? make_id(index) : kInvalid;
  }

  /** @returns What will be called for the waiting timer at an index, or nullptr. */
  [[nodiscard]] Callback *callback_at(uint32_t index) noexcept { return nodes_.used(index) ? &nodes_[index].fn : nullptr; }
  /** @brief All indexes are below this. Never becomes smaller. */
  [[nodiscard]] size_t capacity() const noexcept { return nodes_.capacity(); }

  /** @brief The wheel's clock: the sum of all ticks. */
  [[nodiscard]] uint64_t now_ms() const noexcept { return current_ms_; }
  /** @brief Number of waiting timers. */
  [[nodiscard]] size_t count() const noexcept { return nodes_.size(); }

private:
  struct Node {
    Callback fn{};
    uint64_t expiry = 0;
    uint32_t next = 0; // circular list, so the last node is head.prev
    uint32_t prev = 0;
    uint16_t list = 0;
  };
  using Pool = detail::Slab<Node>;

  static constexpr uint32_t kNil = Pool::kNone;
  static constexpr uint64_t kNever = std::numeric_limits<uint64_t>::max();
  static constexpr size_t kDue = LEVELS * SLOTS_PER_LEVEL; // delay 0
  static constexpr size_t kFiring = kDue + 1;              // expired, about to run

  [[nodiscard]] TimerId make_id(uint32_t i) const noexcept {
    return (static_cast<uint64_t>(nodes_.generation(i)) << 32) | i;
  }

  static constexpr size_t slot_at(uint64_t ms, size_t lv) noexcept {
    return static_cast<size_t>(ms >> (8 * lv)) & 255;
  }

  void link(size_t list, uint32_t i) noexcept {
    Node &n = nodes_[i];
    n.list = static_cast<uint16_t>(list);
    uint32_t &head = heads_[list];
    if (head == kNil) {
      head = n.next = n.prev = i;
      if (list < kDue) bits_[list / 64] |= uint64_t{1} << (list % 64);
      return;
    }
    n.next = head;
    n.prev = nodes_[head].prev;
    nodes_[n.prev].next = i;
    nodes_[head].prev = i;
  }

  void unlink(uint32_t i) noexcept {
    const Node &n = nodes_[i];
    uint32_t &head = heads_[n.list];
    if (n.next == i) {
      head = kNil;
      if (n.list < kDue) bits_[n.list / 64] &= ~(uint64_t{1} << (n.list % 64));
      return;
    }
    nodes_[n.prev].next = n.next;
    nodes_[n.next].prev = n.prev;
    if (head == i) head = n.next;
  }

  // Level and slot for the time that is left. A timer beyond the last level's range waits in
  // its farthest slot and is placed again from there. Returns when the slot comes up.
  uint64_t place(uint32_t i) noexcept {
    const uint64_t left = nodes_[i].expiry - current_ms_;
    size_t lv = 0;
    while (lv + 1 < LEVELS && left >= (uint64_t{1} << (8 * (lv + 1)))) ++lv;
    const uint64_t farthest = (uint64_t{255} << 24);
    const uint64_t at = left > farthest ? current_ms_ + farthest : nodes_[i].expiry;
    link(lv * SLOTS_PER_LEVEL + slot_at(at, lv), i);
    return at >> (8 * lv) << (8 * lv);
  }

  // Slots from the current one to the next occupied one of a level: 1..256, or 0 if none is.
  [[nodiscard]] size_t distance(size_t lv) const noexcept {
    const size_t from = (slot_at(current_ms_, lv) + 1) & 255;
    const uint64_t *w = &bits_[lv * 4];
    if ((w[0] | w[1] | w[2] | w[3]) == 0) return 0;
    for (size_t k = 0; k <= 4; ++k) {
      uint64_t bits = w[(from / 64 + k) & 3];
      if (k == 0) bits &= ~uint64_t{0} << (from % 64);
      if (bits != 0) {
        const size_t slot = ((from / 64 + k) & 3) * 64 + static_cast<size_t>(std::countr_zero(bits));
        return ((slot - from) & 255) + 1;
      }
    }
    return 0;
  }

  // When the next occupied slot of any level comes up. Kept, since it is asked for all the time.
  [[nodiscard]] uint64_t wake_at() const noexcept {
    if (wake_known_) return wake_at_;
    uint64_t best = kNever;
    for (size_t lv = 0; lv < LEVELS; ++lv) {
      const size_t d = distance(lv);
      if (d == 0) continue;
      const uint64_t at = ((current_ms_ >> (8 * lv)) + d) << (8 * lv);
      best = std::min(best, at);
    }
    wake_at_ = best;
    wake_known_ = true;
    return best;
  }

  [[nodiscard]] uint64_t find_first() const noexcept {
    uint64_t best = kNever;
    // All in a slot of the first level expire together.
    if (const size_t d = distance(0); d != 0) best = current_ms_ + d;
    for (size_t lv = 1; lv + 1 < LEVELS; ++lv) {
      const size_t d = distance(lv);
      if (d == 0 || ((current_ms_ >> (8 * lv)) + d) << (8 * lv) >= best) continue; // the slot begins later
      best = std::min(best, earliest(lv * SLOTS_PER_LEVEL + ((slot_at(current_ms_, lv) + d) & 255)));
    }
    // On the last level a slot may hold timers that expire a full turn or more later.
    constexpr size_t last = LEVELS - 1;
    if (const size_t d = distance(last); d != 0 && ((current_ms_ >> (8 * last)) + d) << (8 * last) < best) {
      for (size_t slot = 0; slot < SLOTS_PER_LEVEL; ++slot)
        best = std::min(best, earliest(last * SLOTS_PER_LEVEL + slot));
    }
    return best;
  }

  // When the first in a list expires, UINT64_MAX if it is empty.
  [[nodiscard]] uint64_t earliest(size_t list) const noexcept {
    uint64_t best = kNever;
    if (heads_[list] == kNil) return best;
    uint32_t i = heads_[list];
    do {
      best = std::min(best, nodes_[i].expiry);
      i = nodes_[i].next;
    } while (i != heads_[list]);
    return best;
  }

  void cascade(size_t lv, size_t slot) noexcept {
    const size_t list = lv * SLOTS_PER_LEVEL + slot;
    // Nodes may return to the same list (a full turn away), so count them first.
    size_t n = 0;
    if (heads_[list] != kNil) {
      uint32_t i = heads_[list];
      do { ++n; i = nodes_[i].next; } while (i != heads_[list]);
    }
    for (; n > 0; --n) {
      const uint32_t i = heads_[list];
      unlink(i);
      place(i);
    }
  }

  size_t fire(size_t list) {
    if (heads_[list] != kNil) first_known_ = false;
    // Set apart first: callbacks may add to this slot or to kDue.
    while (heads_[list] != kNil) {
      const uint32_t i = heads_[list];
      unlink(i);
      link(kFiring, i);
    }
    return run_firing();
  }

  size_t run_firing() {
    size_t fired = 0;
    while (heads_[kFiring] != kNil) {
      const uint32_t i = heads_[kFiring];
      const TimerId id = make_id(i);
      unlink(i);
      Callback fn = std::move(nodes_[i].fn);
      nodes_.free(i); // before the call: the id is dead from here on
      ++fired;
      if (fn) {
        if constexpr (std::is_invocable_v<Callback &, TimerId>) fn(id);
        else fn();
      }
    }
    return fired;
  }

  Pool nodes_;
  std::array<uint32_t, LEVELS * SLOTS_PER_LEVEL + 2> heads_;
  std::array<uint64_t, LEVELS * 4> bits_{};
  uint64_t current_ms_ = 0;
  mutable uint64_t wake_at_ = kNever;
  mutable bool wake_known_ = true;
  mutable uint64_t first_ = kNever; ///< The first expiry; while it is not known, not later than that.
  mutable bool first_known_ = true;
};

/** @brief A wheel for `void()` callbacks. */
using TimerWheel = BasicTimerWheel<std::function<void()>>;

} // namespace qbuem

/** @} */ // end of qbuem_timer
