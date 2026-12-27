#pragma once

/**
 * @file qbuem/shm/shm_segment.hpp
 * @brief Memory that processes share by a name.
 * @ingroup qbuem_shm
 */

#include <qbuem/common.hpp>
#include <qbuem/shm/shm_compat.hpp>

#include <cerrno>
#include <cstddef>
#include <fcntl.h>
#include <string>
#include <string_view>
#include <sys/mman.h>
#include <sys/stat.h>
#include <system_error>
#include <unistd.h>
#include <utility>

namespace qbuem::shm {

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
  /** @brief Existing memory. */
  static Result<SHMSegment> open(std::string_view name) { return make(name, 0, O_RDWR); }
  /** @brief Take the name away. The memory stays for those who have it mapped. */
  static Result<void> unlink(std::string_view name) noexcept {
    try {
      if (::shm_unlink(path(name).c_str()) != 0 && errno != ENOENT) return failure();
    } catch (const std::bad_alloc &) { // for the name
      return std::unexpected(std::make_error_code(std::errc::not_enough_memory));
    }
    return {};
  }

  /// The first byte.
  [[nodiscard]] void *base() const noexcept { return base_; }
  /** @brief At least what `create()` was given: systems round up to whole pages. */
  [[nodiscard]] size_t size() const noexcept { return size_; }
  /// Is there memory?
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
    if ((size == 0 || resize(fd, size)) && ::fstat(fd, &st) == 0) {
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
