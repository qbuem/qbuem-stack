#pragma once

/**
 * @file qbuem/net/fd_passing.hpp
 * @brief Open files over a Unix socket, for the library itself. Programs use `UnixSocket::send_fds()`.
 * @ingroup qbuem_net
 */

#include <qbuem/core/awaiters.hpp>
#include <qbuem/core/fd.hpp>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstddef>
#include <cstring>
#include <fcntl.h>
#include <span>
#include <sys/socket.h>
#include <sys/uio.h>

namespace qbuem::detail {

/// Can be sent at once on all systems.
inline constexpr size_t kMostFdsToSend = 253;
/// Can come at once: Linux 253, macOS up to 512.
inline constexpr size_t kMostFdsToCome = 512;

template <size_t N>
union FdMessage {
  cmsghdr align;
  std::array<char, CMSG_SPACE(N * sizeof(int))> bytes;
};

/// One message with files and at least one byte. Does not wait. Returns what sendmsg() does.
template <size_t N = kMostFdsToSend>
[[nodiscard]] ssize_t send_files(int socket, std::span<const int> fds, std::span<const std::byte> bytes) noexcept {
  if (fds.empty() || fds.size() > N || bytes.empty()) {
    errno = EINVAL;
    return -1;
  }
  iovec v{const_cast<std::byte *>(bytes.data()), bytes.size()}; // NOLINT(cppcoreguidelines-pro-type-const-cast)
  FdMessage<N> control; // NOLINT(cppcoreguidelines-pro-type-member-init)
  std::memset(&control, 0, CMSG_SPACE(fds.size_bytes()));
  msghdr m{};
  m.msg_iov = &v;
  m.msg_iovlen = 1;
  m.msg_control = &control;
  m.msg_controllen = static_cast<decltype(m.msg_controllen)>(CMSG_SPACE(fds.size_bytes()));
  cmsghdr *c = CMSG_FIRSTHDR(&m);
  c->cmsg_level = SOL_SOCKET;
  c->cmsg_type = SCM_RIGHTS;
  c->cmsg_len = static_cast<decltype(c->cmsg_len)>(CMSG_LEN(fds.size_bytes()));
  std::memcpy(CMSG_DATA(c), fds.data(), fds.size_bytes());
  return ::sendmsg(socket, &m, MSG_DONTWAIT | kNoSignal);
}

/**
 * @brief Take one message. Does not wait.
 *
 * There is room for all files that can come at once, however few the caller wants: macOS opens also those for which there is no room, and
 * does not tell their numbers, so nobody could close them.
 *
 * @param each Gets each file as an `Fd`, which is closed unless it is kept. They are not inherited by other programs.
 * @param lost True if the system could not open all of them: this process may have too many.
 * @returns What recvmsg() does.
 */
template <typename Each>
[[nodiscard]] ssize_t receive_files(int socket, std::span<std::byte> bytes, Each &&each, bool &lost) noexcept {
  lost = false;
  if (bytes.empty()) {
    errno = EINVAL;
    return -1;
  }
  iovec v{bytes.data(), bytes.size()};
  FdMessage<kMostFdsToCome> control; // NOLINT(cppcoreguidelines-pro-type-member-init)
  msghdr m{};
  m.msg_iov = &v;
  m.msg_iovlen = 1;
  m.msg_control = &control;
  m.msg_controllen = sizeof(control);
  int flags = MSG_DONTWAIT;
#ifdef MSG_CMSG_CLOEXEC
  flags |= MSG_CMSG_CLOEXEC;
#endif
  const ssize_t got = ::recvmsg(socket, &m, flags);
  if (got < 0) return got;
  for (cmsghdr *c = CMSG_FIRSTHDR(&m); c != nullptr; c = CMSG_NXTHDR(&m, c)) {
    if (c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_RIGHTS) continue;
    for (size_t at = CMSG_LEN(0); at + sizeof(int) <= c->cmsg_len; at += sizeof(int)) {
      int raw = -1;
      std::memcpy(&raw, reinterpret_cast<const char *>(c) + at, sizeof(int));
      Fd one(raw);
#ifndef MSG_CMSG_CLOEXEC
      (void)::fcntl(raw, F_SETFD, FD_CLOEXEC);
#endif
      each(std::move(one));
    }
  }
  lost = (m.msg_flags & MSG_CTRUNC) != 0;
  return got;
}

} // namespace qbuem::detail
