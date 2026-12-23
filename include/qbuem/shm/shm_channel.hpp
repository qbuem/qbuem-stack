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
 * - A process that is killed inside `try_send()`, or while it holds a received message, leaves a
 *   slot that never becomes free. The channel then stops when it gets there: make a new one.
 * @{
 */

#include <qbuem/common.hpp>
#include <qbuem/core/awaiters.hpp>
#include <qbuem/core/cpu_hints.hpp>
#include <qbuem/core/task.hpp>
#include <qbuem/shm/shm_compat.hpp>

#include <algorithm>
#include <atomic>
#include <bit>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <memory>
#include <mutex>
#include <optional>
#include <poll.h>
#include <string>
#include <string_view>
#include <sys/mman.h>
#include <sys/stat.h>
#include <type_traits>
#include <unistd.h>
#include <utility>
#include <vector>

namespace qbuem::shm {

// ─── SHMSegment ───────────────────────────────────────────────────────────────

/** @brief Shared memory with a name, mapped for reading and writing. */
class SHMSegment {
public:
  SHMSegment() = default;
  SHMSegment(const SHMSegment &) = delete;
  SHMSegment &operator=(const SHMSegment &) = delete;
  SHMSegment(SHMSegment &&o) noexcept : base_(std::exchange(o.base_, nullptr)), size_(std::exchange(o.size_, 0)) {}
  SHMSegment &operator=(SHMSegment &&o) noexcept {
    std::swap(base_, o.base_);
    std::swap(size_, o.size_);
    return *this;
  }
  ~SHMSegment() {
    if (base_ != nullptr) ::munmap(base_, size_);
  }

  /** @brief New memory, all zero. An existing one of that name fails with `file_exists`. */
  static Result<SHMSegment> create(std::string_view name, size_t size) { return make(name, size, O_CREAT | O_EXCL | O_RDWR); }
  /** @brief Existing memory. */
  static Result<SHMSegment> open(std::string_view name) { return make(name, 0, O_RDWR); }
  /** @brief Take the name away. The memory stays for those who have it mapped. */
  static Result<void> unlink(std::string_view name) {
    if (::shm_unlink(path(name).c_str()) != 0 && errno != ENOENT) return failure();
    return {};
  }

  [[nodiscard]] void *base() const noexcept { return base_; }
  /** @brief At least what `create()` was given: systems round up to whole pages. */
  [[nodiscard]] size_t size() const noexcept { return size_; }
  [[nodiscard]] bool valid() const noexcept { return base_ != nullptr; }

private:
  static std::string path(std::string_view name) { return (name.starts_with('/') ? "" : "/") + std::string(name); }
  static std::unexpected<std::error_code> failure() { return std::unexpected(std::error_code(errno, std::system_category())); }
  static Result<SHMSegment> make(std::string_view name, size_t size, int flags) {
    const std::string p = path(name);
    const int fd = ::shm_open(p.c_str(), flags, 0600);
    if (fd < 0) return failure();
    struct stat st{};
    void *base = MAP_FAILED;
    if ((size == 0 || ::ftruncate(fd, static_cast<off_t>(size)) == 0) && ::fstat(fd, &st) == 0) {
      if (size == 0) size = static_cast<size_t>(st.st_size);
      base = ::mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0); // EINVAL if still empty
    }
    const int error = errno;
    ::close(fd);
    if (base == MAP_FAILED) {
      if ((flags & O_CREAT) != 0) ::shm_unlink(p.c_str());
      errno = error;
      return failure();
    }
    SHMSegment s;
    s.base_ = base;
    s.size_ = size;
    return s;
  }

  void *base_ = nullptr;
  size_t size_ = 0;
};

// ─── Layout ───────────────────────────────────────────────────────────────────

inline constexpr uint64_t kSHMMagic = 0x3348434D45554251; // "QBUEMCH3": changes with the layout

/** @brief Start of the memory of a channel. What senders and receivers write is in lines of its own. */
struct SHMHeader {
  std::atomic<uint64_t> magic; ///< Written last by `create()`.
  uint64_t capacity;           ///< Number of slots, a power of two.
  uint32_t slot_size;
  uint32_t value_size;
  std::atomic<uint32_t> closed;
  std::atomic<uint32_t> receivers_waiting; ///< Asleep, and no byte has been sent for them yet.
  std::atomic<uint32_t> senders_waiting;
  alignas(kCacheLineSize) std::atomic<uint64_t> tail; ///< Next position to send to.
  alignas(kCacheLineSize) std::atomic<uint64_t> head; ///< Next position to receive from.
};

/** @brief One message. `seq` is twice the position it is free for, and one more when it holds that message. */
template <typename T>
struct alignas(kCacheLineSize) alignas(T) SHMSlot {
  std::atomic<uint64_t> seq;
  T value;
};

static_assert(std::atomic<uint64_t>::is_always_lock_free && std::atomic<uint32_t>::is_always_lock_free);

namespace detail {

/// The FIFO that wakes one side of a channel: a byte for each sleeper that is to look again.
class WakeFifo {
public:
  WakeFifo() = default;
  WakeFifo(const WakeFifo &) = delete;
  WakeFifo &operator=(const WakeFifo &) = delete;
  ~WakeFifo() {
    if (fd_ >= 0) ::close(fd_);
    for (const int fd : idle_) ::close(fd);
  }

  Result<void> open(const std::string &path, bool create) {
    if (create && ::mkfifo(path.c_str(), 0600) != 0 && errno != EEXIST) return failure();
    // For reading and writing, so that it never looks closed.
    fd_ = ::open(path.c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW);
    struct stat st{};
    if (fd_ < 0 || ::fstat(fd_, &st) != 0) return failure();
    if (!S_ISFIFO(st.st_mode) || st.st_uid != ::geteuid())
      return std::unexpected(std::make_error_code(std::errc::permission_denied));
    return {};
  }
  void wake() const noexcept {
    const char c = 0;
    while (::write(fd_, &c, 1) < 0 && errno == EINTR) {} // if it is full, everybody will wake up
  }
  static bool take(int fd) noexcept {
    char c = 0;
    ssize_t n = 0;
    do n = ::read(fd, &c, 1);
    while (n < 0 && errno == EINTR);
    return n == 1;
  }
  /// An fd of its own for each sleeper: a reactor watches an fd for one of them only.
  int borrow() {
    {
      const std::scoped_lock lock(mutex_);
      if (!idle_.empty()) {
        const int fd = idle_.back();
        idle_.pop_back();
        return fd;
      }
    }
    return ::fcntl(fd_, F_DUPFD_CLOEXEC, 0);
  }
  void give_back(int fd) {
    const std::scoped_lock lock(mutex_);
    idle_.push_back(fd);
  }

private:
  static std::unexpected<std::error_code> failure() { return std::unexpected(std::error_code(errno, std::system_category())); }
  int fd_ = -1;
  std::mutex mutex_;
  std::vector<int> idle_;
};

inline std::string fifo_path(std::string_view name, char side) {
#if defined(__ANDROID__)
  std::string p = "/data/local/tmp/qbuem.";
#elif defined(__linux__)
  std::string p = "/dev/shm/qbuem.";
#else
  std::string p = "/tmp/qbuem." + std::to_string(::geteuid()) + '.';
#endif
  if (name.starts_with('/')) name.remove_prefix(1);
  for (const char c : name) p += c == '/' ? '_' : c;
  return p + '.' + side;
}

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

  const T &operator*() const noexcept { return *value_; }
  const T *operator->() const noexcept { return value_; }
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
class SHMChannel {
  static_assert(std::is_trivially_copyable_v<T>, "messages are copied as bytes");
  static_assert(alignof(T) <= 4096);
  using Slot = SHMSlot<T>;

public:
  using Ptr = std::unique_ptr<SHMChannel>;
  using View = SHMView<T>;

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
    for (int i = 0;; ++i) {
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
      if (i == 200) return r; // half made, by a process that was killed, or of another type
      ::usleep(500);          // another process is making it
    }
  }

  /** @brief Remove the name. Processes that have the channel can go on using it. */
  static Result<void> unlink(std::string_view name) {
    ::unlink(detail::fifo_path(name, 'r').c_str());
    ::unlink(detail::fifo_path(name, 's').c_str());
    return SHMSegment::unlink(name);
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
    if (header_->closed.load(std::memory_order_relaxed) != 0) return false;
    uint64_t pos = header_->tail.load(std::memory_order_relaxed);
    for (;;) {
      Slot &slot = at(pos);
      const auto ahead = static_cast<int64_t>(slot.seq.load() - 2 * pos);
      if (ahead == 0) {
        if (!header_->tail.compare_exchange_weak(pos, pos + 1, std::memory_order_relaxed)) continue;
        std::forward<F>(write)(slot.value);
        slot.seq.store(2 * pos + 1);
        wake_one(header_->receivers_waiting, receivers_);
        return true;
      }
      if (ahead < 0) return false; // full
      const uint64_t now = header_->tail.load(std::memory_order_relaxed);
      if (now == pos) return false; // impossible, unless somebody has damaged the memory
      pos = now;
    }
  }

  /** @brief Send, and wait for room if there is none. `co_await` it: `Result<void>`, `broken_pipe` if closed. */
  auto send(const T &msg) noexcept { return Wait<Sending>(*this, Sending{&msg}); }

  // ── Receiving ────────────────────────────────────────────────────────────

  /** @brief The next message if there is one. */
  std::optional<View> try_recv() noexcept {
    uint64_t pos = header_->head.load(std::memory_order_relaxed);
    for (;;) {
      Slot &slot = at(pos);
      const auto ahead = static_cast<int64_t>(slot.seq.load() - (2 * pos + 1));
      if (ahead == 0) {
        if (header_->head.compare_exchange_weak(pos, pos + 1, std::memory_order_relaxed))
          return View(this, &slot.value, pos);
      } else if (ahead < 0) {
        return std::nullopt;
      } else {
        const uint64_t now = header_->head.load(std::memory_order_relaxed);
        if (now == pos) return std::nullopt; // see try_send_with()
        pos = now;
      }
    }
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

  /** @brief End all waiting through this object, now and later. Other processes do not notice. */
  void stop() {
    stopped_.store(true);
    const std::scoped_lock lock(local_->mutex);
    for (const Sleeper *s : local_->sleepers)
      s->reactor->post([local = local_, id = s->id] {
        std::unique_lock l(local->mutex);
        for (Sleeper *w : local->sleepers) {
          if (w->id != id) continue;
          l.unlock(); // it can only go away on this thread
          w->look_and_wake();
          return;
        }
      });
  }

  /**
   * @brief How long to look again and again before going to sleep. Default: not at all.
   *
   * Going to sleep and being woken takes several microseconds. If messages come closer together
   * than that, some 10 µs here can make a round trip between two processes many times faster. But
   * they are spent each time the channel is empty, and nothing else runs in the reactor meanwhile:
   * for threads that have only this channel to serve.
   */
  void set_spin(std::chrono::nanoseconds limit) noexcept { spin_.store(limit, std::memory_order_relaxed); }

  [[nodiscard]] bool is_open() const noexcept { return header_->closed.load() == 0; }
  /** @brief Messages in the ring, about. */
  [[nodiscard]] size_t size_approx() const noexcept {
    const uint64_t head = header_->head.load(std::memory_order_relaxed);
    const uint64_t tail = header_->tail.load(std::memory_order_relaxed);
    return tail > head ? static_cast<size_t>(std::min(tail - head, mask_ + 1)) : 0;
  }
  [[nodiscard]] size_t capacity() const noexcept { return static_cast<size_t>(mask_ + 1); }

private:
  friend View;
  static constexpr size_t kRing = (sizeof(SHMHeader) + alignof(Slot) - 1) / alignof(Slot) * alignof(Slot);

  struct Sleeper : Reactor::Poller {
    Reactor *reactor = nullptr;
    uint64_t id = 0;
    virtual void look_and_wake() = 0;

  protected:
    ~Sleeper() = default;
  };
  struct Local { // may outlive the channel, in callbacks of stop()
    std::mutex mutex;
    std::vector<Sleeper *> sleepers;
    uint64_t next_id = 0;
  };

  SHMChannel(SHMSegment seg, uint64_t capacity) noexcept
      : seg_(std::move(seg)), header_(static_cast<SHMHeader *>(seg_.base())),
        ring_(reinterpret_cast<Slot *>(static_cast<char *>(seg_.base()) + kRing)), mask_(capacity - 1) {}

  static std::unexpected<std::error_code> invalid() { return std::unexpected(std::make_error_code(std::errc::invalid_argument)); }

  static Result<Ptr> make(std::string_view name, size_t capacity) {
    if (capacity == 0 || capacity > (SIZE_MAX / 4) / sizeof(Slot)) return invalid();
    capacity = std::bit_ceil(capacity);
    auto seg = SHMSegment::create(name, segment_size(capacity));
    if (!seg) return std::unexpected(seg.error());
    auto r = finish(name, std::move(*seg), capacity, true);
    if (!r) {
      (void)unlink(name);
      return r;
    }
    SHMHeader &h = *(*r)->header_; // all zero so far
    h.capacity = capacity;
    h.slot_size = sizeof(Slot);
    h.value_size = sizeof(T);
    for (uint64_t i = 1; i < capacity; ++i) (*r)->ring_[i].seq.store(2 * i, std::memory_order_relaxed);
    h.magic.store(kSHMMagic, std::memory_order_release);
    return r;
  }

  static Result<Ptr> finish(std::string_view name, SHMSegment seg, uint64_t capacity, bool create) {
    Ptr c(new SHMChannel(std::move(seg), capacity));
    if (auto r = c->receivers_.open(detail::fifo_path(name, 'r'), create); !r) return std::unexpected(r.error());
    if (auto r = c->senders_.open(detail::fifo_path(name, 's'), create); !r) return std::unexpected(r.error());
    return c;
  }

  [[nodiscard]] Slot &at(uint64_t pos) const noexcept { return ring_[pos & mask_]; }

  void release(uint64_t pos) noexcept {
    at(pos).seq.store(2 * (pos + mask_ + 1));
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
    std::atomic<uint32_t> &waiting(SHMChannel &c) noexcept { return c.header_->receivers_waiting; }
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
    std::atomic<uint32_t> &waiting(SHMChannel &c) noexcept { return c.header_->senders_waiting; }
    detail::WakeFifo &fifo(SHMChannel &c) noexcept { return c.senders_; }
    Result<void> take() noexcept {
      if (!sent) return std::unexpected(std::make_error_code(std::errc::broken_pipe));
      return {};
    }
  };

  template <typename Op>
  class [[nodiscard]] Wait final : private Sleeper {
  public:
    Wait(SHMChannel &c, Op op) noexcept : c_(c), op_(std::move(op)) {}
    ~Wait() {
      // The coroutine is destroyed while it waits.
      if (stage_ == Stage::Asleep) {
        (void)take_one(op_.waiting(c_));
        get_up();
      } else if (stage_ == Stage::Polling) {
        this->reactor->remove_poller(this);
        leave();
      } else if (stage_ == Stage::Posted) {
        this->reactor->cancel_posted(this);
      }
    }

    using Value = decltype(std::declval<Op &>().take());
    operator Task<Value>() && { // NOLINT(google-explicit-constructor)
      return [](SHMChannel *c, Op op) -> Task<Value> { co_return co_await Wait(*c, std::move(op)); }(&c_, std::move(op_));
    }

    bool await_ready() noexcept {
      // Now and then the other work of this thread gets its turn, like with sockets.
      if (qbuem::detail::t_immediate_io >= qbuem::detail::kMaxImmediateIo) return false;
      ++qbuem::detail::t_immediate_io;
      return spin();
    }
    bool await_suspend(std::coroutine_handle<> handle) {
      handle_ = handle;
      this->reactor = Reactor::current();
      if (this->reactor == nullptr) {
        block();
        return false;
      }
      if (qbuem::detail::t_immediate_io >= qbuem::detail::kMaxImmediateIo) {
        stage_ = Stage::Posted;
        this->reactor->post([this, r = this->reactor] {
          if (r->was_cancelled(this)) return;
          stage_ = Stage::Awake;
          if (spin()) handle_.resume();
          else wait();
        });
        return true;
      }
      wait();
      return true;
    }
    Value await_resume() noexcept { return op_.take(); }

  private:
    // Should a process die after it took a byte that was meant for another, that one still finds
    // its message: it looks by itself after this time.
    static constexpr int kLookAnywayMs = 1000;

    bool spin() noexcept {
      if (op_.attempt(c_)) return true;
      const auto limit = c_.spin_.load(std::memory_order_relaxed);
      if (limit.count() <= 0) return false;
      const auto end = std::chrono::steady_clock::now() + limit;
      do {
        for (int i = 0; i < 16; ++i) {
          cpu_pause();
          if (op_.attempt(c_)) return true;
        }
      } while (std::chrono::steady_clock::now() < end);
      return false;
    }
    /// Count this as asleep. True if there is no need to any more.
    bool announce() noexcept {
      op_.waiting(c_).fetch_add(1);
      if (!op_.attempt(c_)) return false;
      (void)take_one(op_.waiting(c_)); // or its byte is on the way, and wakes somebody for nothing
      return true;
    }
    /// As long as the reactor is awake it calls look(). Only before it sleeps comes before_sleep().
    void wait() {
      stage_ = Stage::Polling;
      {
        const std::scoped_lock lock(c_.local_->mutex);
        this->id = ++c_.local_->next_id;
        c_.local_->sleepers.push_back(this);
      }
      this->reactor->add_poller(this);
    }
    bool look() override {
      if (!op_.attempt(c_)) return false;
      go_on_soon();
      return true;
    }
    void before_sleep() override {
      fd_ = op_.fifo(c_).borrow();
      if (announce()) { // after it is in the list: stop() either finds it there or is seen
        go_on_soon();
        return;
      }
      const bool watched = fd_ >= 0 && this->reactor->register_event(fd_, EventType::Read, [this](int) {
        while (detail::WakeFifo::take(fd_))
          if (op_.attempt(c_) || announce()) return wake();
      });
      stage_ = Stage::Asleep;
      if (!watched) look_after_ms_ = 1; // no more fds
      start_timer();
    }
    void go_on_soon() {
      leave();
      stage_ = Stage::Posted;
      this->reactor->post([this, r = this->reactor] {
        if (r->was_cancelled(this)) return;
        stage_ = Stage::Awake;
        handle_.resume(); // last
      });
    }
    void start_timer() {
      const auto t = this->reactor->register_timer(look_after_ms_, [this](int) {
        timer_ = -1;
        look_and_wake();
      });
      timer_ = t ? *t : -1;
    }
    void look_and_wake() override {
      if (op_.attempt(c_)) {
        if (stage_ == Stage::Asleep) (void)take_one(op_.waiting(c_));
        else this->reactor->remove_poller(this);
        return wake();
      }
      if (stage_ == Stage::Asleep && timer_ < 0) start_timer();
    }
    void wake() {
      get_up();
      handle_.resume(); // last: it may destroy this
    }
    void get_up() {
      stage_ = Stage::Awake;
      if (fd_ >= 0) (void)this->reactor->unregister_event(fd_, EventType::Read);
      if (timer_ >= 0) (void)this->reactor->unregister_timer(timer_);
      leave();
    }
    void leave() {
      if (fd_ >= 0) op_.fifo(c_).give_back(std::exchange(fd_, -1));
      const std::scoped_lock lock(c_.local_->mutex);
      std::erase(c_.local_->sleepers, static_cast<Sleeper *>(this));
    }
    /// For a thread without a reactor.
    void block() {
      const int fd = op_.fifo(c_).borrow();
      while (!op_.attempt(c_) && !announce()) {
        pollfd p{.fd = fd, .events = POLLIN, .revents = 0};
        if (::poll(&p, 1, kLookAnywayMs) <= 0 || !detail::WakeFifo::take(fd)) (void)take_one(op_.waiting(c_));
      }
      if (fd >= 0) op_.fifo(c_).give_back(fd);
    }

    SHMChannel &c_;
    Op op_;
    std::coroutine_handle<> handle_;
    int fd_ = -1;
    int timer_ = -1;
    int look_after_ms_ = kLookAnywayMs;
    enum class Stage : uint8_t { Awake, Posted, Polling, Asleep } stage_ = Stage::Awake;
  };

  SHMSegment seg_;
  SHMHeader *header_;
  Slot *ring_;
  uint64_t mask_;
  std::atomic<bool> stopped_{false};
  std::atomic<std::chrono::nanoseconds> spin_{std::chrono::nanoseconds(0)};
  detail::WakeFifo receivers_;
  detail::WakeFifo senders_;
  std::shared_ptr<Local> local_ = std::make_shared<Local>();
};

} // namespace qbuem::shm

/** @} */
