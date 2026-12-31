#pragma once

/**
 * @file qbuem/shm/shm_wait.hpp
 * @brief How coroutines wait for something that another process does in shared memory.
 * @ingroup qbuem_shm
 */

#include <qbuem/common.hpp>
#include <qbuem/core/awaiters.hpp>
#include <qbuem/core/cpu_hints.hpp>
#include <qbuem/core/error.hpp>
#include <qbuem/core/fd.hpp>
#include <qbuem/core/reactor.hpp>
#include <qbuem/core/task.hpp>
#include <qbuem/shm/shm_segment.hpp>

#include <array>
#include <atomic>
#include <bit>
#include <cerrno>
#include <chrono>
#include <coroutine>
#include <cstdint>
#include <fcntl.h>
#include <memory>
#include <mutex>
#include <poll.h>
#include <string>
#include <string_view>
#include <sys/file.h>
#include <sys/stat.h>
#include <system_error>
#include <unistd.h>
#include <utility>
#include <vector>

namespace qbuem::shm {

namespace detail {

/// The FIFO that wakes one side of a channel: a byte for each sleeper that is to look again.
class WakeFifo {
public:
  WakeFifo() = default;
  WakeFifo(const WakeFifo &) = delete;
  WakeFifo &operator=(const WakeFifo &) = delete;
  ~WakeFifo() {
    if (fd_ >= 0) ::close(fd_);
    if (to_pipe_ >= 0) ::close(to_pipe_);
    for (const int fd : idle_) ::close(fd);
  }

  Result<void> open(const std::string &path, bool create) { return open(path.c_str(), create); }
  /// Needs no memory.
  Result<void> open(const char *path, bool create) {
    if (create && ::mkfifo(path, 0600) != 0 && errno != EEXIST) return qbuem::detail::system_failure();
    // For reading and writing, so that it never looks closed.
    fd_ = ::open(path, O_RDWR | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW);
    struct stat st{};
    if (fd_ < 0 || ::fstat(fd_, &st) != 0) return qbuem::detail::system_failure();
    if (!S_ISFIFO(st.st_mode) || st.st_uid != ::geteuid())
      return std::unexpected(std::make_error_code(std::errc::permission_denied));
    return {};
  }
  /// Both ends of a pipe instead, before anybody waits. A process that has only one sees when the other side is gone, and that is no message.
  void use(qbuem::detail::Fd from, qbuem::detail::Fd to) noexcept {
    ::close(std::exchange(fd_, from.release()));
    to_pipe_ = to.release();
  }
  /// Not inline: it calls the system, and those who need not call it shall not pay for it.
  [[gnu::noinline]] void wake() const noexcept {
    const char c = 0;
    while (::write(to_pipe_ >= 0 ? to_pipe_ : fd_, &c, 1) < 0 && errno == EINTR) {} // if it is full, everybody will wake up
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
  void give_back(int fd) noexcept {
    const std::scoped_lock lock(mutex_);
    try {
      idle_.push_back(fd);
    } catch (const std::bad_alloc &) {
      ::close(fd); // the next one makes another
    }
  }

private:
  int fd_ = -1;
  int to_pipe_ = -1; ///< If it is one.
  std::mutex mutex_;
  std::vector<int> idle_;
};

/// macOS takes almost twice as long to wake somebody through a file with a name as through a pipe. For Linux both are the same.
#ifdef __APPLE__
inline constexpr bool kPipesWakeFaster = true;
#else
inline constexpr bool kPipesWakeFaster = false;
#endif

/// Two pipes, for processes that can give each other open files: one for each direction.
struct WakePipes {
  /// To read from and to write to the first one, then the second.
  std::array<qbuem::detail::Fd, 4> ends;

  /// False if there can be none: too many files are open.
  bool make() noexcept {
    for (size_t i = 0; i < ends.size(); i += 2) {
      int two[2]; // NOLINT(modernize-avoid-c-arrays)
      if (::pipe(two) != 0) return false;
      ends[i] = qbuem::detail::Fd(two[0]);
      ends[i + 1] = qbuem::detail::Fd(two[1]);
      for (const int fd : two)
        if (::fcntl(fd, F_SETFD, FD_CLOEXEC) != 0 || ::fcntl(fd, F_SETFL, O_NONBLOCK) != 0) return false;
    }
    return true;
  }
  /// Whether they are what make() makes. Somebody else has sent them.
  [[nodiscard]] bool are_right() const noexcept {
    for (size_t i = 0; i < ends.size(); ++i) {
      struct stat st{};
      if (::fstat(ends[i].get(), &st) != 0 || !S_ISFIFO(st.st_mode)) return false;
      const int flags = ::fcntl(ends[i].get(), F_GETFL);
      if (flags < 0 || (flags & O_NONBLOCK) == 0 || (flags & O_ACCMODE) != (i % 2 == 0 ? O_RDONLY : O_WRONLY)) return false;
    }
    return true;
  }
};

/// For the FIFO of each subscriber of a broadcast.
inline std::string subscriber_suffix(size_t number) { return "b" + std::to_string(number); }

inline FileName fifo_name(std::string_view name) noexcept {
  FileName p;
#if defined(__ANDROID__)
  p << "/data/local/tmp/qbuem.";
#elif defined(__linux__)
  p << "/dev/shm/qbuem.";
#else
  p << "/tmp/qbuem." << size_t{::geteuid()} << '.';
#endif
  if (name.starts_with('/')) name.remove_prefix(1);
  for (const char c : name) p << (c == '/' ? '_' : c);
  p << '.';
  return p;
}
inline std::string fifo_path(std::string_view name, std::string_view side) {
  return (fifo_name(name) << side).c_str();
}
/// Needs no memory.
inline void remove_fifo(std::string_view name, std::string_view side) noexcept { ::unlink((fifo_name(name) << side).c_str()); }
/// The same for one of many.
inline void remove_fifo(std::string_view name, std::string_view side, size_t number) noexcept {
  ::unlink((fifo_name(name) << side << number).c_str());
}

/// Held by whoever makes the memory of a name, until its first word is written. The system lets go of it if that process is
/// killed. So what is only half made while nobody has this is nobody's.
class MakerLock {
public:
  explicit MakerLock(std::string_view name) noexcept : path_(fifo_name(name)) {
    path_ << "l";
    for (int i = 0; i < 200; ++i) {
      const int fd = ::open(path_.c_str(), O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
      if (fd < 0) return;
      const bool is_mine = ::flock(fd, LOCK_EX | LOCK_NB) == 0;
      struct stat mine{};
      struct stat there{};
      if (is_mine && ::fstat(fd, &mine) == 0 && ::lstat(path_.c_str(), &there) == 0 && mine.st_ino == there.st_ino && mine.st_dev == there.st_dev) {
        fd_ = fd;
        return;
      }
      ::close(fd);
      if (!is_mine) ::usleep(500); // otherwise the one before has just removed it
    }
  }
  MakerLock(const MakerLock &) = delete;
  MakerLock &operator=(const MakerLock &) = delete;
  ~MakerLock() {
    if (fd_ < 0) return;
    ::unlink(path_.c_str());
    ::close(fd_);
  }
  /// False if another one has it for a long time, or if there can be no file. To make something is possible all the same.
  [[nodiscard]] bool is_held() const noexcept { return fd_ >= 0; }

private:
  FileName path_;
  int fd_ = -1;
};

/// For those who find memory that is not complete yet: wait for its maker, but not for ever.
class HalfMade {
public:
  explicit HalfMade(std::string_view name) noexcept : name_(name) {}
  /// False if there is no point in looking again: the maker stands still, or it is something else.
  [[nodiscard]] bool look_again() noexcept {
    if (++looks_ > 400 || (looks_ == 200 && !remove())) return false;
    ::usleep(500);
    return true;
  }

private:
  /// If its maker was killed.
  [[nodiscard]] bool remove() const noexcept {
    const MakerLock lock(name_);
    if (!lock.is_held()) return false;
    const auto seg = SHMSegment::open(name_);
    if (!seg && seg.error() != std::errc::invalid_argument) return seg.error() == std::errc::no_such_file_or_directory;
    if (seg && (seg->size() < sizeof(uint64_t) || static_cast<const std::atomic<uint64_t> *>(seg->base())->load() != 0)) return false;
    return SHMSegment::unlink(name_).has_value();
  }
  std::string_view name_;
  int looks_ = 0;
};

/**
 * @brief Memory that begins with a `Header`, if it is complete and what it says can be true.
 *
 * Another process has written it: `is_right(header, size)` must believe nothing. `resource_unavailable_try_again` while it is being made,
 * `invalid_argument` if it is something else.
 */
template <typename Header, typename IsRight>
Result<SHMSegment> open_complete(std::string_view name, uint64_t magic, IsRight is_right) {
  auto seg = SHMSegment::open(name);
  if (!seg) return seg;
  if (seg->size() < sizeof(Header)) return qbuem::detail::failed(std::errc::invalid_argument);
  const auto &h = *static_cast<const Header *>(seg->base());
  const uint64_t first = h.magic.load(std::memory_order_acquire);
  if (first == 0) return qbuem::detail::failed(std::errc::resource_unavailable_try_again);
  if (first != magic || !is_right(h, seg->size())) return qbuem::detail::failed(std::errc::invalid_argument);
  return seg;
}
/// Whether a ring of `capacity` pieces of `each` bytes fits behind the first `begin` bytes of `size`.
[[nodiscard]] constexpr bool ring_fits(uint64_t capacity, uint64_t least, size_t each, size_t begin, size_t size) noexcept {
  return capacity >= least && std::has_single_bit(capacity) && size >= begin && capacity <= (size - begin) / each;
}

/// `open()`, or `make()` if there is none, for peers that start in any order. Waits for one that makes it at the same moment, and
/// takes the place of one that was killed while it did.
template <typename Open, typename Make>
auto open_or_make(std::string_view name, Open open, Make make) -> decltype(open()) {
  for (HalfMade half(name);;) {
    auto r = open();
    if (r) return r;
    if (r.error() == std::errc::no_such_file_or_directory) {
      r = make();
      if (r || r.error() != std::errc::file_exists) return r;
    } else if (r.error() != std::errc::resource_unavailable_try_again && r.error() != std::errc::invalid_argument) {
      return r;
    }
    if (!half.look_again()) return r;
  }
}

/// Who waits through an object, and has to be told of its stop(). None of this needs memory, so it cannot fail.
struct Sleeper : Reactor::Poller, Reactor::Soon {
  Reactor *reactor = nullptr;
  virtual void look_and_wake() = 0;

protected:
  ~Sleeper() = default;

private:
  friend class Sleepers;
  struct Told : Reactor::Soon {
    void call(void (*f)(Reactor::Soon *)) noexcept { this->run_ = f; }
    Sleeper *who = nullptr;
    bool is_told = false; ///< It is in the list of the reactor.
  };
  Told told_;
  Sleeper *before_ = nullptr;
  Sleeper *after_ = nullptr;
};
class Sleepers {
public:
  void add(Sleeper *s) noexcept {
    const std::scoped_lock lock(mutex_);
    s->before_ = nullptr;
    s->after_ = first_;
    if (first_ != nullptr) first_->before_ = s;
    first_ = s;
  }
  /// On the thread of its reactor.
  void remove(Sleeper *s) noexcept {
    const std::scoped_lock lock(mutex_);
    (s->before_ != nullptr ? s->before_->after_ : first_) = s->after_;
    if (s->after_ != nullptr) s->after_->before_ = s->before_;
    if (std::exchange(s->told_.is_told, false)) s->reactor->cancel_soon(&s->told_);
  }
  /// Each looks again, on its thread.
  void tell_all() {
    const std::scoped_lock lock(mutex_);
    for (Sleeper *s = first_; s != nullptr; s = s->after_) {
      if (std::exchange(s->told_.is_told, true)) continue;
      s->told_.who = s;
      s->told_.call([](Reactor::Soon *soon) {
        auto *const told = static_cast<Sleeper::Told *>(soon);
        told->is_told = false; // without the lock: tell_all() comes only once
        told->who->look_and_wake();
      });
      s->reactor->run_soon_from_any(&s->told_);
    }
  }

private:
  std::mutex mutex_;
  Sleeper *first_ = nullptr;
};

} // namespace detail

/** @brief What all kinds of channels have in common for those who wait. */
class Waitable {
public:
  /** @brief End all waiting through this object, now and later. Other processes do not notice. */
  void stop() {
    if (!stopped_.exchange(true)) sleepers_.tell_all();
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

protected:
  Waitable() = default;
  ~Waitable() = default;

  /// By stop().
  std::atomic<bool> stopped_{false};
  /// By set_spin().
  std::atomic<std::chrono::nanoseconds> spin_{std::chrono::nanoseconds(0)};
  /// Who waits through this object.
  detail::Sleepers sleepers_;
};

namespace detail {

/**
 * What a coroutine awaits until `op.attempt(channel)` is true.
 *
 * `Channel` derives from `Waitable`, makes this class its friend and has `look_for_ended()`. `Op` also has
 * `announce(channel)`, after which whoever changes something writes a byte to `fifo(channel)`,
 * `retract(channel)`, which takes that back if no byte was written, and `take()` for the result.
 */
template <typename Channel, typename Op>
class [[nodiscard]] ShmWait final : private Sleeper {
public:
  ShmWait(Channel &c, Op op) noexcept : c_(c), op_(std::move(op)) {}
  ~ShmWait() {
    // The coroutine is destroyed while it waits.
    if (stage_ == Stage::Asleep) {
      op_.retract(c_);
      get_up();
    } else if (stage_ == Stage::Polling) {
      this->reactor->remove_poller(this);
      leave();
    } else if (stage_ == Stage::Soon) {
      this->reactor->cancel_soon(this);
    }
  }

  using Value = decltype(std::declval<Op &>().take());
  operator Task<Value>() && { // NOLINT(google-explicit-constructor)
    return [](Channel *c, Op op) -> Task<Value> { co_return co_await ShmWait(*c, std::move(op)); }(&c_, std::move(op_));
  }

  bool await_ready() noexcept {
    // Now and then the other work of this thread gets its turn, like with sockets.
    if (is_over_ = qbuem::detail::io_turn_is_over(); is_over_) return false;
    ++qbuem::detail::t_immediate_io;
    return spin();
  }
  bool await_suspend(std::coroutine_handle<> handle) {
    handle_ = handle;
    this->reactor = Reactor::current();
    if (this->reactor == nullptr) { // there is no other work whose turn it could be
      qbuem::detail::t_immediate_io = 0;
      if (!spin()) block();
      return false;
    }
    if (is_over_) {
      stage_ = Stage::Soon;
      this->run_ = [](Reactor::Soon *s) {
        auto *me = static_cast<ShmWait *>(s);
        me->stage_ = Stage::Awake;
        if (me->spin()) me->handle_.resume(); // last
        else me->wait();
      };
      this->reactor->run_next_turn(this);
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
    const auto end = qbuem::detail::later(std::chrono::steady_clock::now(), limit);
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
    op_.announce(c_);
    if (!op_.attempt(c_)) return false;
    op_.retract(c_); // or its byte is on the way, and wakes somebody for nothing
    return true;
  }
  /// As long as the reactor is awake it calls look(). Only before it sleeps comes before_sleep().
  void wait() {
    stage_ = Stage::Polling;
    c_.sleepers_.add(this);
    this->reactor->add_poller(this);
  }
  bool look() override {
    if (!op_.attempt(c_)) return false;
    go_on_soon();
    return true;
  }
  void before_sleep() override {
    c_.look_for_ended();
    fd_ = op_.fifo(c_).borrow();
    if (announce()) { // after it is in the list: stop() either finds it there or is seen
      go_on_soon();
      return;
    }
    is_watched_ = fd_ >= 0 && this->reactor->register_event(fd_, EventType::Read, [this](int) {
      while (detail::WakeFifo::take(fd_))
        if (op_.attempt(c_) || announce()) return wake();
    });
    stage_ = Stage::Asleep;
    if (!is_watched_) look_after_ms_ = 1; // no more fds
    if (!start_timer() && !is_watched_) {
      stay_awake();
      throw std::bad_alloc(); // the reactor asks again a little later
    }
  }
  /// Nothing would wake this one: no fds and no memory.
  void stay_awake() {
    op_.retract(c_);
    if (fd_ >= 0) op_.fifo(c_).give_back(std::exchange(fd_, -1));
    stage_ = Stage::Polling;
  }
  void go_on_soon() {
    leave();
    stage_ = Stage::Soon;
    this->run_ = [](Reactor::Soon *s) {
      auto *me = static_cast<ShmWait *>(s);
      me->stage_ = Stage::Awake;
      me->handle_.resume(); // last
    };
    this->reactor->run_soon(this);
  }
  bool start_timer() {
    const auto t = this->reactor->register_timer(look_after_ms_, [this](int) {
      timer_ = -1;
      look_and_wake();
    });
    timer_ = t ? *t : -1;
    return t.has_value();
  }
  void look_and_wake() override {
    c_.look_for_ended();
    if (op_.attempt(c_)) {
      if (stage_ == Stage::Asleep) op_.retract(c_);
      else this->reactor->remove_poller(this);
      return wake();
    }
    if (stage_ == Stage::Asleep && timer_ < 0 && !start_timer() && !is_watched_) {
      stay_awake();
      this->reactor->add_poller(this);
    }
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
    c_.sleepers_.remove(this);
  }
  /// For a thread without a reactor. Nobody can tell it of stop(), so it looks more often.
  void block() {
    const int fd = op_.fifo(c_).borrow();
    while (!op_.attempt(c_) && !announce()) {
      c_.look_for_ended();
      pollfd p{.fd = fd, .events = POLLIN, .revents = 0};
      if (::poll(&p, 1, kLookAnywayMs / 10) <= 0 || !detail::WakeFifo::take(fd)) op_.retract(c_);
    }
    if (fd >= 0) op_.fifo(c_).give_back(fd);
  }

  Channel &c_;
  Op op_;
  std::coroutine_handle<> handle_;
  int fd_ = -1;
  int timer_ = -1;
  int look_after_ms_ = kLookAnywayMs;
  bool is_watched_ = false; ///< Its fd, by the reactor.
  bool is_over_ = false; ///< The turn of this thread, before anything was tried.
  enum class Stage : uint8_t { Awake, Soon, Polling, Asleep } stage_ = Stage::Awake;
};

} // namespace detail
} // namespace qbuem::shm
