#pragma once

/**
 * @file qbuem/video/v4l2.hpp
 * @brief Cameras of Linux. open() uses this for `/dev/video*`; include it only to put something between it and the kernel.
 * @ingroup qbuem_video
 *
 * The pictures stay where the driver writes them. A buffer goes back to the driver when the last handle of its Frame is
 * gone. At least one always stays with the driver: if your program has all the others, a new picture is dropped.
 */

#include <qbuem/video/source.hpp>

#include <cstddef>
#include <memory>
#include <string>
#include <sys/types.h>

namespace qbuem::video {

/// The calls to the kernel, as in the manual: -1 and `errno`. Replace it to test without a camera. From any thread.
class Kernel {
public:
  Kernel() = default;
  Kernel(const Kernel &) = delete;
  Kernel &operator=(const Kernel &) = delete;
  virtual ~Kernel() = default;
  /// As the system call.
  virtual int open(const char *path, int flags);
  /// As the system call.
  virtual int close(int fd);
  /// As the system call.
  virtual int ioctl(int fd, unsigned long request, void *argument);
  /// As the system call, to read, write and share.
  virtual void *mmap(std::size_t length, int fd, off_t offset);
  /// As the system call.
  virtual int munmap(void *memory, std::size_t length);
};

/// `not_supported` where there is no V4L2.
Result<SourcePtr> open_v4l2(const std::string &path, const Options &options = {}, std::shared_ptr<Kernel> kernel = {});

} // namespace qbuem::video
