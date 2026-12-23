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
 * Sockets can say "not yet", files cannot: `pread()` waits for the disk. On Linux a read is first
 * tried in a way that takes only what is in memory already (`RWF_NOWAIT`), which costs no more than
 * a plain `pread()`. Everything else is done by up to 16 threads, created when needed; going there
 * and back costs some 10 to 20 µs. On macOS that is every read.
 *
 * Reads and writes at different offsets may be under way at the same time.
 */

#include <qbuem/common.hpp>
#include <qbuem/core/offload_pool.hpp>
#include <qbuem/core/reactor.hpp>
#include <qbuem/core/task.hpp>

#include <atomic>
#include <cerrno>
#include <coroutine>
#include <cstddef>
#include <cstring>
#include <fcntl.h>
#include <memory>
#include <new>
#include <span>
#include <string>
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

  [[nodiscard]] std::byte *data() noexcept { return data_; }
  [[nodiscard]] const std::byte *data() const noexcept { return data_; }
  [[nodiscard]] size_t size() const noexcept { return size_; }
  [[nodiscard]] std::span<std::byte> span() noexcept { return {data_, size_}; }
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

public:
  /// @param fast Whether to try without a thread first.
  FileOp(int fd, std::span<Bytes> buf, off_t offset, bool fast) noexcept
      : now_{.fd = fd, .data = buf.data(), .size = buf.size(), .offset = offset, .stage = {}, .waiter = {}}, fast_(fast) {}
  FileOp(const FileOp &) = delete;
  FileOp &operator=(const FileOp &) = delete;
  FileOp(FileOp &&o) noexcept // before it is awaited
      : FileOp(o.now_.fd, {o.now_.data, o.now_.size}, o.now_.offset, o.fast_) {}
  FileOp &operator=(FileOp &&) = delete;
  ~FileOp() {
    if (!later_) return;
    later_->waiter = nullptr;
    auto expected = Stage::Queued;
    if (!later_->stage.compare_exchange_strong(expected, Stage::Cancelled, std::memory_order_acq_rel) && expected == Stage::Running)
      later_->stage.wait(Stage::Running, std::memory_order_acquire);
  }

  bool await_ready() noexcept {
#if defined(__linux__) && defined(RWF_NOWAIT)
    while (fast_ && now_.done < now_.size) {
      const iovec v{const_cast<std::byte *>(now_.data) + now_.done, now_.size - now_.done}; // NOLINT(cppcoreguidelines-pro-type-const-cast)
      const off_t at = now_.offset + static_cast<off_t>(now_.done);
      const ssize_t n = Write ? ::pwritev2(now_.fd, &v, 1, at, RWF_NOWAIT) : ::preadv2(now_.fd, &v, 1, at, RWF_NOWAIT);
      if (n == 0) return true; // the end
      if (n < 0) break;        // not in memory, or this file system cannot do it, or an error: that will come again
      now_.done += static_cast<size_t>(n);
    }
#endif
    return now_.done == now_.size;
  }
  bool await_suspend(std::coroutine_handle<> h) {
    Reactor *const reactor = Reactor::current();
    if (reactor == nullptr) { // nobody is kept waiting
      now_.work();
      return false;
    }
    const auto state = std::make_shared<State>(now_.fd, now_.data, now_.size, now_.offset, now_.done);
    state->waiter = h;
    file_threads().submit([state, link = reactor->link()]() mutable {
      auto expected = Stage::Queued;
      if (!state->stage.compare_exchange_strong(expected, Stage::Running, std::memory_order_acq_rel)) return;
      state->work();
      state->stage.store(Stage::Done, std::memory_order_release);
      state->stage.notify_all();
      (void)link->post([s = std::move(state)] {
        if (s->waiter) s->waiter.resume();
      });
    });
    later_ = state;
    return true;
  }
  Result<size_t> await_resume() noexcept {
    const std::shared_ptr<State> later = std::move(later_);
    const State &s = later ? *later : now_;
    if (s.error != 0) return std::unexpected(std::error_code(s.error, std::system_category()));
    if (Write && s.done < s.size) return std::unexpected(std::make_error_code(std::errc::no_space_on_device));
    return s.done;
  }

  operator Task<Result<size_t>>() && { // NOLINT(google-explicit-constructor)
    return [](FileOp op) -> Task<Result<size_t>> { co_return co_await op; }(std::move(*this));
  }

private:
  State now_;
  bool fast_;
  std::shared_ptr<State> later_;
};

} // namespace detail

/** @brief An open file. Closed when it is destroyed, which must not happen before its reads and writes are done. */
class AsyncFile {
public:
  AsyncFile() noexcept = default;
  /// Takes over an open file.
  explicit AsyncFile(int fd) noexcept : fd_(fd) {}
  ~AsyncFile() {
    if (fd_ >= 0) ::close(fd_);
  }
  AsyncFile(const AsyncFile &) = delete;
  AsyncFile &operator=(const AsyncFile &) = delete;
  AsyncFile(AsyncFile &&o) noexcept : fd_(std::exchange(o.fd_, -1)), direct_(o.direct_) {}
  AsyncFile &operator=(AsyncFile &&o) noexcept {
    if (this != &o) {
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

  /** @brief Fill `buf` from there on. Gives how many bytes, less than asked only at the end of the file. */
  detail::FileOp<false> read_at(std::span<std::byte> buf, off_t offset) const noexcept { return {fd_, buf, offset, !direct_}; }
  /** @brief Write all of `buf`. */
  detail::FileOp<true> write_at(std::span<const std::byte> buf, off_t offset) const noexcept {
    return {fd_, buf, offset, false};
  }

  /** @brief Wait until everything that was written is on the disk. */
  [[nodiscard]] Task<Result<void>> sync() const {
    return in_thread([fd = fd_] {
#ifdef __APPLE__
      return ::fcntl(fd, F_FULLFSYNC) == -1 ? ::fsync(fd) : 0; // fsync() alone stops at the disk's own cache
#else
      return ::fdatasync(fd);
#endif
    });
  }

  [[nodiscard]] Result<uint64_t> size() const noexcept {
    struct stat st{};
    if (::fstat(fd_, &st) != 0) return std::unexpected(std::error_code(errno, std::system_category()));
    return static_cast<uint64_t>(st.st_size);
  }

  /** @brief Close it, and hear about errors of earlier writes that some file systems tell only now. */
  [[nodiscard]] Task<Result<void>> close() {
    const int fd = std::exchange(fd_, -1);
    return in_thread([fd] { return fd < 0 ? 0 : ::close(fd); });
  }

  [[nodiscard]] int fd() const noexcept { return fd_; }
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

  int fd_ = -1;
  bool direct_ = false;
};

} // namespace qbuem
