#pragma once

/**
 * @file qbuem/pipeline/priority_channel.hpp
 * @brief A channel with three levels: a receiver always gets an item of the highest one in use.
 * @ingroup qbuem_async_channel
 *
 * Under steady load of a higher level the lower ones wait for as long as it lasts.
 */

#include <qbuem/common.hpp>
#include <qbuem/pipeline/async_channel.hpp>

#include <algorithm>
#include <array>
#include <optional>
#include <utility>

namespace qbuem {

/// High goes first, whatever waits in the others.
enum class Priority { High = 0, Normal = 1, Low = 2 };

/// A channel with three levels: a receiver gets the oldest item of the highest one that has any.
template <typename T>
class PriorityChannel {
  /// One level as a sender sees it.
  struct Level {
    using value_type = T;
    explicit Level(size_t capacity) : ring(capacity) {}

    bool push(T &item) {
      if (!ring.push(item)) return false;
      all_receivers->wake_one();
      return true;
    }
    [[nodiscard]] bool is_closed() const noexcept { return ring.is_closed(); }
    [[nodiscard]] bool may_send() const noexcept { return ring.has_room() || ring.is_closed(); }
    [[nodiscard]] bool next_is_free() const noexcept { return ring.next_is_free(); }
    detail::WaitList &senders() noexcept { return waiting; }
    bool sender_goes_on_too_long() noexcept { return ring.sender_goes_on_too_long(); }

    detail::MpmcRing<T> ring;
    detail::WaitList waiting;
    detail::WaitList *all_receivers = nullptr;
  };

public:
  using value_type = T;

  /// @param cap_per_level Rounded up to a power of two.
  explicit PriorityChannel(size_t cap_per_level = 128)
      : levels_{Level(cap_per_level), Level(cap_per_level), Level(cap_per_level)} {
    for (Level &l : levels_) l.all_receivers = &receivers_;
  }

  /// False if the level is full or the channel closed.
  bool try_send(T item, Priority prio = Priority::Normal) { return level(prio).push(item); }

  /// The same, but `item` is left alone if this fails.
  bool try_send_from(T &item, Priority prio = Priority::Normal) { return level(prio).push(item); }

  /// The next item if there is one.
  std::optional<T> try_recv() {
    for (Level &l : levels_) {
      if (auto item = l.ring.pop()) {
        l.waiting.wake_one();
        return item;
      }
    }
    return std::nullopt;
  }

  /// `co_await` gives `Result<void>`: an error if the channel is closed.
  [[nodiscard]] detail::SendAwaiter<Level> send(T item, Priority prio = Priority::Normal) {
    return {level(prio), std::move(item)};
  }

  /// `co_await` gives `std::optional<T>`: nothing if the channel is closed and empty.
  [[nodiscard]] detail::ReceiveAwaiter<PriorityChannel> recv() noexcept {
    return detail::ReceiveAwaiter<PriorityChannel>(*this);
  }

  /// No more can be sent. What is there can still be received.
  void close() {
    for (Level &l : levels_) (void)l.ring.close();
    receivers_.wake_all();
    for (Level &l : levels_) l.waiting.wake_all();
  }

  /// Has close() been called? There may still be items.
  [[nodiscard]] bool is_closed() const noexcept { return levels_.back().ring.is_closed(); }
  /// Items in all levels. Other threads may be changing it.
  [[nodiscard]] size_t size_approx() const noexcept {
    size_t n = 0;
    for (const Level &l : levels_) n += l.ring.size();
    return n;
  }
  /// Items in one level. Other threads may be changing it.
  [[nodiscard]] size_t size_approx(Priority p) const noexcept { return levels_[static_cast<size_t>(p)].ring.size(); }

private:
  friend class detail::ReceiveAwaiter<PriorityChannel>;

  Level &level(Priority p) noexcept { return levels_[static_cast<size_t>(p)]; }
  [[nodiscard]] bool is_drained() const noexcept {
    return std::ranges::all_of(levels_, [](const Level &l) { return l.ring.is_drained(); });
  }
  [[nodiscard]] bool next_is_there() const noexcept { return may_receive(); }
  [[nodiscard]] bool may_receive() const noexcept {
    return is_closed() || std::ranges::any_of(levels_, [](const Level &l) { return l.ring.has_items(); });
  }
  detail::WaitList &receivers() noexcept { return receivers_; }
  bool receiver_goes_on_too_long() noexcept {
    uint64_t all = 0;
    for (const Level &l : levels_) all += l.ring.received();
    return pace_.turn_is_over(all);
  }

  std::array<Level, 3> levels_;
  detail::Pace pace_; ///< Of the receivers.
  detail::WaitList receivers_;
};

} // namespace qbuem
