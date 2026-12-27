#pragma once

/**
 * @file qbuem/shm/shm_channel.hpp
 * @brief Channel between processes of one machine, in shared memory.
 * @defgroup qbuem_shm_channel SHMChannel
 * @ingroup qbuem_shm
 *
 * A ring of messages in memory that all processes map. Any number of them may send and receive;
 * each message goes to one receiver. While messages are there, no system call is made and nothing
 * is copied but the message itself, into the ring.
 *
 * Whoever has to wait lets its reactor look at the ring. Only when the reactor has nothing else to
 * do and goes to sleep must it be woken, by a byte in a FIFO (a named pipe): a system call on both
 * sides. With `Reactor::set_busy_poll()` that happens rarely or never.
 *
 * @code
 * // One process
 * auto ch = SHMChannel<Order>::create("orders", 1024);
 * co_await (*ch)->send(order);
 *
 * // Another
 * auto ch = SHMChannel<Order>::open("orders");
 * while (auto order = co_await (*ch)->recv()) use((*order)->price); // read in the ring itself
 * @endcode
 *
 * ## Limits
 * - Memory and FIFOs belong to the user who made them (mode 0600). Processes of that user are
 *   trusted: `open()` checks the header, but a message can be changed by them while it is read.
 * - They stay until `unlink()`, also when all processes have ended.
 * - A process may be killed at any moment. What it was sending, or had received and not given back,
 *   is lost; the others go on after some 10 ms if they keep asking, after a second if they sleep.
 *   This works between processes that can see each other, not between containers with process
 *   numbers of their own: there the channel stops when it gets to that message.
 * - After `fork()` the child opens the channel for itself.
 * @{
 */

#include <qbuem/common.hpp>
#include <qbuem/core/cpu_hints.hpp>
#include <qbuem/core/task.hpp>
#include <qbuem/shm/process_id.hpp>
#include <qbuem/shm/shm_segment.hpp>
#include <qbuem/shm/shm_wait.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <unistd.h>
#include <utility>

namespace qbuem::shm {

// ─── Layout ───────────────────────────────────────────────────────────────────

/// First bytes of the memory, "QBUEMCH5". Another layout has another number.
inline constexpr uint64_t kSHMMagic = 0x3548434D45554251; // "QBUEMCH5": changes with the layout

/** @brief Who uses a channel: each object that has it open. */
using SHMUser = detail::User;
/// Objects that can have a channel open at the same time, in all processes.
inline constexpr size_t kSHMMaxUsers = 511;

/** @brief Start of the memory of a channel. What senders and receivers write is in lines of its own. */
struct SHMHeader {
  std::atomic<uint64_t> magic; ///< Written last by `create()`.
  uint64_t capacity;           ///< Number of slots, a power of two.
  uint32_t slot_size; ///< Bytes from one slot to the next.
  uint32_t value_size; ///< Bytes of a message.
  /// Not 0: nothing more can be sent.
  std::atomic<uint32_t> closed;
  std::atomic<uint32_t> receivers_waiting; ///< Asleep, and no byte has been sent for them yet.
  std::atomic<uint32_t> senders_waiting; ///< The same for those who wait for room.
  // Position * 4096 + who took the one before it.
  alignas(kCacheLineSize) std::atomic<uint64_t> tail; ///< Next position to send to.
  alignas(kCacheLineSize) std::atomic<uint64_t> head; ///< Next position to receive from.
  alignas(kCacheLineSize) std::array<SHMUser, kSHMMaxUsers + 1> users; ///< The first is not used.
};

/**
 * @brief One message.
 *
 * `seq` says for which position the slot is (the upper 52 bits), what state it is in (the lowest
 * two), and a user (the ten between).
 *
 * A position is taken by moving `tail` or `head` past it, together with the number of the user.
 * That is all: with one sender nothing has to wait for the memory of another CPU. If the next one
 * is taken by another user, that one first writes into the slot who has it, unless it is finished.
 * So for each position that was taken and not finished one can tell by whom: see `owner_of()`.
 */
template <typename T>
struct alignas(kCacheLineAlign) alignas(T) SHMSlot {
  /// See above.
  std::atomic<uint64_t> seq;
  /// The message.
  T value;
};

static_assert(std::atomic<uint64_t>::is_always_lock_free && std::atomic<uint32_t>::is_always_lock_free);

namespace detail {

enum SlotState : uint64_t {
  kFree = 0,    ///< Or being written, by the user that took the position.
  kWriting = 1, ///< Being written, by the user in the slot.
  kReady = 2,   ///< Or being read.
  kReading = 3, ///< Being read, by the user in the slot.
};
constexpr uint64_t slot_word(uint64_t pos, SlotState state, uint64_t owner = 0) noexcept { return pos << 12U | owner << 2U | state; }
constexpr SlotState slot_state(uint64_t word) noexcept { return static_cast<SlotState>(word & 3U); }
constexpr uint64_t position_of(uint64_t word) noexcept { return word >> 12U; }
constexpr uint64_t slot_owner(uint64_t word) noexcept { return word >> 2U & 0x3ffU; }
/// How far the position of a slot is ahead of `pos`. Both wrap.
constexpr int64_t slot_ahead(uint64_t word, uint64_t pos) noexcept { return static_cast<int64_t>((word >> 12U << 12U) - (pos << 12U)) / 4096; }

} // namespace detail

// ─── SHMView ──────────────────────────────────────────────────────────────────

template <typename T>
class SHMChannel;

/**
 * @brief A received message, still in the ring. Its slot becomes free when this is destroyed.
 *
 * Do not keep it for long: senders cannot go past it. It must not outlive the channel object.
 */
template <typename T>
class SHMView {
public:
  SHMView(SHMView &&o) noexcept : channel_(std::exchange(o.channel_, nullptr)), value_(o.value_), pos_(o.pos_) {}
  SHMView &operator=(SHMView &&o) noexcept {
    SHMView other(std::move(o)); // takes the old message with it, whose slot is free at once
    std::swap(channel_, other.channel_);
    std::swap(value_, other.value_);
    std::swap(pos_, other.pos_);
    return *this;
  }
  SHMView(const SHMView &) = delete;
  SHMView &operator=(const SHMView &) = delete;
  ~SHMView() {
    if (channel_ != nullptr) channel_->release(pos_);
  }

  /// The message.
  const T &operator*() const noexcept { return *value_; }
  /// The message.
  const T *operator->() const noexcept { return value_; }
  /// The message.
  [[nodiscard]] const T *get() const noexcept { return value_; }
  bool operator==(std::nullptr_t) const noexcept { return channel_ == nullptr; }

private:
  friend class SHMChannel<T>;
  SHMView(SHMChannel<T> *c, const T *v, uint64_t pos) noexcept : channel_(c), value_(v), pos_(pos) {}

  SHMChannel<T> *channel_;
  const T *value_;
  uint64_t pos_;
};

// ─── SHMChannel ───────────────────────────────────────────────────────────────

/**
 * @brief Channel in shared memory: see the top of this file.
 *
 * All functions may be called from any thread. A slot takes a cache line at least.
 *
 * @tparam T Trivially copyable, and without pointers: they mean nothing to another process.
 */
template <typename T>
class SHMChannel : public Waitable {
  static_assert(std::is_trivially_copyable_v<T>, "messages are copied as bytes");
  static_assert(alignof(T) <= 4096);
  using Slot = SHMSlot<T>;

public:
  /// How create() and open() give it.
  using Ptr = std::unique_ptr<SHMChannel>;
  /// A received message in the ring.
  using View = SHMView<T>;

  ~SHMChannel() {
    if (me_ != 0) detail::leave_user(header_->users[me_]);
  }
  SHMChannel(const SHMChannel &) = delete;
  SHMChannel &operator=(const SHMChannel &) = delete;

  /**
   * @brief Make a new channel. One of the same name is replaced: those who have it keep the old one.
   * @param name At most 30 characters on macOS, no '/'.
   * @param capacity Number of messages, rounded up to a power of two.
   */
  static Result<Ptr> create(std::string_view name, size_t capacity) {
    if (auto r = unlink(name); !r) return std::unexpected(r.error());
    return make(name, capacity);
  }

  /** @brief Use a channel that another has made. Fails if it holds messages of another size. */
  static Result<Ptr> open(std::string_view name) {
    auto seg = SHMSegment::open(name);
    if (!seg) return std::unexpected(seg.error());
    // Another process has written this: believe nothing.
    const auto *h = static_cast<const SHMHeader *>(seg->base());
    if (seg->size() < kRing) return invalid();
    if (h->magic.load(std::memory_order_acquire) == 0)
      return std::unexpected(std::make_error_code(std::errc::resource_unavailable_try_again)); // being made
    const uint64_t capacity = h->capacity;
    if (h->magic.load() != kSHMMagic || h->slot_size != sizeof(Slot) || h->value_size != sizeof(T) ||
        !std::has_single_bit(capacity) || capacity > (seg->size() - kRing) / sizeof(Slot))
      return invalid();
    return finish(name, std::move(*seg), capacity, false);
  }

  /**
   * @brief `open()`, or `create()` if there is none: for peers that start in any order.
   *
   * A closed channel is opened again, with the messages that are left in it.
   */
  static Result<Ptr> open_or_create(std::string_view name, size_t capacity) {
    for (detail::HalfMade half(name);;) {
      auto r = open(name);
      if (r) {
        (*r)->header_->closed.store(0);
        return r;
      }
      if (r.error() == std::errc::no_such_file_or_directory) {
        r = make(name, capacity);
        if (r || r.error() != std::errc::file_exists) return r;
      } else if (r.error() != std::errc::resource_unavailable_try_again && r.error() != std::errc::invalid_argument) {
        return r;
      }
      if (!half.look_again()) return r;
    }
  }

  /** @brief Remove the name. Processes that have the channel can go on using it. */
  static Result<void> unlink(std::string_view name) noexcept {
    const detail::MakerLock lock(name); // nobody makes it anew before the FIFOs are gone, too
    return remove(name);
  }

  /** @brief Bytes of shared memory for so many messages. */
  static constexpr size_t segment_size(size_t capacity) noexcept { return kRing + std::bit_ceil(capacity) * sizeof(Slot); }

  // ── Sending ──────────────────────────────────────────────────────────────

  /** @brief Send if there is room. False if the channel is full or closed. */
  bool try_send(const T &msg) noexcept {
    return try_send_with([&](T &slot) { std::memcpy(static_cast<void *>(&slot), &msg, sizeof(T)); });
  }

  /**
   * @brief Send a message that is written in the ring itself, by `write(T&)`.
   *
   * What the slot held before is still there. Receivers of later messages wait for this one, so
   * be quick, and do not throw.
   */
  template <typename F>
  bool try_send_with(F &&write) noexcept {
    if (!put(std::forward<F>(write))) return false;
    wake_one(header_->receivers_waiting, receivers_);
    return true;
  }

  /** @brief Send as many as there is room for, from the first on. Returns how many. */
  size_t send_batch(std::span<const T> msgs) noexcept {
    size_t n = 0;
    while (n < msgs.size() && put([&](T &slot) { std::memcpy(static_cast<void *>(&slot), &msgs[n], sizeof(T)); })) ++n;
    for (size_t i = 0; i < n && header_->receivers_waiting.load() != 0; ++i) wake_one(header_->receivers_waiting, receivers_);
    return n;
  }

  /** @brief Send, and wait for room if there is none. `co_await` it: `Result<void>`, `broken_pipe` if closed. */
  auto send(const T &msg) noexcept { return Wait<Sending>(*this, Sending{&msg}); }

  // ── Receiving ────────────────────────────────────────────────────────────

  /** @brief The next message if there is one. */
  std::optional<View> try_recv() noexcept {
    uint64_t head = header_->head.load(std::memory_order_relaxed);
    for (;;) {
      const uint64_t pos = detail::position_of(head);
      Slot &slot = at(pos);
      const uint64_t word = slot.seq.load();
      const int64_t ahead = detail::slot_ahead(word, pos);
      if (ahead == 0 && detail::slot_state(word) == detail::kReady) {
        if (take(header_->head, head, detail::kReady)) return View(this, &slot.value, pos);
      } else if (ahead <= 0) {
        if (!stuck()) return std::nullopt;
        head = header_->head.load(std::memory_order_relaxed);
      } else {
        const uint64_t now = header_->head.load(std::memory_order_relaxed);
        // Still the same: the message was lost with its sender, and the slot is free for later.
        if (now != head) head = now;
        else if (ahead > static_cast<int64_t>(mask_ + 1)) return std::nullopt; // impossible, unless somebody has damaged the memory
        else (void)take(header_->head, head, detail::kReady);
      }
    }
  }

  /** @brief Copy the next messages into `out`, as many as there are and fit. Returns how many. */
  size_t try_recv_batch(std::span<T> out) noexcept {
    size_t n = 0;
    while (n < out.size()) {
      auto v = try_recv();
      if (!v) break;
      std::memcpy(static_cast<void *>(&out[n++]), v->get(), sizeof(T));
    }
    return n;
  }

  /**
   * @brief The next message. `co_await` it: `std::optional<SHMView<T>>`.
   *
   * Empty when the channel is closed and nothing is left, or after `stop()`.
   */
  auto recv() noexcept { return Wait<Receiving>(*this, Receiving{}); }

  // ── State ────────────────────────────────────────────────────────────────

  /** @brief No more messages, from any process. What has been sent can still be received. */
  void close() noexcept {
    header_->closed.store(1);
    wake_all(header_->receivers_waiting, receivers_);
    wake_all(header_->senders_waiting, senders_);
  }

  /// Has nobody closed the channel?
  [[nodiscard]] bool is_open() const noexcept { return header_->closed.load() == 0; }
  /** @brief Messages in the ring, about. */
  [[nodiscard]] size_t size_approx() const noexcept {
    const uint64_t tail = header_->tail.load(std::memory_order_relaxed);
    const int64_t n = detail::slot_ahead(tail, detail::position_of(header_->head.load(std::memory_order_relaxed)));
    return static_cast<size_t>(std::clamp<int64_t>(n, 0, static_cast<int64_t>(mask_ + 1)));
  }
  /// Messages that it has room for.
  [[nodiscard]] size_t capacity() const noexcept { return static_cast<size_t>(mask_ + 1); }

private:
  friend View;
  template <typename Channel, typename Op>
  friend class detail::ShmWait;
  template <typename Op>
  using Wait = detail::ShmWait<SHMChannel, Op>;
  template <typename F>
  bool put(F &&write) noexcept {
    if (header_->closed.load(std::memory_order_relaxed) != 0) return false;
    uint64_t tail = header_->tail.load(std::memory_order_relaxed);
    for (;;) {
      const uint64_t pos = detail::position_of(tail);
      Slot &slot = at(pos);
      const int64_t ahead = detail::slot_ahead(slot.seq.load(), pos);
      if (ahead == 0) {
        if (!take(header_->tail, tail, detail::kFree)) continue;
        std::forward<F>(write)(slot.value);
        slot.seq.store(detail::slot_word(pos, detail::kReady, me_));
        return true;
      }
      if (ahead < 0 && !stuck()) return false; // full
      const uint64_t now = header_->tail.load(std::memory_order_relaxed);
      if (ahead > 0 && now == tail) return false; // impossible, unless somebody has damaged the memory
      tail = now;
    }
  }

  /// Take the position at `end`, which is `tail` or `head`. If not, `was` is what it is now.
  bool take(std::atomic<uint64_t> &end, uint64_t &was, detail::SlotState unfinished) noexcept {
    const uint64_t pos = detail::position_of(was);
    const uint64_t other = detail::slot_owner(was);
    if (other != me_ && other != 0) {
      // Were it killed from now on, nobody could tell any more that it has the one before.
      Slot &before = at(pos - 1);
      uint64_t word = before.seq.load(std::memory_order_relaxed);
      if (detail::slot_ahead(word, pos - 1) == 0 && detail::slot_state(word) == unfinished)
        before.seq.compare_exchange_strong(word, detail::slot_word(pos - 1, static_cast<detail::SlotState>(unfinished + 1), other));
    }
    const uint64_t next = detail::slot_word(pos + 1, detail::kFree, me_);
    // Whoever sees that this one has it must also see what was written into the slot before.
    if (other != me_) return end.compare_exchange_weak(was, next, std::memory_order_release, std::memory_order_relaxed);
    return end.compare_exchange_weak(was, next, std::memory_order_relaxed); // an order would cost a lot
  }

  // ── Processes that were killed ───────────────────────────────────────────

  /// Nothing to receive, or no room. Now and then see whether that is because of somebody who took a
  /// position and has not finished for some time, and if so whether it still runs.
  /// True if a slot has been freed.
  bool stuck() noexcept {
    const uint32_t looks = idle_looks_.load(std::memory_order_relaxed); // if threads count wrongly, no matter
    idle_looks_.store(looks + 1, std::memory_order_relaxed);
    if ((looks & 63U) != 0) return false;
    const auto now = std::chrono::steady_clock::now().time_since_epoch();
    if (now < std::chrono::steady_clock::duration(look_next_.load(std::memory_order_relaxed))) return false;
    look_next_.store((now + std::chrono::milliseconds(10)).count(), std::memory_order_relaxed);
    return look_for_ended();
  }
  /// Who has position `pos`, that was taken by moving `end` and is unfinished? `word` is what its slot says.
  [[nodiscard]] uint64_t owner_of(uint64_t pos, uint64_t word, const std::atomic<uint64_t> &end) const noexcept {
    if ((word & 1U) != 0) return detail::slot_owner(word);
    // The next one was taken by the same user, or it would be in the slot.
    const uint64_t state = detail::slot_state(word);
    for (uint64_t i = 1; i <= mask_; ++i) {
      const uint64_t last = end.load();
      if (detail::slot_ahead(last, pos + i) <= 0) return detail::slot_owner(last);
      const uint64_t next = at(pos + i).seq.load();
      if (detail::slot_ahead(next, pos + i) != 0 || detail::slot_state(next) != state) return detail::slot_owner(next);
    }
    return detail::slot_owner(end.load());
  }
  /// Free the slot of `pos` if whoever took it by moving `end` has ended, and is `user` if that is not 0.
  bool free_if_ended(uint64_t pos, detail::SlotState unfinished, const std::atomic<uint64_t> &end, uint64_t user = 0) noexcept {
    if (detail::slot_ahead(end.load(), pos) <= 0) return false; // not taken
    Slot &slot = at(pos);
    uint64_t word = slot.seq.load();
    if (detail::slot_ahead(word, pos) != 0 || (word & 2U) != (unfinished & 2U)) return false; // finished
    const uint64_t owner = owner_of(pos, word, end);
    if ((user != 0 && owner != user) || !has_ended(owner)) return false;
    // If somebody else has it after all, or it was finished before the end, this fails.
    if (!slot.seq.compare_exchange_strong(word, detail::slot_word(pos + mask_ + 1, detail::kFree, owner))) return false;
    wake_all(header_->receivers_waiting, receivers_); // there may be messages behind it
    wake_all(header_->senders_waiting, senders_);
    return true;
  }
  /// Those that the channel waits for: the oldest message, and the slot that is to be free next.
  bool look_for_ended() noexcept {
    const bool a = free_if_ended(detail::position_of(header_->head.load()), detail::kFree, header_->tail);
    const bool b = free_if_ended(detail::position_of(header_->tail.load()) - mask_ - 1, detail::kReady, header_->head);
    return a || b;
  }
  [[nodiscard]] bool has_ended(uint64_t user) const noexcept {
    if (user == 0 || user > kSHMMaxUsers) return false;
    return detail::user_has_ended(header_->users[user]);
  }
  /// Enter this object into the list of users. False if that is full.
  bool enter() noexcept {
    for (size_t i = 1; i <= kSHMMaxUsers; ++i) {
      SHMUser &u = header_->users[i];
      if (u.who.load(std::memory_order_acquire) != 0) {
        if (!has_ended(i)) continue;
        // Nothing may be left that has its number.
        const uint64_t end = detail::position_of(header_->tail.load());
        for (uint64_t k = 1; k <= mask_ + 1; ++k) {
          (void)free_if_ended(end - k, detail::kFree, header_->tail, i);
          (void)free_if_ended(end - k, detail::kReady, header_->head, i);
        }
      }
      if (!detail::become_user(u)) continue;
      me_ = i;
      return true;
    }
    return false;
  }

  static constexpr size_t kRing = (sizeof(SHMHeader) + alignof(Slot) - 1) / alignof(Slot) * alignof(Slot);

  SHMChannel(SHMSegment seg, uint64_t capacity) noexcept
      : seg_(std::move(seg)), header_(static_cast<SHMHeader *>(seg_.base())),
        ring_(reinterpret_cast<Slot *>(static_cast<char *>(seg_.base()) + kRing)), mask_(capacity - 1) {}

  static std::unexpected<std::error_code> invalid() { return std::unexpected(std::make_error_code(std::errc::invalid_argument)); }

  // The memory first. Whoever is killed after that leaves FIFOs, which the next one uses. Memory without them would look
  // complete, and nobody could open it or make another.
  static Result<void> remove(std::string_view name) noexcept {
    auto r = SHMSegment::unlink(name);
    detail::remove_fifo(name, "r");
    detail::remove_fifo(name, "s");
    return r;
  }
  static Result<Ptr> make(std::string_view name, size_t capacity) {
    if (capacity == 0 || capacity > (SIZE_MAX / 4) / sizeof(Slot)) return invalid();
    capacity = std::bit_ceil(capacity);
    const detail::MakerLock lock(name);
    auto seg = SHMSegment::create(name, segment_size(capacity));
    if (!seg) return std::unexpected(seg.error());
    Result<Ptr> r = std::unexpected(std::error_code());
    try {
      r = finish(name, std::move(*seg), capacity, true);
    } catch (...) { // otherwise the name would stay for something that is only half made
      (void)remove(name);
      throw;
    }
    if (!r) {
      (void)remove(name);
      return r;
    }
    SHMHeader &h = *(*r)->header_; // all zero so far, but for this user
    h.capacity = capacity;
    h.slot_size = sizeof(Slot);
    h.value_size = sizeof(T);
    for (uint64_t i = 1; i < capacity; ++i) (*r)->ring_[i].seq.store(detail::slot_word(i, detail::kFree), std::memory_order_relaxed);
    h.magic.store(kSHMMagic, std::memory_order_release);
    return r;
  }

  static Result<Ptr> finish(std::string_view name, SHMSegment seg, uint64_t capacity, bool create) {
    Ptr c(new SHMChannel(std::move(seg), capacity));
    if (auto r = c->receivers_.open(detail::fifo_path(name, "r"), create); !r) return std::unexpected(r.error());
    if (auto r = c->senders_.open(detail::fifo_path(name, "s"), create); !r) return std::unexpected(r.error());
    if (!c->enter()) return std::unexpected(std::make_error_code(std::errc::no_buffer_space));
    if (!create) { // map all pages now, and not when the first messages come
      const auto page = static_cast<size_t>(::sysconf(_SC_PAGESIZE));
      const auto *p = static_cast<const volatile char *>(c->seg_.base());
      for (size_t i = 0; i < segment_size(capacity); i += page) (void)p[i];
    }
    return c;
  }

  [[nodiscard]] Slot &at(uint64_t pos) const noexcept { return ring_[pos & mask_]; }

  void release(uint64_t pos) noexcept {
    at(pos).seq.store(detail::slot_word(pos + mask_ + 1, detail::kFree, me_));
    wake_one(header_->senders_waiting, senders_);
  }

  // A sleeper adds itself to the count, then looks at the ring once more. Here the ring has been
  // changed before the count is read. All of that is sequentially consistent, so one of the two
  // sees the other. Each byte takes one from the count.
  static bool take_one(std::atomic<uint32_t> &waiting) noexcept {
    uint32_t n = waiting.load();
    while (n != 0)
      if (waiting.compare_exchange_weak(n, n - 1)) return true;
    return false;
  }
  static void wake_one(std::atomic<uint32_t> &waiting, const detail::WakeFifo &fifo) noexcept {
    if (waiting.load() != 0 && take_one(waiting)) fifo.wake();
  }
  static void wake_all(std::atomic<uint32_t> &waiting, const detail::WakeFifo &fifo) noexcept {
    for (uint32_t n = std::min<uint32_t>(waiting.exchange(0), 4096); n != 0; --n) fifo.wake();
  }

  struct Receiving {
    std::optional<View> result;
    bool attempt(SHMChannel &c) noexcept {
      const bool closed = !c.is_open(); // before: what was sent until then must not be missed
      result = c.try_recv();
      return result.has_value() || closed || c.stopped_.load();
    }
    void announce(SHMChannel &c) noexcept { c.header_->receivers_waiting.fetch_add(1); }
    void retract(SHMChannel &c) noexcept { (void)take_one(c.header_->receivers_waiting); }
    detail::WakeFifo &fifo(SHMChannel &c) noexcept { return c.receivers_; }
    std::optional<View> take() noexcept { return std::move(result); }
  };
  struct Sending {
    const T *msg;
    bool sent = false;
    bool attempt(SHMChannel &c) noexcept {
      sent = c.try_send(*msg);
      return sent || !c.is_open() || c.stopped_.load();
    }
    void announce(SHMChannel &c) noexcept { c.header_->senders_waiting.fetch_add(1); }
    void retract(SHMChannel &c) noexcept { (void)take_one(c.header_->senders_waiting); }
    detail::WakeFifo &fifo(SHMChannel &c) noexcept { return c.senders_; }
    Result<void> take() noexcept {
      if (!sent) return std::unexpected(std::make_error_code(std::errc::broken_pipe));
      return {};
    }
  };

  SHMSegment seg_;
  SHMHeader *header_;
  Slot *ring_;
  uint64_t mask_;
  uint64_t me_ = 0; ///< In the list of users.
  alignas(kCacheLineSize) std::atomic<uint32_t> idle_looks_{0}; ///< See stuck().
  std::atomic<std::chrono::steady_clock::rep> look_next_{0};
  alignas(kCacheLineSize) detail::WakeFifo receivers_;
  detail::WakeFifo senders_;
};

} // namespace qbuem::shm

/** @} */
