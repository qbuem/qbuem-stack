#pragma once

/**
 * @file qbuem/io/socket_opts.hpp
 * @brief Socket options of which some exist only on Linux: elsewhere, and with a kernel that is too
 *        old, the error is `errc::not_supported`.
 * @ingroup qbuem_io
 */

#include <qbuem/common.hpp>

#include <cerrno>
#include <cstdint>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <system_error>

#ifdef __linux__
#include <array>
#include <linux/filter.h>
#endif

namespace qbuem::io {

namespace detail {
template <typename T>
Result<void> set_option(int fd, int level, int name, const T &value) noexcept {
  if (::setsockopt(fd, level, name, &value, sizeof(value)) == 0) return {};
  if (errno == ENOPROTOOPT) return std::unexpected(std::make_error_code(std::errc::not_supported));
  return std::unexpected(std::error_code(errno, std::system_category()));
}
[[maybe_unused]] inline Result<void> not_supported() noexcept {
  return std::unexpected(std::make_error_code(std::errc::not_supported));
}
} // namespace detail

/** @brief Several sockets may listen on the same port. Linux spreads the connections over them. Before `bind()`. */
[[nodiscard]] inline Result<void> set_reuseport(int fd) noexcept { return detail::set_option(fd, SOL_SOCKET, SO_REUSEPORT, 1); }

/** @brief `bind()` although connections of an earlier server on this port are still in TIME_WAIT. */
[[nodiscard]] inline Result<void> set_reuseaddr(int fd) noexcept { return detail::set_option(fd, SOL_SOCKET, SO_REUSEADDR, 1); }

/**
 * @brief Prefer this socket of a SO_REUSEPORT group for connections whose packets are handled on
 *        `cpu`. Of use if its thread is pinned to that CPU. (Linux)
 */
[[nodiscard]] inline Result<void> set_incoming_cpu([[maybe_unused]] int fd, [[maybe_unused]] int cpu) noexcept {
#ifdef __linux__
  return detail::set_option(fd, SOL_SOCKET, SO_INCOMING_CPU, cpu);
#else
  return detail::not_supported();
#endif
}

/**
 * @brief Choose the socket of a SO_REUSEPORT group by the number of the network card's receive
 *        queue instead of a hash of the addresses. (Linux)
 *
 * @param fd Any of the group. The sockets count in the order of their `listen()`.
 * @param group_size How many there are.
 */
[[nodiscard]] inline Result<void> set_reuseport_cbpf([[maybe_unused]] int fd, [[maybe_unused]] int group_size) noexcept {
#ifdef __linux__
  if (group_size <= 0) return std::unexpected(std::make_error_code(std::errc::invalid_argument));
  std::array<sock_filter, 3> code{{
      BPF_STMT(BPF_LD | BPF_W | BPF_ABS, static_cast<uint32_t>(SKF_AD_OFF + SKF_AD_QUEUE)),
      BPF_STMT(BPF_ALU | BPF_MOD | BPF_K, static_cast<uint32_t>(group_size)),
      BPF_STMT(BPF_RET | BPF_A, 0),
  }};
  const sock_fprog program{.len = static_cast<unsigned short>(code.size()), .filter = code.data()};
  return detail::set_option(fd, SOL_SOCKET, SO_ATTACH_REUSEPORT_CBPF, program);
#else
  return detail::not_supported();
#endif
}

/**
 * @brief Accept data in the first packet of a client that has connected before, which saves it a
 *        round trip. (Linux)
 *
 * Also needs `net.ipv4.tcp_fastopen` to have bit 2 set. Such data can arrive twice: only for
 * servers whose requests may be repeated.
 *
 * @param waiting Such connections that may wait for `accept()`.
 */
[[nodiscard]] inline Result<void> set_tcp_fastopen([[maybe_unused]] int fd, [[maybe_unused]] int waiting = 128) noexcept {
#ifdef __linux__
  return detail::set_option(fd, IPPROTO_TCP, TCP_FASTOPEN, waiting);
#else
  return detail::not_supported();
#endif
}

/** @brief Allow `zero_copy::send_zerocopy()`. (Linux) */
[[nodiscard]] inline Result<void> set_zerocopy([[maybe_unused]] int fd) noexcept {
#ifdef __linux__
  return detail::set_option(fd, SOL_SOCKET, SO_ZEROCOPY, 1);
#else
  return detail::not_supported();
#endif
}

} // namespace qbuem::io
