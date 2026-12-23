#pragma once

/**
 * @file qbuem/io/zero_copy.hpp
 * @brief Zero-copy file-to-socket transfer utilities.
 * @ingroup qbuem_io_buffers
 *
 * Provides coroutine wrappers for `sendfile(2)` and `splice(2)` syscalls.
 * Data is moved within the kernel, enabling high-speed transfer without
 * a userspace copy.
 *
 * ### Platform-specific implementation
 * - Linux:  `sendfile(2)` — `<sys/sendfile.h>`, `splice(2)` — `<fcntl.h>`
 * - macOS:  `sendfile(2)` — different signature (`<sys/types.h>`, `<sys/socket.h>`)
 *
 * ### Design principles
 * - Wrapped as coroutine Tasks to provide an async interface
 * - Suspends via Reactor events until out_fd becomes writable
 * - Errors are returned as `Result<size_t>` without exceptions
 * @{
 */

#include <qbuem/common.hpp>
#include <qbuem/core/awaiters.hpp>
#include <qbuem/core/reactor.hpp>
#include <qbuem/core/task.hpp>

#include <cerrno>
#include <coroutine>
#include <sys/types.h>

#if defined(__linux__)
#  include <fcntl.h>
#  include <sys/sendfile.h>
#  include <sys/socket.h>
#  include <unistd.h>
#  include <linux/errqueue.h>
#  include <linux/in.h>    // IP_RECVERR
#  include <linux/in6.h>   // IPV6_RECVERR
#elif defined(__APPLE__)
#  include <sys/socket.h>
#  include <sys/types.h>
#  include <sys/uio.h>
#endif

namespace qbuem::zero_copy {

namespace detail {
using namespace qbuem::detail;
inline constexpr auto bytes_of = [](const auto &io) -> Result<size_t> {
  const IoResult r = io.await_resume();
  if (r.error != 0) return std::unexpected(error_of_io(r.error));
  return static_cast<size_t>(r.value);
};
} // namespace detail

// ─── sendfile ────────────────────────────────────────────────────────────────

/**
 * @brief Zero-copy file-to-socket transfer via `sendfile(2)`.
 *
 * Sends file data directly to a socket within the kernel.
 * No userspace buffer copy occurs, making it suitable for serving large files.
 *
 * Suspends the coroutine via a Reactor event until `out_fd` (the socket)
 * becomes writable.
 *
 * @param out_fd  Socket file descriptor to write data to (SOCK_STREAM).
 * @param in_fd   File descriptor to read from (regular file).
 * @param offset  Read start offset within `in_fd` (bytes).
 * @param count   Maximum number of bytes to transfer.
 * @returns Actual number of bytes transferred. error_code on failure.
 *
 * @note On Linux, `sendfile(2)` operates in the file-to-socket direction.
 *       On macOS, `sendfile(2)` has a different signature and is handled separately.
 */
inline auto sendfile(int out_fd, int in_fd,
                                     off_t offset, size_t count) {
  return detail::MappedIo(async_try<EventType::Write>(out_fd, [=](int fd) -> ssize_t {
#if defined(__linux__)
    off_t off = offset;
    return ::sendfile(fd, in_fd, &off, count);
#elif defined(__APPLE__)
    // Sent in part and would block: `len` says how much, and that is a success.
    auto len = static_cast<off_t>(count);
    const int rc = ::sendfile(in_fd, fd, offset, &len, nullptr, 0);
    return rc == 0 || (errno == EAGAIN && len > 0) ? static_cast<ssize_t>(len) : -1;
#else
    errno = ENOSYS;
    return -1;
#endif
  }), detail::bytes_of);
}

// ─── splice ──────────────────────────────────────────────────────────────────

/**
 * @brief Zero-copy fd-to-fd transfer via a pipe using `splice(2)`.
 *
 * Moves data between two file descriptors through a kernel pipe.
 * No userspace buffer copy occurs; socket-to-socket transfers are also supported.
 *
 * Suspends the coroutine via a Reactor event until `in_fd` becomes readable.
 *
 * @param in_fd  File descriptor to read from.
 * @param out_fd File descriptor to write to.
 * @param count  Maximum number of bytes to transfer.
 * @returns Actual number of bytes transferred. error_code on failure.
 *
 * @note Linux only. Returns `ENOSYS` on non-Linux platforms.
 */
inline Task<Result<size_t>> splice(int in_fd, int out_fd, size_t count) {
#if !defined(__linux__)
  (void)in_fd; (void)out_fd; (void)count;
  co_return unexpected(std::make_error_code(std::errc::function_not_supported));
#else
  struct Pipe {
    int fds[2] = {-1, -1}; // NOLINT(modernize-avoid-c-arrays)
    Pipe() = default;
    Pipe(const Pipe &) = delete;
    Pipe &operator=(const Pipe &) = delete;
    ~Pipe() {
      if (fds[0] >= 0) ::close(fds[0]);
      if (fds[1] >= 0) ::close(fds[1]);
    }
  } pipe;
  if (::pipe2(pipe.fds, O_NONBLOCK | O_CLOEXEC) != 0)
    co_return std::unexpected(std::error_code(errno, std::system_category()));

  const IoResult r = co_await async_try<EventType::Read>(in_fd, [&](int fd) -> ssize_t {
    return ::splice(fd, nullptr, pipe.fds[1], nullptr, count, SPLICE_F_MOVE | SPLICE_F_NONBLOCK);
  });
  if (r.error != 0) co_return std::unexpected(std::error_code(r.error, std::system_category()));

  // What is in the pipe has left in_fd for good, so all of it must reach out_fd.
  size_t left = static_cast<size_t>(r.value);
  while (left > 0) {
    const IoResult w = co_await async_try<EventType::Write>(out_fd, [&](int fd) -> ssize_t {
      return ::splice(pipe.fds[0], nullptr, fd, nullptr, left, SPLICE_F_MOVE | SPLICE_F_NONBLOCK);
    });
    if (w.error != 0) co_return std::unexpected(std::error_code(w.error, std::system_category()));
    left -= static_cast<size_t>(w.value);
  }
  co_return static_cast<size_t>(r.value);
#endif
}

// ─── send_zerocopy ───────────────────────────────────────────────────────────

/**
 * @brief Zero-copy socket send using the `MSG_ZEROCOPY` flag (Linux 4.14+).
 *
 * The kernel references the userspace buffer directly, avoiding a data copy
 * into the socket send buffer.
 *
 * The socket must have `SO_ZEROCOPY` set (via `setsockopt`) before calling.
 *
 * After the data is consumed by the network stack, the kernel posts a
 * completion notification to the socket's error queue.  Call
 * `wait_zerocopy()` to drain it.
 *
 * Suspends the coroutine until `sockfd` becomes writable via the Reactor.
 *
 * @param sockfd Socket file descriptor to send data on.
 * @param buf    Pointer to the data buffer to transmit.
 * @param len    Number of bytes to transmit.
 * @returns Number of bytes sent on success, or an error_code on failure.
 *
 * @note Linux 4.14+ only.  Returns `ENOSYS` on non-Linux platforms.
 */
inline Task<Result<size_t>> send_zerocopy(int sockfd,
                                           const void *buf, size_t len) {
#if !defined(__linux__)
  (void)sockfd; (void)buf; (void)len;
  co_return unexpected(std::make_error_code(std::errc::function_not_supported));
#else
  const IoResult r = co_await async_try<EventType::Write>(sockfd, [=](int fd) {
    return ::send(fd, buf, len, MSG_ZEROCOPY | MSG_DONTWAIT | MSG_NOSIGNAL);
  });
  if (r.error != 0) co_return std::unexpected(std::error_code(r.error, std::system_category()));
  co_return static_cast<size_t>(r.value);
#endif
}

// ─── wait_zerocopy ───────────────────────────────────────────────────────────

/**
 * @brief Wait for a `MSG_ZEROCOPY` completion notification from the errqueue.
 *
 * After a `send_zerocopy()` call the kernel posts a `sock_extended_err`
 * notification to the socket's error queue once the data has been consumed
 * by the network subsystem.
 *
 * This function uses `recvmsg(2)` with `MSG_ERRQUEUE` to drain the
 * notification and inspects the `sock_extended_err` fields `ee_errno` and
 * `ee_origin` to detect transmission failures.
 *
 * Suspends the coroutine until the Reactor reports the socket as readable
 * (errqueue data is reported as readable by epoll).
 *
 * @param sockfd Socket file descriptor whose errqueue should be drained.
 * @returns `void` on success, or an error_code if the kernel reported a
 *          transmission error or if `recvmsg` itself failed.
 *
 * @note Linux only.  Returns `ENOSYS` on non-Linux platforms.
 */
inline Task<Result<void>> wait_zerocopy(int sockfd) {
#if !defined(__linux__)
  (void)sockfd;
  co_return unexpected(std::make_error_code(std::errc::function_not_supported));
#else
  // A notification makes the socket report an error, which wakes readers and writers. Wait as a
  // writer: a reader would also be woken by data, again and again until somebody reads it.
  const IoResult r = co_await async_try<EventType::Write>(sockfd, [](int fd) -> ssize_t {
    alignas(cmsghdr) char control[256]; // NOLINT(modernize-avoid-c-arrays)
    msghdr msg{};
    msg.msg_control = control;
    msg.msg_controllen = sizeof(control);
    if (::recvmsg(fd, &msg, MSG_ERRQUEUE | MSG_DONTWAIT) < 0) return -1;
    for (cmsghdr *cm = CMSG_FIRSTHDR(&msg); cm != nullptr; cm = CMSG_NXTHDR(&msg, cm)) {
      if (cm->cmsg_type != IP_RECVERR && cm->cmsg_type != IPV6_RECVERR) continue;
      sock_extended_err ee{};
      __builtin_memcpy(&ee, CMSG_DATA(cm), sizeof(ee));
      if (ee.ee_errno != 0 || ee.ee_origin != SO_EE_ORIGIN_ZEROCOPY) {
        errno = ee.ee_errno != 0 ? static_cast<int>(ee.ee_errno) : EIO;
        return -1;
      }
      break;
    }
    return 0;
  });
  if (r.error != 0) co_return std::unexpected(std::error_code(r.error, std::system_category()));
  co_return {};
#endif
}

} // namespace qbuem::zero_copy

/** @} */ // end of qbuem_io_buffers
