#pragma once

/**
 * @file qbuem/core/socket_calls.hpp
 * @brief recv() and send() that never wait, and epoll_wait(), without the price of pthread_cancel().
 *
 * In a program with several threads glibc makes each of these calls a cancellation point, with two atomic
 * operations around it. They are not needed: threads of a reactor are never cancelled. Sanitizers have to see
 * the functions of the C library, so they get those.
 */

#include <sys/socket.h>
#include <sys/types.h>

#include <cstddef>

#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
#define QBUEM_LIBC_CALLS 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer) || __has_feature(memory_sanitizer)
#define QBUEM_LIBC_CALLS 1
#endif
#endif
#if defined(__linux__) && defined(__GLIBC__) && defined(__LP64__) && !defined(QBUEM_LIBC_CALLS)
#include <sys/syscall.h>
#include <unistd.h>
#define QBUEM_DIRECT_CALLS 1
#endif
#undef QBUEM_LIBC_CALLS

namespace qbuem::detail {

/// recv() with MSG_DONTWAIT.
inline ssize_t recv_now(int fd, void *buffer, size_t size) noexcept {
#ifdef QBUEM_DIRECT_CALLS
  return ::syscall(SYS_recvfrom, fd, buffer, size, MSG_DONTWAIT, nullptr, nullptr);
#else
  return ::recv(fd, buffer, size, MSG_DONTWAIT);
#endif
}

/// send() with MSG_DONTWAIT and @p flags.
inline ssize_t send_now(int fd, const void *data, size_t size, int flags) noexcept {
#ifdef QBUEM_DIRECT_CALLS
  return ::syscall(SYS_sendto, fd, data, size, MSG_DONTWAIT | flags, nullptr, 0);
#else
  return ::send(fd, data, size, MSG_DONTWAIT | flags);
#endif
}

/// Nothing can be sent or received any more, and whoever waits for that wakes up. macOS refuses SHUT_RDWR if reading has
/// been shut before, and then wakes nobody.
inline void shut(int fd) noexcept {
  if (::shutdown(fd, SHUT_RDWR) != 0) (void)::shutdown(fd, SHUT_WR);
}

} // namespace qbuem::detail
