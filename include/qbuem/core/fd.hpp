#pragma once

/**
 * @file qbuem/core/fd.hpp
 * @brief A file descriptor with an owner, for the library itself.
 * @ingroup qbuem_core
 */

#include <unistd.h>
#include <utility>

namespace qbuem::detail {

/// Closes its descriptor at the end.
class Fd {
public:
  Fd() noexcept = default;
  explicit Fd(int fd) noexcept : fd_(fd) {}
  Fd(Fd &&o) noexcept : fd_(std::exchange(o.fd_, -1)) {}
  Fd &operator=(Fd &&o) noexcept {
    std::swap(fd_, o.fd_);
    return *this;
  }
  Fd(const Fd &) = delete;
  Fd &operator=(const Fd &) = delete;
  ~Fd() {
    if (fd_ >= 0) ::close(fd_);
  }
  /// -1 if there is none.
  [[nodiscard]] int get() const noexcept { return fd_; }
  /// Whoever calls this has to close it.
  int release() noexcept { return std::exchange(fd_, -1); }

private:
  int fd_ = -1;
};

} // namespace qbuem::detail
