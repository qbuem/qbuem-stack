#pragma once

/**
 * @file qbuem/shm/shm_broadcast.hpp
 * @brief One process tells many: every subscriber gets every message.
 * @defgroup qbuem_shm_broadcast SHMPublisher, SHMSubscriber
 * @ingroup qbuem_shm
 *
 * For prices, positions, states: things of which a new one matters more than an old one. The
 * publisher writes into a ring and never waits. A subscriber that is too slow misses messages,
 * and is told how many. Subscribers do not write to the ring, so one more of them costs the
 * publisher nothing as long as it is awake.
 *
 * @code
 * // One process
 * auto out = SHMPublisher<Tick>::create("ticks", 4096);
 * (*out)->publish(tick);
 *
 * // Any number of others
 * auto in = SHMSubscriber<Tick>::open("ticks");
 * while (auto tick = co_await (*in)->recv()) use(*tick);
 * if ((*in)->lost() != 0) ...
 * @endcode
 *
 * Each of them may be killed at any moment. If a publisher starts again it goes on with the same
 * ring, and the subscribers stay.
 *
 * If no message may be lost, use an `SHMChannel` for each receiver: there the sender waits.
 * @{
 */

#include <qbuem/common.hpp>
#include <qbuem/core/cpu_hints.hpp>
#include <qbuem/shm/process_id.hpp>
#include <qbuem/shm/shm_segment.hpp>
#include <qbuem/shm/shm_wait.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <new>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>

namespace qbuem::shm {

/// First bytes of the memory, "QBUEMBC1". Another layout has another number.
inline constexpr uint64_t kSHMBroadcastMagic = 0x3143424D45554251; // "QBUEMBC1": changes with the layout

/** @brief How many subscribers a publisher can have at a time. */
inline constexpr size_t kSHMMaxSubscribers = 64;

/** @brief Start of the memory. Except for `asleep` and `subscribers`, only the publisher writes to it. */
struct SHMBroadcastHeader {
  std::atomic<uint64_t> magic; ///< Written last.
  uint64_t capacity;           ///< Number of slots, a power of two.
  uint32_t slot_size; ///< Bytes from one slot to the next.
  uint32_t value_size; ///< Bytes of a message.
  /// Not 0: nothing more will come.
  std::atomic<uint32_t> closed;
  /// Who writes.
  detail::User publisher;
  alignas(kCacheLineSize) std::atomic<uint64_t> tail;   ///< Next position to write.
  alignas(kCacheLineSize) std::atomic<uint64_t> asleep; ///< A bit for each subscriber that must be woken.
  alignas(kCacheLineSize) std::array<detail::User, kSHMMaxSubscribers> subscribers; ///< Who reads.
};

namespace detail {

// To copy several words at once is several times faster for large messages. The language has no name for a copy of
// bytes that may change meanwhile, only for single words. What is read is thrown away if `seq` has changed, and the
// compiler cannot look through copy(); ThreadSanitizer would report it nevertheless.
#if defined(__SANITIZE_THREAD__)
inline constexpr bool kCopyAtOnce = false;
#elif defined(__has_feature)
#  if __has_feature(thread_sanitizer)
inline constexpr bool kCopyAtOnce = false;
#  else
inline constexpr bool kCopyAtOnce = true;
#  endif
#else
inline constexpr bool kCopyAtOnce = true;
#endif

/**
 * One message. `seq` is 2 * position + 1 while it is written, and one more when it is complete.
 * Readers copy it, and see by `seq` whether it was overwritten meanwhile. So its bytes are read
 * while they are written: that has to be done with atomics.
 */
template <typename T, bool AtOnce = kCopyAtOnce && (sizeof(T) > 64)>
struct alignas(kCacheLineAlign) BroadcastSlot {
  static constexpr size_t kWords = (sizeof(T) + 7) / 8;
  std::atomic<uint64_t> seq;
  std::array<std::atomic<uint64_t>, kWords> words;

  void write(const T &value) noexcept {
    const auto *from = reinterpret_cast<const char *>(&value);
    if constexpr (AtOnce) {
      copy(&words, from);
      return;
    }
    for (size_t i = 0; i < kWords; ++i) {
      uint64_t w = 0;
      std::memcpy(&w, from + i * 8, i + 1 < kWords ? 8 : sizeof(T) - i * 8);
      words[i].store(w, std::memory_order_relaxed);
    }
  }
  void read(T &value) const noexcept {
    auto *to = reinterpret_cast<char *>(&value);
    if constexpr (AtOnce) {
      copy(to, &words);
      return;
    }
    for (size_t i = 0; i < kWords; ++i) {
      const uint64_t w = words[i].load(std::memory_order_relaxed);
      std::memcpy(to + i * 8, &w, i + 1 < kWords ? 8 : sizeof(T) - i * 8);
    }
  }

private:
  static void copy(void *to, const void *from) noexcept {
    __asm__ volatile("" : "+r"(to), "+r"(from) : : "memory");
    std::memcpy(to, from, sizeof(T));
    __asm__ volatile("" : : : "memory");
  }
};

/// The memory, for both sides.
template <typename T>
struct BroadcastRing {
  using Slot = BroadcastSlot<T>;
  static constexpr size_t kRing = (sizeof(SHMBroadcastHeader) + alignof(Slot) - 1) / alignof(Slot) * alignof(Slot);

  SHMSegment seg;
  SHMBroadcastHeader *header = nullptr;
  Slot *slots = nullptr;
  uint64_t mask = 0;

  static Result<BroadcastRing> open(std::string_view name) {
    auto seg = SHMSegment::open(name);
    if (!seg) return std::unexpected(seg.error());
    // Another process has written this: believe nothing.
    const auto *h = static_cast<const SHMBroadcastHeader *>(seg->base());
    const auto bad = [](std::errc e) { return std::unexpected(std::make_error_code(e)); };
    if (seg->size() < kRing) return bad(std::errc::invalid_argument);
    const uint64_t magic = h->magic.load(std::memory_order_acquire);
    if (magic == 0) return bad(std::errc::resource_unavailable_try_again); // being made
    const uint64_t capacity = h->capacity;
    if (magic != kSHMBroadcastMagic || h->slot_size != sizeof(Slot) || h->value_size != sizeof(T) || capacity < 2 ||
        !std::has_single_bit(capacity) || capacity > (seg->size() - kRing) / sizeof(Slot))
      return bad(std::errc::invalid_argument);
    return at(std::move(*seg), capacity);
  }
  static Result<BroadcastRing> make(std::string_view name, uint64_t capacity) {
    auto seg = SHMSegment::create(name, kRing + capacity * sizeof(Slot));
    if (!seg) return std::unexpected(seg.error());
    BroadcastRing r = at(std::move(*seg), capacity);
    r.header->capacity = capacity;
    r.header->slot_size = sizeof(Slot);
    r.header->value_size = sizeof(T);
    for (uint64_t i = 0; i < capacity; ++i) r.slots[i].seq.store(0, std::memory_order_relaxed); // touch it
    return r;
  }
  static BroadcastRing at(SHMSegment s, uint64_t capacity) noexcept {
    BroadcastRing r;
    r.seg = std::move(s);
    r.header = static_cast<SHMBroadcastHeader *>(r.seg.base());
    r.slots = reinterpret_cast<Slot *>(static_cast<char *>(r.seg.base()) + kRing);
    r.mask = capacity - 1;
    // Map all pages now, and not when the first messages come.
    const auto page = static_cast<size_t>(::sysconf(_SC_PAGESIZE));
    const auto *p = static_cast<const volatile char *>(r.seg.base());
    for (size_t i = 0; i < kRing + capacity * sizeof(Slot); i += page) (void)p[i];
    return r;
  }
  Slot &operator[](uint64_t pos) const noexcept { return slots[pos & mask]; }
};

} // namespace detail

// ─── SHMPublisher ─────────────────────────────────────────────────────────────

/**
 * @brief The one that sends. See the top of this file.
 *
 * For one thread at a time.
 *
 * @tparam T Trivially copyable, and without pointers: they mean nothing to another process.
 */
template <typename T>
class SHMPublisher {
  static_assert(std::is_trivially_copyable_v<T> && std::is_default_constructible_v<T>, "messages are copied as bytes");

public:
  /// How open functions give it.
  using Ptr = std::unique_ptr<SHMPublisher>;

  /**
   * @brief Become the publisher of that name.
   *
   * If there was one before that has ended, its ring is used further with the capacity it has, and
   * its subscribers stay. Fails with `address_in_use` if there is one that still runs.
   *
   * @param name At most 26 characters on macOS, no '/'.
   * @param capacity Number of messages, rounded up to a power of two: how far a subscriber may be
   *        behind before it misses some.
   */
  static Result<Ptr> create(std::string_view name, size_t capacity) {
    if (capacity == 0 || capacity > (SIZE_MAX / 4) / sizeof(typename Ring::Slot)) return error(std::errc::invalid_argument);
    capacity = std::bit_ceil(std::max<size_t>(capacity, 2));
    for (int i = 0;; ++i) {
      auto ring = Ring::open(name);
      if (ring) {
        Ptr p(new SHMPublisher(name, std::move(*ring)));
        if (!p->begin()) return error(std::errc::address_in_use);
        return p;
      }
      if (ring.error() == std::errc::no_such_file_or_directory) {
        ring = Ring::make(name, capacity);
        if (ring) {
          Ptr p;
          try {
            p.reset(new SHMPublisher(name, std::move(*ring)));
          } catch (...) { // otherwise the name would stay for something that is only half made
            (void)unlink(name);
            throw;
          }
          SHMBroadcastHeader &h = *p->ring_.header;
          (void)p->begin();
          h.magic.store(kSHMBroadcastMagic, std::memory_order_release);
          return p;
        }
        if (ring.error() != std::errc::file_exists) return std::unexpected(ring.error());
      } else if (ring.error() != std::errc::resource_unavailable_try_again && ring.error() != std::errc::invalid_argument) {
        return std::unexpected(ring.error());
      }
      if (i == 200) return std::unexpected(ring.error()); // half made, by a process that was killed, or of another type
      ::usleep(500);                                      // another process is making it
    }
  }

  /** @brief Remove the name. Those who have it open can go on. */
  static Result<void> unlink(std::string_view name) noexcept {
    for (size_t i = 0; i < kSHMMaxSubscribers; ++i) detail::remove_fifo(name, "b", i); // see subscriber_suffix()
    return SHMSegment::unlink(name);
  }

  SHMPublisher(const SHMPublisher &) = delete;
  SHMPublisher &operator=(const SHMPublisher &) = delete;
  /** @brief Subscribers go on waiting, for another publisher. Call close() if they shall not. */
  ~SHMPublisher() {
    if (has_begun_) detail::leave_user(ring_.header->publisher);
  }

  /** @brief Tell all. Never waits. */
  void publish(const T &msg) noexcept {
    const uint64_t pos = next_++;
    auto &slot = ring_[pos];
    slot.seq.store(2 * pos + 1, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_release);
    slot.write(msg);
    slot.seq.store(2 * pos + 2); // and then look who sleeps: see SHMSubscriber
    ring_.header->tail.store(next_, std::memory_order_release);
    if (ring_.header->asleep.load() != 0) wake();
  }

  /** @brief That was all. Subscribers get what is in the ring, and then the end. */
  void close() noexcept {
    ring_.header->closed.store(1);
    wake();
  }

  /// Messages that the ring keeps for those who are slow.
  [[nodiscard]] size_t capacity() const noexcept { return static_cast<size_t>(ring_.mask + 1); }
  /** @brief How many messages there have been, also from publishers before this one. */
  [[nodiscard]] uint64_t count() const noexcept { return next_; }

private:
  using Ring = detail::BroadcastRing<T>;
  static std::unexpected<std::error_code> error(std::errc e) { return std::unexpected(std::make_error_code(e)); }

  SHMPublisher(std::string_view name, Ring ring) : name_(name), ring_(std::move(ring)) {}
  /// False if there is another.
  bool begin() noexcept {
    if (!detail::become_user(ring_.header->publisher)) return false;
    has_begun_ = true;
    next_ = ring_.header->tail.load();
    // The one before was killed after it completed a message and before it counted it.
    if (ring_[next_].seq.load() == 2 * next_ + 2) ring_.header->tail.store(++next_);
    ring_.header->closed.store(0);
    return true;
  }
  bool has_begun_ = false;

  void wake() noexcept {
    for (uint64_t who = ring_.header->asleep.exchange(0); who != 0; who &= who - 1) {
      const auto i = static_cast<size_t>(std::countr_zero(who));
      auto &fifo = fifos_[i];
      if (!fifo) {
        fifo.reset(new (std::nothrow) detail::WakeFifo);
        if (!fifo) continue; // it will look by itself
        if (!fifo->open((detail::fifo_name(name_) << "b" << i).c_str(), false)) {
          fifo.reset(); // no more fds: the same
          continue;
        }
      }
      fifo->wake();
    }
  }

  std::string name_;
  Ring ring_;
  uint64_t next_ = 0;
  std::array<std::unique_ptr<detail::WakeFifo>, kSHMMaxSubscribers> fifos_;
};

// ─── SHMSubscriber ────────────────────────────────────────────────────────────

/// Where a subscriber begins.
enum class From : uint8_t {
  Next,   ///< The first one that is published from now on.
  Oldest, ///< The oldest that is still there. Up to half of the capacity.
};

/**
 * @brief One that receives. See the top of this file.
 *
 * For one coroutine at a time; `stop()` and `set_spin()` may be called from any thread.
 */
template <typename T>
class SHMSubscriber : public Waitable {
  static_assert(std::is_trivially_copyable_v<T> && std::is_default_constructible_v<T>, "messages are copied as bytes");

public:
  /// How open functions give it.
  using Ptr = std::unique_ptr<SHMSubscriber>;

  /** @brief With which message to begin. */
  using From = shm::From;

  /** @brief Fails with `no_such_file_or_directory` if there has been no publisher yet. */
  static Result<Ptr> open(std::string_view name, From from = From::Next) {
    auto ring = Ring::open(name);
    if (!ring) return std::unexpected(ring.error());
    for (size_t i = 0; i < kSHMMaxSubscribers; ++i) {
      if (!detail::become_user(ring->header->subscribers[i])) continue;
      detail::UserGuard me(ring->header->subscribers[i]);
      Ptr s(new SHMSubscriber(std::move(*ring), i));
      me.keep(); // the subscriber leaves now
      if (auto r = s->fifo_.open(detail::fifo_path(name, detail::subscriber_suffix(i)), true); !r) return std::unexpected(r.error());
      const uint64_t tail = s->ring_.header->tail.load(std::memory_order_acquire);
      s->next_ = from == From::Next ? tail : tail - std::min(tail, s->ring_.mask / 2 + 1);
      return s;
    }
    return std::unexpected(std::make_error_code(std::errc::no_buffer_space));
  }

  SHMSubscriber(const SHMSubscriber &) = delete;
  SHMSubscriber &operator=(const SHMSubscriber &) = delete;
  ~SHMSubscriber() {
    ring_.header->asleep.fetch_and(~bit());
    detail::leave_user(ring_.header->subscribers[number_]);
  }

  /** @brief The next message if there is one. */
  std::optional<T> try_recv() noexcept {
    std::optional<T> out;
    // So many times it cannot be overtaken by a publisher that works. If somebody has damaged the memory it would go on for ages.
    for (uint64_t left = 4 * ring_.mask + 64; left > 0; --left) {
      auto &slot = ring_[next_];
      const uint64_t want = 2 * next_ + 2;
      const uint64_t seq = slot.seq.load();
      if (static_cast<int64_t>(seq - want) < 0) return out;
      if (seq == want) {
        slot.read(out.emplace());
        std::atomic_thread_fence(std::memory_order_acquire);
        if (slot.seq.load(std::memory_order_relaxed) == want) {
          ++next_;
          return out;
        }
        out.reset();
      }
      // Overwritten. Go on with one that will not be so soon.
      const uint64_t tail = ring_.header->tail.load(std::memory_order_acquire);
      const uint64_t to = tail - std::min(tail, ring_.mask / 2 + 1);
      const uint64_t skip = static_cast<int64_t>(to - next_) > 0 ? to - next_ : 1;
      next_ += skip;
      lost_ += skip;
    }
    return out;
  }

  /** @brief The newest message, if there is one that has not been received. Those before it are left out. */
  std::optional<T> try_recv_latest() noexcept {
    const uint64_t tail = ring_.header->tail.load(std::memory_order_acquire);
    if (static_cast<int64_t>(tail - next_) > 1) next_ = tail - 1;
    auto out = try_recv();
    for (uint64_t left = ring_.mask; out && left > 0; --left) { // or a fast publisher would keep it here
      auto newer = try_recv();
      if (!newer) break;
      out = newer;
    }
    return out;
  }

  /**
   * @brief The next message. `co_await` it: `std::optional<T>`.
   *
   * Empty when the publisher has called close() and nothing is left, or after `stop()`. If the
   * publisher ends without close(), that waits for the next one.
   */
  auto recv() noexcept { return detail::ShmWait<SHMSubscriber, Receiving>(*this, Receiving{}); }

  /** @brief How many messages this one has missed because it was too slow. */
  [[nodiscard]] uint64_t lost() const noexcept { return lost_; }
  /// Is there still a publisher?
  [[nodiscard]] bool is_open() const noexcept { return ring_.header->closed.load() == 0; }
  /** @brief Whether there is a publisher, and its process has not ended. A system call: not for every message. */
  [[nodiscard]] bool has_publisher() const noexcept {
    const auto &p = ring_.header->publisher;
    return p.who.load() != 0 && !detail::user_has_ended(p);
  }
  /// Messages that the ring keeps for those who are slow.
  [[nodiscard]] size_t capacity() const noexcept { return static_cast<size_t>(ring_.mask + 1); }

private:
  template <typename Channel, typename Op>
  friend class detail::ShmWait;
  using Ring = detail::BroadcastRing<T>;

  struct Receiving {
    std::optional<T> result;
    bool attempt(SHMSubscriber &c) noexcept {
      const bool closed = !c.is_open(); // before: what was sent until then must not be missed
      result = c.try_recv();
      return result.has_value() || closed || c.stopped_.load();
    }
    // First the bit, then a look at the ring. The publisher does it the other way round, and all
    // of that is sequentially consistent, so one of the two sees the other.
    void announce(SHMSubscriber &c) noexcept { c.ring_.header->asleep.fetch_or(c.bit()); }
    void retract(SHMSubscriber &c) noexcept { c.ring_.header->asleep.fetch_and(~c.bit()); }
    detail::WakeFifo &fifo(SHMSubscriber &c) noexcept { return c.fifo_; }
    std::optional<T> take() noexcept { return std::move(result); }
  };

  SHMSubscriber(Ring ring, size_t number) noexcept : ring_(std::move(ring)), number_(number) {}
  [[nodiscard]] uint64_t bit() const noexcept { return uint64_t{1} << number_; }
  void look_for_ended() noexcept {} // nobody can hold anything

  Ring ring_;
  size_t number_;
  uint64_t next_ = 0;
  uint64_t lost_ = 0;
  detail::WakeFifo fifo_;
};

} // namespace qbuem::shm

/** @} */
