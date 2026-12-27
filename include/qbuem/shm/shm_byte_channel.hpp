#pragma once

/**
 * @file qbuem/shm/shm_byte_channel.hpp
 * @brief Messages of any length from one process to another.
 * @defgroup qbuem_shm_bytes SHMSender, SHMReceiver
 * @ingroup qbuem_shm
 *
 * For text, JSON, frames of a protocol: whatever has no fixed size. One sender and one receiver. A
 * message takes 8 bytes more than it has, rounded up to 8, and is written and read where it lies.
 *
 * @code
 * // One process
 * auto out = SHMSender::create("log", 1 << 20);
 * co_await (*out)->send(text);
 *
 * // or without a copy
 * if (auto room = (*out)->prepare(200)) (*out)->commit(format_into(*room));
 *
 * // The other
 * auto in = SHMReceiver::open("log");
 * while (auto msg = co_await (*in)->recv()) use(msg->text());
 * @endcode
 *
 * Each of them may be killed at any moment, and may start again: it goes on where the one before
 * it was. A message that was not committed never was. One that was being read is received again.
 * @{
 */

#include <qbuem/common.hpp>
#include <qbuem/core/cpu_hints.hpp>
#include <qbuem/shm/process_id.hpp>
#include <qbuem/shm/shm_segment.hpp>
#include <qbuem/shm/shm_wait.hpp>

#include <algorithm>
#include <atomic>
#include <bit>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <system_error>
#include <utility>

namespace qbuem::shm {

/// First bytes of the memory, "QBUEMYB1". Another layout has another number.
inline constexpr uint64_t kSHMBytesMagic = 0x3142594D45554251; // "QBUEMYB1": changes with the layout

/** @brief Start of the memory. The bytes follow it. */
struct SHMBytesHeader {
  std::atomic<uint64_t> magic; ///< Written last.
  uint64_t capacity;           ///< Bytes, a power of two.
  std::atomic<uint32_t> closed; ///< Not 0: nothing more will come.
  std::atomic<uint32_t> receiver_waits; ///< Asleep, and no byte has been sent for it yet.
  std::atomic<uint32_t> sender_waits; ///< The sender sleeps and must be woken.
  detail::User sender; ///< Who sends.
  /// Who receives.
  detail::User receiver;
  alignas(kCacheLineSize) std::atomic<uint64_t> tail; ///< Up to here there are messages, or a few more.
  alignas(kCacheLineSize) std::atomic<uint64_t> head; ///< Up to here they have been read.
};

namespace detail {

/**
 * What both sides have in common.
 *
 * A message begins with a word: 0 as long as it is not there, then its length + 1. The receiver
 * looks at nothing else, so a short message comes with a single cache line. Before a word is
 * set, the one behind the message is made 0. A message is never cut: if it does not fit before
 * the end of the memory, a word there says so, and it is at the beginning.
 */
class ByteRing {
public:
  static constexpr uint64_t kSkip = ~uint64_t{0};
  static constexpr size_t kWord = 8;
  static constexpr size_t kRing = (sizeof(SHMBytesHeader) + kCacheLineSize - 1) / kCacheLineSize * kCacheLineSize;

  SHMSegment seg;
  SHMBytesHeader *header = nullptr;
  std::byte *bytes = nullptr;
  uint64_t capacity = 0;

  static Result<ByteRing> open(std::string_view name) {
    auto seg = SHMSegment::open(name);
    if (!seg) return std::unexpected(seg.error());
    // Another process has written this: believe nothing.
    const auto *h = static_cast<const SHMBytesHeader *>(seg->base());
    const auto bad = [](std::errc e) { return std::unexpected(std::make_error_code(e)); };
    if (seg->size() < kRing) return bad(std::errc::invalid_argument);
    const uint64_t magic = h->magic.load(std::memory_order_acquire);
    if (magic == 0) return bad(std::errc::resource_unavailable_try_again); // being made
    const uint64_t capacity = h->capacity;
    if (magic != kSHMBytesMagic || capacity < 64 || !std::has_single_bit(capacity) || capacity > seg->size() - kRing)
      return bad(std::errc::invalid_argument);
    return at(std::move(*seg), capacity);
  }
  /// Open it, or make it if there is none.
  static Result<ByteRing> make(std::string_view name, size_t capacity) {
    if (capacity == 0 || capacity > SIZE_MAX / 4) return std::unexpected(std::make_error_code(std::errc::invalid_argument));
    capacity = std::bit_ceil(std::max<size_t>(capacity, 64));
    for (int i = 0;; ++i) {
      auto r = open(name);
      if (r) return r;
      if (r.error() == std::errc::no_such_file_or_directory) {
        if (auto seg = SHMSegment::create(name, kRing + capacity)) {
          ByteRing ring = at(std::move(*seg), capacity);
          ring.header->capacity = capacity;
          ring.header->magic.store(kSHMBytesMagic, std::memory_order_release);
          return ring;
        } else if (seg.error() != std::errc::file_exists) {
          return std::unexpected(seg.error());
        }
      } else if (r.error() != std::errc::resource_unavailable_try_again && r.error() != std::errc::invalid_argument) {
        return r;
      }
      if (i == 200) return r; // half made, by a process that was killed, or something else
      ::usleep(500);          // another process is making it
    }
  }

  [[nodiscard]] std::atomic<uint64_t> &word(uint64_t pos) const noexcept {
    return *reinterpret_cast<std::atomic<uint64_t> *>(bytes + (pos & (capacity - 1)));
  }
  [[nodiscard]] uint64_t left_before_end(uint64_t pos) const noexcept { return capacity - (pos & (capacity - 1)); }
  static uint64_t length(size_t n) noexcept { return kWord + (n + kWord - 1) / kWord * kWord; }

private:
  static ByteRing at(SHMSegment s, uint64_t capacity) noexcept {
    ByteRing r;
    r.seg = std::move(s);
    r.header = static_cast<SHMBytesHeader *>(r.seg.base());
    r.bytes = static_cast<std::byte *>(r.seg.base()) + kRing;
    r.capacity = capacity;
    // Map all pages now, and not when the first messages come.
    const auto page = static_cast<size_t>(::sysconf(_SC_PAGESIZE));
    const auto *p = static_cast<const volatile char *>(r.seg.base());
    for (size_t i = 0; i < kRing + capacity; i += page) (void)p[i];
    return r;
  }
};

/// Wake the other side if it has said that it sleeps.
inline void wake_if(std::atomic<uint32_t> &waits, const WakeFifo &fifo) noexcept {
  if (waits.load() != 0 && waits.exchange(0) != 0) fifo.wake();
}

} // namespace detail

// ─── SHMSender ────────────────────────────────────────────────────────────────

/** @brief The one that sends. For one thread at a time, except for `stop()` and `close()`. */
class SHMSender : public Waitable {
public:
  /// How create() gives it.
  using Ptr = std::unique_ptr<SHMSender>;

  /**
   * @brief Become the sender. The memory is made if there is none; what is in it stays.
   *
   * Fails with `address_in_use` if there is a sender that still runs.
   *
   * @param name At most 30 characters on macOS, no '/'.
   * @param capacity Bytes, rounded up to a power of two. A message can have almost half of it.
   */
  static Result<Ptr> create(std::string_view name, size_t capacity) {
    auto ring = detail::ByteRing::make(name, capacity);
    if (!ring) return std::unexpected(ring.error());
    if (!detail::become_user(ring->header->sender)) return std::unexpected(std::make_error_code(std::errc::address_in_use));
    detail::UserGuard me(ring->header->sender);
    Ptr s(new SHMSender(std::move(*ring)));
    me.keep(); // the sender leaves now
    if (auto r = s->to_receiver_.open(detail::fifo_path(name, "r"), true); !r) return std::unexpected(r.error());
    if (auto r = s->room_.open(detail::fifo_path(name, "s"), true); !r) return std::unexpected(r.error());
    return s;
  }
  /** @brief Remove the name. Those who have it open can go on. */
  static Result<void> unlink(std::string_view name) noexcept {
    try {
      ::unlink(detail::fifo_path(name, "r").c_str());
      ::unlink(detail::fifo_path(name, "s").c_str());
      return SHMSegment::unlink(name);
    } catch (const std::bad_alloc &) {
      return std::unexpected(std::make_error_code(std::errc::not_enough_memory));
    }
  }

  SHMSender(const SHMSender &) = delete;
  SHMSender &operator=(const SHMSender &) = delete;
  /** @brief The receiver goes on waiting, for another sender. Call close() if it shall not. */
  ~SHMSender() { detail::leave_user(ring_.header->sender); }

  /** @brief The longest message there can be. */
  [[nodiscard]] size_t max_size() const noexcept { return static_cast<size_t>(ring_.capacity / 2 - 2 * Ring::kWord); }

  /**
   * @brief Room for a message of up to `size` bytes, to write into. Nothing if there is not enough at the moment.
   *
   * It is sent by commit(). Without that it never was: prepare() can be called again.
   */
  [[nodiscard]] std::optional<std::span<std::byte>> prepare(size_t size) noexcept {
    if (size > max_size() || ring_.header->closed.load(std::memory_order_relaxed) != 0) return std::nullopt;
    const uint64_t needed = Ring::length(size) + Ring::kWord; // and the word behind it
    const uint64_t left = ring_.left_before_end(tail_);
    const uint64_t skipped = left < needed ? left : 0;
    if (ring_.capacity - (tail_ - seen_head_) < skipped + needed) {
      seen_head_ = ring_.header->head.load();
      if (tail_ - seen_head_ > ring_.capacity || ring_.capacity - (tail_ - seen_head_) < skipped + needed) return std::nullopt;
    }
    at_ = tail_ + skipped;
    prepared_ = size;
    return std::span(ring_.bytes + (at_ & (ring_.capacity - 1)) + Ring::kWord, size);
  }
  /** @brief Send the first `size` bytes of what prepare() gave. */
  void commit(size_t size) noexcept {
    assert(size <= prepared_);
    size = std::min(size, prepared_);
    prepared_ = 0;
    const uint64_t end = at_ + Ring::length(size);
    ring_.word(end).store(0, std::memory_order_relaxed);
    if (at_ != tail_) {
      ring_.word(at_).store(size + 1, std::memory_order_relaxed);
      ring_.word(tail_).store(Ring::kSkip); // both at once
    } else {
      ring_.word(at_).store(size + 1);
    }
    tail_ = end;
    ring_.header->tail.store(end, std::memory_order_release);
    detail::wake_if(ring_.header->receiver_waits, to_receiver_);
  }

  /** @brief Send a copy if there is room. False if not, or if it is closed, or longer than max_size(). */
  bool try_send(std::span<const std::byte> msg) noexcept {
    const auto room = prepare(msg.size());
    if (!room) return false;
    if (!msg.empty()) std::memcpy(room->data(), msg.data(), msg.size());
    commit(msg.size());
    return true;
  }
  /// The same for a text.
  bool try_send(std::string_view msg) noexcept { return try_send(std::as_bytes(std::span(msg))); }

  /**
   * @brief Send a copy, and wait for room if there is none. `co_await` it: `Result<void>`.
   *
   * `message_size` if it is longer than max_size(), `broken_pipe` if it is closed. The bytes must stay until then.
   */
  auto send(std::span<const std::byte> msg) noexcept { return detail::ShmWait<SHMSender, Sending>(*this, Sending{.msg = msg}); }
  /// The same for a text.
  auto send(std::string_view msg) noexcept { return send(std::as_bytes(std::span(msg))); }

  /** @brief That was all. The receiver gets what is left, and then the end. */
  void close() noexcept {
    ring_.header->closed.store(1);
    detail::wake_if(ring_.header->receiver_waits, to_receiver_);
  }
  /// Has nobody closed the channel?
  [[nodiscard]] bool is_open() const noexcept { return ring_.header->closed.load() == 0; }

private:
  template <typename Channel, typename Op>
  friend class detail::ShmWait;
  using Ring = detail::ByteRing;

  struct Sending {
    std::span<const std::byte> msg;
    std::error_code error{};
    bool attempt(SHMSender &c) noexcept {
      if (c.try_send(msg)) return true;
      if (msg.size() > c.max_size()) error = std::make_error_code(std::errc::message_size);
      else if (!c.is_open() || c.stopped_.load()) error = std::make_error_code(std::errc::broken_pipe);
      return static_cast<bool>(error);
    }
    void announce(SHMSender &c) noexcept { c.ring_.header->sender_waits.store(1); }
    void retract(SHMSender &c) noexcept { c.ring_.header->sender_waits.store(0); }
    detail::WakeFifo &fifo(SHMSender &c) noexcept { return c.room_; }
    Result<void> take() noexcept {
      if (error) return std::unexpected(error);
      return {};
    }
  };

  explicit SHMSender(Ring ring) noexcept : ring_(std::move(ring)) {
    SHMBytesHeader &h = *ring_.header;
    // The one before may have been killed between a message and the count of it. All of that is at
    // most one message, and behind it is a 0.
    tail_ = h.tail.load() & ~uint64_t{Ring::kWord - 1};
    for (int i = 0; i < 2; ++i) {
      const uint64_t w = ring_.word(tail_).load();
      if (w == 0) break;
      if (w != Ring::kSkip) {
        if (w - 1 <= max_size()) tail_ += Ring::length(static_cast<size_t>(w - 1));
        break;
      }
      tail_ += ring_.left_before_end(tail_);
    }
    ring_.word(tail_).store(0);
    h.tail.store(tail_);
    seen_head_ = h.head.load();
    h.closed.store(0);
  }
  void look_for_ended() noexcept {} // it holds nothing

  Ring ring_;
  uint64_t tail_ = 0;
  uint64_t seen_head_ = 0;
  uint64_t at_ = 0; ///< Where the prepared message is.
  size_t prepared_ = 0;
  detail::WakeFifo to_receiver_;
  detail::WakeFifo room_;
};

// ─── SHMReceiver ──────────────────────────────────────────────────────────────

/** @brief The one that receives. For one thread at a time, except for `stop()`. */
class SHMReceiver : public Waitable {
public:
  /// How open() gives it.
  using Ptr = std::unique_ptr<SHMReceiver>;

  /** @brief A message where it lies. Its room is free when this is destroyed: before the next one is received. */
  class Message {
  public:
    Message(Message &&o) noexcept : from_(std::exchange(o.from_, nullptr)), bytes_(o.bytes_), end_(o.end_) {}
    Message &operator=(Message &&o) noexcept {
      Message other(std::move(o));
      std::swap(from_, other.from_);
      std::swap(bytes_, other.bytes_);
      std::swap(end_, other.end_);
      return *this;
    }
    Message(const Message &) = delete;
    Message &operator=(const Message &) = delete;
    ~Message() {
      if (from_ != nullptr) from_->release(end_);
    }
    /// The bytes. Valid until this is destroyed.
    [[nodiscard]] std::span<const std::byte> bytes() const noexcept { return bytes_; }
    /// The bytes as a text.
    [[nodiscard]] std::string_view text() const noexcept {
      return {reinterpret_cast<const char *>(bytes_.data()), bytes_.size()};
    }
    /// How many bytes.
    [[nodiscard]] size_t size() const noexcept { return bytes_.size(); }

  private:
    friend class SHMReceiver;
    Message(SHMReceiver *from, std::span<const std::byte> bytes, uint64_t end) noexcept : from_(from), bytes_(bytes), end_(end) {}
    SHMReceiver *from_;
    std::span<const std::byte> bytes_;
    uint64_t end_;
  };

  /**
   * @brief Become the receiver of what a sender has made.
   *
   * Fails with `no_such_file_or_directory` if there has been none yet, and with `address_in_use` if
   * there is a receiver that still runs.
   */
  static Result<Ptr> open(std::string_view name) {
    auto ring = detail::ByteRing::open(name);
    if (!ring) return std::unexpected(ring.error());
    if (!detail::become_user(ring->header->receiver)) return std::unexpected(std::make_error_code(std::errc::address_in_use));
    detail::UserGuard me(ring->header->receiver);
    Ptr r(new SHMReceiver(std::move(*ring)));
    me.keep(); // the receiver leaves now
    if (auto e = r->messages_.open(detail::fifo_path(name, "r"), true); !e) return std::unexpected(e.error());
    if (auto e = r->to_sender_.open(detail::fifo_path(name, "s"), true); !e) return std::unexpected(e.error());
    return r;
  }

  SHMReceiver(const SHMReceiver &) = delete;
  SHMReceiver &operator=(const SHMReceiver &) = delete;
  ~SHMReceiver() { detail::leave_user(ring_.header->receiver); }

  /** @brief The next message if there is one. The one before must have been destroyed. */
  std::optional<Message> try_recv() noexcept {
    assert(!holds_);
    uint64_t pos = head_;
    uint64_t w = ring_.word(pos).load();
    if (w == Ring::kSkip) {
      pos += ring_.left_before_end(pos);
      w = ring_.word(pos).load(std::memory_order_relaxed);
    }
    if (w == 0) return std::nullopt;
    const uint64_t size = w - 1;
    if (size > ring_.capacity / 2 || Ring::length(static_cast<size_t>(size)) > ring_.left_before_end(pos)) {
      stopped_.store(true); // no sender does this: the memory is damaged, and nothing in it means anything
      return std::nullopt;
    }
    holds_ = true;
    const std::byte *at = ring_.bytes + (pos & (ring_.capacity - 1)) + Ring::kWord;
    return Message(this, {at, static_cast<size_t>(size)}, pos + Ring::length(static_cast<size_t>(size)));
  }

  /**
   * @brief The next message. `co_await` it: `std::optional<Message>`.
   *
   * Empty when the sender has called close() and nothing is left, or after `stop()`.
   */
  auto recv() noexcept { return detail::ShmWait<SHMReceiver, Receiving>(*this, Receiving{}); }

  /// Has nobody closed the channel?
  [[nodiscard]] bool is_open() const noexcept { return ring_.header->closed.load() == 0; }

private:
  template <typename Channel, typename Op>
  friend class detail::ShmWait;
  using Ring = detail::ByteRing;

  struct Receiving {
    std::optional<Message> result{};
    bool attempt(SHMReceiver &c) noexcept {
      const bool closed = !c.is_open(); // before: what was sent until then must not be missed
      result = c.try_recv();
      return result.has_value() || closed || c.stopped_.load();
    }
    void announce(SHMReceiver &c) noexcept { c.ring_.header->receiver_waits.store(1); }
    void retract(SHMReceiver &c) noexcept { c.ring_.header->receiver_waits.store(0); }
    detail::WakeFifo &fifo(SHMReceiver &c) noexcept { return c.messages_; }
    std::optional<Message> take() noexcept { return std::move(result); }
  };

  explicit SHMReceiver(Ring ring) noexcept
      : ring_(std::move(ring)), head_(ring_.header->head.load() & ~uint64_t{Ring::kWord - 1}) {}
  void look_for_ended() noexcept {}
  void release(uint64_t end) noexcept {
    holds_ = false;
    head_ = end;
    ring_.header->head.store(end);
    detail::wake_if(ring_.header->sender_waits, to_sender_);
  }

  Ring ring_;
  uint64_t head_;
  bool holds_ = false;
  detail::WakeFifo messages_;
  detail::WakeFifo to_sender_;
};

} // namespace qbuem::shm

/** @} */
