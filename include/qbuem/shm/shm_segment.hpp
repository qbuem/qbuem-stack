#pragma once

/**
 * @file qbuem/shm/shm_segment.hpp
 * @brief Memory that processes share by a name.
 * @ingroup qbuem_shm
 */

#include <qbuem/common.hpp>
#include <qbuem/shm/shm_compat.hpp>

#include <array>
#include <cerrno>
#include <charconv>
#include <cstddef>
#include <fcntl.h>
#include <string_view>
#include <sys/mman.h>
#include <sys/stat.h>
#include <system_error>
#include <unistd.h>
#include <utility>

namespace qbuem::shm {

namespace detail {
/// The name of a file, without memory for it: names have to be removed also when there is none.
class FileName {
public:
  FileName &operator<<(std::string_view s) noexcept {
    for (const char c : s) *this << c;
    return *this;
  }
  FileName &operator<<(char c) noexcept {
    if (size_ + 1 < bytes_.size()) bytes_[size_++] = c;
    else is_too_long_ = true;
    return *this;
  }
  FileName &operator<<(size_t n) noexcept {
    std::array<char, 20> digits; // NOLINT(cppcoreguidelines-pro-type-member-init)
    return *this << std::string_view(digits.data(), std::to_chars(digits.data(), digits.data() + digits.size(), n).ptr);
  }
  /// Empty if it is longer than any system allows.
  [[nodiscard]] const char *c_str() const noexcept { return is_too_long_ ? "" : bytes_.data(); }
  [[nodiscard]] bool is_too_long() const noexcept { return is_too_long_; }

private:
  std::array<char, 512> bytes_{};
  size_t size_ = 0;
  bool is_too_long_ = false;
};
} // namespace detail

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

  /**
   * @brief New memory, all zero. An existing one of that name fails with `file_exists`.
   *
   * On Linux it is taken from the system at once, so that a lack of memory (`/dev/shm` of a
   * container has 64 MiB) is an error here, and not a signal when it is written to.
   */
  static Result<SHMSegment> create(std::string_view name, size_t size) { return make(name, size, O_CREAT | O_EXCL | O_RDWR); }
  /** @brief Existing memory. `permission_denied` if it is of another user, who could write anything into it. */
  static Result<SHMSegment> open(std::string_view name) { return make(name, 0, O_RDWR); }
  /** @brief Take the name away. The memory stays for those who have it mapped. */
  static Result<void> unlink(std::string_view name) noexcept {
    const detail::FileName p = path(name);
    if (p.is_too_long()) return std::unexpected(std::make_error_code(std::errc::filename_too_long));
    if (::shm_unlink(p.c_str()) != 0 && errno != ENOENT) return failure();
    return {};
  }

  /// The first byte.
  [[nodiscard]] void *base() const noexcept { return base_; }
  /** @brief At least what `create()` was given: systems round up to whole pages. */
  [[nodiscard]] size_t size() const noexcept { return size_; }
  /// Is there memory?
  [[nodiscard]] bool valid() const noexcept { return base_ != nullptr; }

private:
  static detail::FileName path(std::string_view name) noexcept {
    detail::FileName p;
    p << (name.starts_with('/') ? "" : "/") << name;
    return p;
  }
  static std::unexpected<std::error_code> failure() { return std::unexpected(std::error_code(errno, std::system_category())); }
  static Result<SHMSegment> make(std::string_view name, size_t size, int flags) {
    const detail::FileName p = path(name);
    if (p.is_too_long()) return std::unexpected(std::make_error_code(std::errc::filename_too_long));
    const int fd = ::shm_open(p.c_str(), flags, 0600);
    if (fd < 0) return failure();
    struct stat st{};
    void *base = MAP_FAILED;
    if ((size == 0 || resize(fd, size)) && ::fstat(fd, &st) == 0) {
      if ((flags & O_CREAT) == 0 && st.st_uid != ::geteuid()) {
        ::close(fd);
        return std::unexpected(std::make_error_code(std::errc::permission_denied));
      }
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

public:
  /// With memory for all of it, so that it is now that there is an error if there is none, and not a signal at the first write.
  static bool resize(int fd, size_t size) noexcept {
#if defined(__linux__) && !defined(__ANDROID__)
    int e = 0;
    do e = ::posix_fallocate(fd, 0, static_cast<off_t>(size));
    while (e == EINTR);
    errno = e;
    return e == 0;
#else
    return ::ftruncate(fd, static_cast<off_t>(size)) == 0;
#endif
  }

private:

  void *base_ = nullptr;
  size_t size_ = 0;
};

} // namespace qbuem::shm
