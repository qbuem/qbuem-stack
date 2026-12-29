#pragma once

/**
 * @file qbuem/io/async_file.hpp
 * @brief Files, without keeping the reactor waiting for the disk.
 * @ingroup qbuem_io_buffers
 *
 * @code
 * auto file = co_await AsyncFile::open("data.bin", O_RDONLY);
 * if (!file) co_return std::unexpected(file.error());
 * std::array<std::byte, 4096> buffer;
 * auto n = co_await file->read_at(buffer, 0);     // Result<size_t>; less than asked only at the end
 * @endcode
 *
 * Sockets can say "not yet", files cannot: `pread()` waits for the disk. A read of up to 256 KB is
 * done at once if the system has that part of the file in memory, for about a microsecond or less.
 * Everything else is done by up to 16 threads, created when needed; going there and back costs
 * some 5 to 25 µs.
 *
 * What is in memory Linux tells with `RWF_NOWAIT`. Where that is not possible, as on macOS, in the
 * file system of a container (overlayfs) and on tmpfs, `mincore()` is asked. That needs a file
 * that the user owns or may write; others are always read by a thread.
 *
 * Reads and writes at different offsets may be under way at the same time.
 */

#include <qbuem/common.hpp>
#include <qbuem/core/awaiters.hpp>
#include <qbuem/core/offload_pool.hpp>
#include <qbuem/core/reactor.hpp>
#include <qbuem/core/recycler.hpp>
#include <qbuem/core/task.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <coroutine>
#include <cstddef>
#include <cstring>
#include <fcntl.h>
#include <memory>
#include <mutex>
#include <new>
#include <span>
#include <string>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <system_error>
#include <unistd.h>
#include <utility>

namespace qbuem {

/** @brief Zeroed memory whose address and size are multiples of `Align`, for `AsyncFile::open_direct()`. */
template <size_t Align = 4096>
class AlignedBuffer {
  static_assert(Align >= 512 && (Align & (Align - 1)) == 0);

public:
  /** @param size Rounded up. */
  explicit AlignedBuffer(size_t size)
      : size_((size + Align - 1) & ~(Align - 1)), data_(static_cast<std::byte *>(::operator new(size_, std::align_val_t{Align}))) {
    std::memset(data_, 0, size_);
  }
  ~AlignedBuffer() { ::operator delete(data_, std::align_val_t{Align}); }
  AlignedBuffer(const AlignedBuffer &) = delete;
  AlignedBuffer &operator=(const AlignedBuffer &) = delete;
  AlignedBuffer(AlignedBuffer &&o) noexcept : size_(std::exchange(o.size_, 0)), data_(std::exchange(o.data_, nullptr)) {}
  AlignedBuffer &operator=(AlignedBuffer &&o) noexcept {
    std::swap(size_, o.size_);
    std::swap(data_, o.data_);
    return *this;
  }

  /// The first byte.
  [[nodiscard]] std::byte *data() noexcept { return data_; }
  /// The first byte.
  [[nodiscard]] const std::byte *data() const noexcept { return data_; }
  /// Bytes that it has.
  [[nodiscard]] size_t size() const noexcept { return size_; }
  /// All of it.
  [[nodiscard]] std::span<std::byte> span() noexcept { return {data_, size_}; }
  /// All of it.
  [[nodiscard]] std::span<const std::byte> span() const noexcept { return {data_, size_}; }

private:
  size_t size_;
  std::byte *data_;
};

namespace detail {

inline OffloadPool &file_threads() {
  // Never destroyed: a thread may still be busy when the program ends.
  static OffloadPool &pool = *new OffloadPool(16); // NOLINT(cppcoreguidelines-owning-memory)
  return pool;
}

/// How many files are being synced. On macOS a read of such a file that somebody writes to waits for that, some milliseconds, even
/// if everything is in memory. So a reactor reads nothing itself meanwhile, of no file: nobody has to know which one it is.
inline constinit std::atomic<int> files_syncing{0};
struct Syncing {
  Syncing() noexcept { files_syncing.fetch_add(1, std::memory_order_relaxed); }
  ~Syncing() { files_syncing.fetch_sub(1, std::memory_order_relaxed); }
  Syncing(const Syncing &) = delete;
  Syncing &operator=(const Syncing &) = delete;
};

/// Larger reads go to a thread in any case: copying them would keep the reactor from its other work for too long.
inline constexpr size_t kReadAtOnce = size_t{256} * 1024;

/**
 * Tells whether a part of a file is in the memory of the system, so that reading it does not wait
 * for the disk. For file systems that cannot be asked to read without waiting: overlayfs (which
 * containers have) and tmpfs, and for macOS. The file is mapped for that, but never read through
 * the mapping. Nothing keeps the system from dropping the part a moment later; then one read waits.
 */
class InMemory {
public:
  explicit InMemory(int fd) noexcept : fd_(fd) {}
  ~InMemory() { unmap(); }
  InMemory(const InMemory &) = delete;
  InMemory &operator=(const InMemory &) = delete;

  /// Asked for on Linux first, where RWF_NOWAIT is better if the file system knows it.
  std::atomic<bool> is_needed{false};

  bool has(off_t offset, size_t size) noexcept {
    if (offset < 0 || size == 0 || size > kReadAtOnce) return false;
    const auto from = static_cast<size_t>(offset);
    const std::scoped_lock lock(mutex_);
    if (from + size > size_ && !map()) return false;
    const size_t end = std::min(from + size, size_);
    if (from >= end) return true; // the end of the file is known at once
    const size_t first = from / page() * page();
#ifdef __linux__
    using Flag = unsigned char;
#else
    using Flag = char;
#endif
    std::array<Flag, kReadAtOnce / 4096 + 1> pages; // NOLINT(cppcoreguidelines-pro-type-member-init): written by mincore()
    if (::mincore(static_cast<char *>(memory_) + first, end - first, pages.data()) != 0) return false;
    return std::all_of(pages.begin(), pages.begin() + static_cast<std::ptrdiff_t>((end - first + page() - 1) / page()),
                       [](Flag f) { return (f & 1) != 0; });
  }

private:
  static size_t page() noexcept {
    static const auto size = static_cast<size_t>(::sysconf(_SC_PAGESIZE));
    return size;
  }
  /// Map all of it, again if its size has changed. @returns false if nothing can be told about it.
  bool map() noexcept {
    struct stat st{};
    if (refused_ || ::fstat(fd_, &st) != 0) return false;
    const auto size = static_cast<size_t>(st.st_size);
    if (size == size_) return true;
    unmap();
    if (size == 0) return true;
    // To those who may neither write the file nor own it, mincore() says that everything is there.
    const bool may_ask = st.st_uid == ::geteuid() || (::fcntl(fd_, F_GETFL) & O_ACCMODE) != O_RDONLY;
    void *const m = may_ask && S_ISREG(st.st_mode) ? ::mmap(nullptr, size, PROT_READ, MAP_SHARED, fd_, 0) : MAP_FAILED;
    refused_ = m == MAP_FAILED;
    if (refused_) return false;
    memory_ = m;
    size_ = size;
    return true;
  }
  void unmap() noexcept {
    if (memory_ != nullptr) ::munmap(memory_, size_);
    memory_ = nullptr;
    size_ = 0;
  }

  int fd_;
  std::mutex mutex_;
  void *memory_ = nullptr;
  size_t size_ = 0;
  bool refused_ = false;
};

/**
 * Awaits one read or write of all bytes. May be destroyed meanwhile: it is not begun then, or if
 * a thread is at it already, the destructor waits for that, because it uses the buffer.
 */
template <bool Write>
class [[nodiscard]] FileOp {
  using Bytes = std::conditional_t<Write, const std::byte, std::byte>;
  enum class Stage : uint8_t { Queued, Running, Done, Cancelled };
  struct State {
    int fd;
    Bytes *data;
    size_t size;
    off_t offset;
    size_t done = 0;
    int error = 0;
    std::atomic<Stage> stage{Stage::Queued};
    std::coroutine_handle<> waiter;

    void work() noexcept {
      while (done < size) {
        ssize_t n = 0;
        if constexpr (Write) n = ::pwrite(fd, data + done, size - done, offset + static_cast<off_t>(done));
        else n = ::pread(fd, data + done, size - done, offset + static_cast<off_t>(done));
        if (n == 0) return;
        if (n > 0) {
          done += static_cast<size_t>(n);
        } else if (errno != EINTR) {
          error = errno;
          return;
        }
      }
    }
  };
  /// Shared with the thread that does it.
  struct Later : State, qbuem::detail::ComesBack<Later> {
    explicit Later(const State &s) noexcept : State{.fd = s.fd, .data = s.data, .size = s.size, .offset = s.offset, .done = s.done, .stage = {}, .waiter = {}} {}
    void come_back() const {
      if (this->waiter) this->waiter.resume();
    }
  };

public:
  /// @param memory To try without a thread first, or null.
  FileOp(int fd, std::span<Bytes> buf, off_t offset, InMemory *memory) noexcept
      : now_{.fd = fd, .data = buf.data(), .size = buf.size(), .offset = offset, .stage = {}, .waiter = {}}, memory_(memory) {}
  FileOp(const FileOp &) = delete;
  FileOp &operator=(const FileOp &) = delete;
  FileOp(FileOp &&o) noexcept // before it is awaited
      : FileOp(o.now_.fd, {o.now_.data, o.now_.size}, o.now_.offset, o.memory_) {}
  FileOp &operator=(FileOp &&) = delete;
  ~FileOp() {
    if (!later_) return;
    later_->waiter = nullptr;
    auto expected = Stage::Queued;
    if (!later_->stage.compare_exchange_strong(expected, Stage::Cancelled, std::memory_order_acq_rel) && expected == Stage::Running)
      later_->stage.wait(Stage::Running, std::memory_order_acquire);
  }

  bool await_ready() noexcept {
    if (now_.size == 0) return true;
    if constexpr (!Write) {
      if (memory_ == nullptr || now_.size > kReadAtOnce) return false;
#ifdef __APPLE__
      if (files_syncing.load(std::memory_order_relaxed) != 0) return false;
#endif
      if (qbuem::detail::io_turn_is_over()) { // others wait
        others_first_ = true;
        return false;
      }
      ++qbuem::detail::t_immediate_io;
#if defined(__linux__) && defined(RWF_NOWAIT)
      while (!memory_->is_needed.load(std::memory_order_relaxed)) {
        const iovec v{now_.data + now_.done, now_.size - now_.done};
        const ssize_t n = ::preadv2(now_.fd, &v, 1, now_.offset + static_cast<off_t>(now_.done), RWF_NOWAIT);
        if (n > 0) now_.done += static_cast<size_t>(n);
        if (n == 0 || now_.done == now_.size) return true;
        if (n < 0 && errno != EOPNOTSUPP) return false; // not in memory, or an error: that will come again
        if (n < 0) memory_->is_needed.store(true, std::memory_order_relaxed);
      }
#endif
      if (!memory_->has(now_.offset, now_.size)) return false;
      now_.work();
      return true;
    }
    return false;
  }
  bool await_suspend(std::coroutine_handle<> h) {
    Reactor *const reactor = Reactor::current();
    if (reactor == nullptr) { // nobody is kept waiting
      now_.work();
      return false;
    }
    if (std::exchange(others_first_, false)) {
      waiting_.yield(reactor, this, h, +[](FileOp *me, std::coroutine_handle<> handle) {
        if (me->await_ready() || !me->await_suspend(handle)) handle.resume();
      });
      return true;
    }
    try {
      later_ = std::allocate_shared<Later>(qbuem::detail::RecyclingAllocator<std::byte>{}, now_);
      later_->waiter = h;
      file_threads().submit([state = later_, link = reactor->link()]() mutable {
        auto expected = Stage::Queued;
        if (!state->stage.compare_exchange_strong(expected, Stage::Running, std::memory_order_acq_rel)) return;
        state->work();
        state->stage.store(Stage::Done, std::memory_order_release);
        state->stage.notify_all();
        (void)Later::to(*link, std::move(state));
      });
    } catch (const std::exception &) { // neither memory nor a thread for it: slower, but done
      later_.reset();
      now_.work();
      return false;
    }
    return true;
  }
  Result<size_t> await_resume() noexcept {
    const std::shared_ptr<Later> later = std::move(later_);
    const State &s = later ? static_cast<const State &>(*later) : now_;
    if (s.error != 0) return std::unexpected(std::error_code(s.error, std::system_category()));
    if (Write && s.done < s.size) return std::unexpected(std::make_error_code(std::errc::no_space_on_device));
    return s.done;
  }

  operator Task<Result<size_t>>() && { // NOLINT(google-explicit-constructor)
    return [](FileOp op) -> Task<Result<size_t>> { co_return co_await op; }(std::move(*this));
  }

private:
  State now_;
  InMemory *memory_;
  std::shared_ptr<Later> later_;
  qbuem::detail::Waiting<EventType::Read> waiting_;
  bool others_first_ = false;
};

} // namespace detail

/** @brief An open file. Closed when it is destroyed, which must not happen before its reads and writes are done. */
class AsyncFile {
public:
  AsyncFile() noexcept = default;
  /// Takes over an open file.
  explicit AsyncFile(int fd) noexcept : fd_(fd) {}
  ~AsyncFile() {
    memory_.reset(); // the mapping would keep a file that has been deleted
    if (fd_ >= 0) ::close(fd_);
  }
  AsyncFile(const AsyncFile &) = delete;
  AsyncFile &operator=(const AsyncFile &) = delete;
  AsyncFile(AsyncFile &&o) noexcept : fd_(std::exchange(o.fd_, -1)), direct_(o.direct_), memory_(std::move(o.memory_)) {}
  AsyncFile &operator=(AsyncFile &&o) noexcept {
    if (this != &o) {
      memory_ = std::move(o.memory_);
      if (fd_ >= 0) ::close(fd_);
      fd_ = std::exchange(o.fd_, -1);
      direct_ = o.direct_;
    }
    return *this;
  }

  /** @param flags As for `open(2)`. O_CLOEXEC is added. */
  [[nodiscard]] static Task<Result<AsyncFile>> open(std::string path, int flags, mode_t mode = 0644) {
    return open(std::move(path), flags, mode, false);
  }

  /**
   * @brief Open a file whose content is not to be kept in memory by the system.
   *
   * For programs with a cache of their own. On Linux (`O_DIRECT`) buffer, offset and size have to be
   * multiples of the block size, 4096 fits all: see `AlignedBuffer`. Some file systems cannot do it
   * and give `errc::invalid_argument`. It does not make writes durable: add `O_DSYNC` or call
   * `sync()`.
   */
  [[nodiscard]] static Task<Result<AsyncFile>> open_direct(std::string path, int flags, mode_t mode = 0644) {
    return open(std::move(path), flags, mode, true);
  }

  /**
   * @brief Fill `buf` from there on. Gives how many bytes, less than asked only at the end of the file.
   *
   * Up to 256 KB that the system has in memory are read at once. Everything else is read by
   * another thread, so that this one can go on.
   */
  detail::FileOp<false> read_at(std::span<std::byte> buf, off_t offset) const noexcept {
    return {fd_, buf, offset, direct_ ? nullptr : memory()};
  }
  /** @brief Write all of `buf`. */
  detail::FileOp<true> write_at(std::span<const std::byte> buf, off_t offset) const noexcept {
    return {fd_, buf, offset, nullptr};
  }

  /**
   * @brief Wait until everything that was written is on the disk.
   *
   * On macOS whoever writes to the file or reads it meanwhile waits for that too. This happens in other threads, never in a reactor.
   */
  [[nodiscard]] Task<Result<void>> sync() const {
    return in_thread([fd = fd_] {
      int r = 0;
      do {
#ifdef __APPLE__
        const detail::Syncing now;
        r = ::fcntl(fd, F_FULLFSYNC) == -1 ? ::fsync(fd) : 0; // fsync() alone stops at the disk's own cache
#else
        r = ::fdatasync(fd);
#endif
      } while (r != 0 && errno == EINTR);
      return r;
    });
  }

  /// Bytes of the file at the moment.
  [[nodiscard]] Result<uint64_t> size() const noexcept {
    struct stat st{};
    if (::fstat(fd_, &st) != 0) return std::unexpected(std::error_code(errno, std::system_category()));
    return static_cast<uint64_t>(st.st_size);
  }

  /** @brief Close it, and hear about errors of earlier writes that some file systems tell only now. */
  [[nodiscard]] Task<Result<void>> close() {
    memory_.reset();
    const int fd = std::exchange(fd_, -1);
    return in_thread([fd] { return fd < 0 ? 0 : ::close(fd); });
  }

  /// The file descriptor, -1 without a file. It stays the property of this.
  [[nodiscard]] int fd() const noexcept { return fd_; }
  /// Is a file open?
  [[nodiscard]] bool is_open() const noexcept { return fd_ >= 0; }

private:
  static Task<Result<AsyncFile>> open(std::string path, int flags, mode_t mode, bool direct) {
    if (path.find('\0') != std::string::npos) co_return std::unexpected(std::make_error_code(std::errc::invalid_argument));
    co_return co_await detail::file_threads().run([path = std::move(path), flags, mode, direct]() -> Result<AsyncFile> {
      int all = flags | O_CLOEXEC;
#ifdef O_DIRECT
      if (direct) all |= O_DIRECT;
#endif
      AsyncFile f(::open(path.c_str(), all, mode));
      if (f.fd_ < 0) return std::unexpected(std::error_code(errno, std::system_category()));
#ifdef F_NOCACHE
      if (direct) (void)::fcntl(f.fd_, F_NOCACHE, 1);
#endif
      f.direct_ = direct;
      return f;
    });
  }

  template <typename F>
  static Task<Result<void>> in_thread(F call) {
    const int e = co_await detail::file_threads().run([call] { return call() == 0 ? 0 : errno; });
    if (e != 0) co_return std::unexpected(std::error_code(e, std::system_category()));
    co_return {};
  }

  /// Null if there is no memory for it.
  detail::InMemory *memory() const noexcept {
    detail::InMemory *m = memory_.get();
    if (m != nullptr || fd_ < 0) return m;
    auto *const made = new (std::nothrow) detail::InMemory(fd_); // NOLINT(cppcoreguidelines-owning-memory)
    return memory_.set_first(made);
  }

  /// A unique_ptr that several threads can fill at the same time.
  class Owned {
  public:
    Owned() noexcept = default;
    ~Owned() { reset(); }
    Owned(const Owned &) = delete;
    Owned &operator=(const Owned &) = delete;
    Owned(Owned &&o) noexcept : p_(o.p_.exchange(nullptr, std::memory_order_acq_rel)) {}
    Owned &operator=(Owned &&o) noexcept {
      if (this != &o) delete p_.exchange(o.p_.exchange(nullptr, std::memory_order_acq_rel), std::memory_order_acq_rel);
      return *this;
    }
    [[nodiscard]] detail::InMemory *get() const noexcept { return p_.load(std::memory_order_acquire); }
    void reset() noexcept { delete p_.exchange(nullptr, std::memory_order_acq_rel); }
    detail::InMemory *set_first(detail::InMemory *mine) noexcept {
      detail::InMemory *first = nullptr;
      if (p_.compare_exchange_strong(first, mine, std::memory_order_acq_rel)) return mine;
      delete mine;
      return first;
    }

  private:
    std::atomic<detail::InMemory *> p_{nullptr};
  };

  int fd_ = -1;
  bool direct_ = false;
  mutable Owned memory_;
};

} // namespace qbuem
