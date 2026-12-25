#pragma once

/**
 * @file qbuem/net/udp_socket.hpp
 * @brief UDP: single datagrams, batches of them, and multicast.
 * @defgroup qbuem_udp UDP
 * @ingroup qbuem_net
 *
 * @code
 * auto socket = UdpSocket::bind(*SocketAddr::from_ipv4("0.0.0.0", 9000));
 * if (!socket) return socket.error();
 *
 * std::array<std::byte, 1500> buf;
 * auto r = co_await socket->recv_from(buf);           // Result<UdpReceived>
 * if (r) co_await socket->send_to(std::span(buf).first(r->size), r->from);
 *
 * // Many at a time: one system call for up to 64 datagrams (Linux)
 * auto in = std::make_unique<UdpRecvBatch<64>>();     // 100 KB: not for the stack
 * while (co_await socket->recv_batch(*in))
 *   for (size_t i = 0; i < in->size(); ++i) handle((*in)[i], in->from(i));
 * @endcode
 *
 * Datagrams get lost, arrive twice and in any order; see rudp_socket.hpp if that matters.
 * To stop waiting use `with_timeout()` or `with_stop()`.
 * @{
 */

#include <qbuem/common.hpp>
#include <qbuem/core/awaiters.hpp>
#include <qbuem/core/reactor.hpp>
#include <qbuem/core/task.hpp>
#include <qbuem/net/socket_addr.hpp>
#include <qbuem/net/socket_compat.hpp>

#include <arpa/inet.h>
#include <array>
#include <cerrno>
#include <cstddef>
#include <cstring>
#include <net/if.h>
#include <netinet/in.h>
#include <span>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <unistd.h>
#include <utility>

namespace qbuem {

/** @brief How to open a `UdpSocket`. */
struct UdpOptions {
  bool reuse_port = false;  ///< Several sockets share the port. Linux spreads the senders over them.
  int receive_buffer = 0;   ///< Bytes for datagrams that wait to be read, 0: as the system has it. Linux caps it (net.core.rmem_max).
  int send_buffer = 0; ///< Bytes for datagrams that wait to be sent, 0: as the system has it.
};

/** @brief What `UdpSocket::recv_from()` got. */
struct UdpReceived {
  size_t size = 0;        ///< Bytes in the buffer.
  SocketAddr from; ///< Who has sent it.
  bool truncated = false; ///< The datagram was longer than the buffer. The rest is lost.
};

/** @brief Room for `N` datagrams of up to `Size` bytes. Can be used again and again. */
template <size_t N = 64, size_t Size = 1500>
class UdpRecvBatch {
public:
  /// Datagrams that it has room for.
  static constexpr size_t kCapacity = N;
  /// Bytes for each. What is longer is cut off.
  static constexpr size_t kDatagramSize = Size;

  UdpRecvBatch() noexcept {} // NOLINT: the buffers are not cleared
  UdpRecvBatch(const UdpRecvBatch &) = delete;
  UdpRecvBatch &operator=(const UdpRecvBatch &) = delete;

  /// How many have arrived.
  [[nodiscard]] size_t size() const noexcept { return size_; }
  /// Has none arrived?
  [[nodiscard]] bool empty() const noexcept { return size_ == 0; }
  /// The bytes of one.
  [[nodiscard]] std::span<const std::byte> operator[](size_t i) const noexcept { return {data_[i].data(), length_[i]}; }
  /// Who has sent it.
  [[nodiscard]] SocketAddr from(size_t i) const noexcept { return SocketAddr::from_sockaddr(from_[i]); }
  /// Was it longer than there was room?
  [[nodiscard]] bool truncated(size_t i) const noexcept { return truncated_[i]; }

private:
  friend class UdpSocket;
  size_t size_ = 0;
  std::array<uint32_t, N> length_;
  std::array<bool, N> truncated_;
  std::array<sockaddr_storage, N> from_;
  alignas(64) std::array<std::array<std::byte, Size>, N> data_;
};

/** @brief Up to `N` datagrams to send. It refers to their bytes and does not copy them. */
template <size_t N = 64>
class UdpSendBatch {
public:
  /// Datagrams that it has room for.
  static constexpr size_t kCapacity = N;

  /** @returns false if it is full, or `to` is no internet address. */
  bool add(std::span<const std::byte> bytes, const SocketAddr &to) noexcept {
    if (size_ == N || to.family() == SocketAddr::Family::Unix || !to.to_sockaddr(to_[size_], to_size_[size_])) return false;
    bytes_[size_++] = {const_cast<std::byte *>(bytes.data()), bytes.size()}; // NOLINT(cppcoreguidelines-pro-type-const-cast)
    return true;
  }
  /// How many there are.
  [[nodiscard]] size_t size() const noexcept { return size_; }
  /// Is there none?
  [[nodiscard]] bool empty() const noexcept { return size_ == 0; }
  /// Remove all.
  void clear() noexcept { size_ = 0; }

private:
  friend class UdpSocket;
  size_t size_ = 0;
  std::array<iovec, N> bytes_;
  std::array<sockaddr_storage, N> to_;
  std::array<socklen_t, N> to_size_;
};

namespace detail {

struct UdpSendOp {
  std::span<const std::byte> bytes;
  sockaddr_storage to;
  socklen_t to_size; ///< 0: `to` was no internet address.
  ssize_t operator()(int fd) const noexcept {
    if (to_size == 0) {
      errno = EAFNOSUPPORT;
      return -1;
    }
    return ::sendto(fd, bytes.data(), bytes.size(), MSG_DONTWAIT | kNoSignal, reinterpret_cast<const sockaddr *>(&to), to_size);
  }
  static size_t value(ssize_t n) noexcept { return static_cast<size_t>(n); }
};

struct UdpRecvOp {
  std::span<std::byte> buffer;
  sockaddr_storage from;
  bool truncated;
  ssize_t operator()(int fd) noexcept {
    iovec v{buffer.data(), buffer.size()};
    msghdr m{};
    m.msg_name = &from;
    m.msg_namelen = sizeof(from);
    m.msg_iov = &v;
    m.msg_iovlen = 1;
    const ssize_t n = ::recvmsg(fd, &m, MSG_DONTWAIT);
    truncated = (m.msg_flags & MSG_TRUNC) != 0;
    return n;
  }
  [[nodiscard]] UdpReceived value(ssize_t n) const noexcept {
    return {.size = static_cast<size_t>(n), .from = SocketAddr::from_sockaddr(from), .truncated = truncated};
  }
};

inline std::error_code last_error() noexcept { return {errno, std::system_category()}; }

} // namespace detail

/** @brief A UDP socket. Closed when it is destroyed. */
class UdpSocket {
public:
  UdpSocket() noexcept = default;
  /// Takes over a non-blocking socket.
  explicit UdpSocket(int fd) noexcept : fd_(fd) {}
  ~UdpSocket() {
    if (fd_ >= 0) ::close(fd_);
  }
  UdpSocket(const UdpSocket &) = delete;
  UdpSocket &operator=(const UdpSocket &) = delete;
  UdpSocket(UdpSocket &&other) noexcept : fd_(std::exchange(other.fd_, -1)) {}
  UdpSocket &operator=(UdpSocket &&other) noexcept {
    if (this != &other) {
      if (fd_ >= 0) ::close(fd_);
      fd_ = std::exchange(other.fd_, -1);
    }
    return *this;
  }

  /** @param addr IPv4 or IPv6. Port 0 lets the system choose, see `local_address()`. */
  [[nodiscard]] static Result<UdpSocket> bind(const SocketAddr &addr, const UdpOptions &options) noexcept {
    auto s = open(addr, options);
    if (!s) return s;
    sockaddr_storage a{};
    socklen_t size = 0;
    if (auto r = addr.to_sockaddr(a, size); !r) return std::unexpected(r.error());
    if (::bind(s->fd_, reinterpret_cast<const sockaddr *>(&a), size) != 0) return std::unexpected(detail::last_error());
    return s;
  }
  /// The same with the usual options.
  [[nodiscard]] static Result<UdpSocket> bind(const SocketAddr &addr) noexcept { return bind(addr, UdpOptions{}); }

  // ── One datagram ─────────────────────────────────────────────────────────

  /** @brief Send a datagram. `bytes` must stay until then. @returns `Result<size_t>` */
  auto send_to(std::span<const std::byte> bytes, const SocketAddr &to) noexcept {
    detail::UdpSendOp op{.bytes = bytes, .to = {}, .to_size = 0};
    if (to.family() != SocketAddr::Family::Unix) (void)to.to_sockaddr(op.to, op.to_size);
    return detail::SocketCall<EventType::Write, detail::UdpSendOp>(fd_, op);
  }

  /** @brief Wait for a datagram. @returns `Result<UdpReceived>` */
  auto recv_from(std::span<std::byte> buffer) noexcept {
    return detail::SocketCall<EventType::Read, detail::UdpRecvOp>(fd_, {.buffer = buffer, .from = {}, .truncated = false});
  }

  // ── Many datagrams ───────────────────────────────────────────────────────

  /**
   * @brief Wait for a datagram and take all that are there, as many as `batch` has room for.
   * @returns `Result<size_t>`: how many. Not 0.
   */
  template <size_t N, size_t Size>
  auto recv_batch(UdpRecvBatch<N, Size> &batch) noexcept {
    return detail::SocketCall<EventType::Read, RecvMany<N, Size>>(fd_, RecvMany<N, Size>{&batch});
  }

  /**
   * @brief Send all datagrams of `batch`, waiting where necessary.
   *
   * On an error the ones before it were sent; how many is not known.
   */
  template <size_t N>
  auto send_batch(const UdpSendBatch<N> &batch) noexcept {
    return detail::SocketCall<EventType::Write, SendMany<N>>(fd_, SendMany<N>{&batch, 0});
  }

  // ── Multicast ────────────────────────────────────────────────────────────

  /**
   * @brief Receive what is sent to a multicast group.
   * @param interface Name ("eth0"). Empty: the system chooses by its routes.
   */
  [[nodiscard]] Result<void> join(const SocketAddr &group, std::string_view interface = {}) const noexcept {
    return membership(group, interface, IP_ADD_MEMBERSHIP, IPV6_JOIN_GROUP);
  }
  /// The opposite of join().
  [[nodiscard]] Result<void> leave(const SocketAddr &group, std::string_view interface = {}) const noexcept {
    return membership(group, interface, IP_DROP_MEMBERSHIP, IPV6_LEAVE_GROUP);
  }

  /** @brief The interface for what this socket sends to multicast groups. */
  [[nodiscard]] Result<void> set_multicast_interface(std::string_view interface) const noexcept {
    const auto index = index_of(interface);
    if (!index) return std::unexpected(index.error());
    if (is_ipv6()) return set(IPPROTO_IPV6, IPV6_MULTICAST_IF, *index);
    ip_mreqn m{};
    m.imr_ifindex = static_cast<int>(*index);
    return set(IPPROTO_IP, IP_MULTICAST_IF, m);
  }
  /** @brief How many routers a multicast datagram may pass, 0 to 255. By default it stays in the local network (1). */
  [[nodiscard]] Result<void> set_multicast_hops(int hops) const noexcept {
    if (hops < 0 || hops > 255) return std::unexpected(std::make_error_code(std::errc::invalid_argument));
    if (is_ipv6()) return set(IPPROTO_IPV6, IPV6_MULTICAST_HOPS, hops);
    return set(IPPROTO_IP, IP_MULTICAST_TTL, static_cast<unsigned char>(hops));
  }
  /** @brief Whether members of the group on this machine get what this socket sends. By default yes. */
  [[nodiscard]] Result<void> set_multicast_loopback(bool on) const noexcept {
    if (is_ipv6()) return set(IPPROTO_IPV6, IPV6_MULTICAST_LOOP, static_cast<unsigned>(on));
    return set(IPPROTO_IP, IP_MULTICAST_LOOP, static_cast<unsigned char>(on));
  }

  /**
   * @brief A socket that receives what is sent to `group` and its port, along with other sockets
   *        on this machine that do the same.
   */
  [[nodiscard]] static Result<UdpSocket> multicast_receiver(const SocketAddr &group, std::string_view interface = {},
                                                            UdpOptions options = {}) noexcept {
    options.reuse_port = true;
    auto s = open(group, options);
    if (!s) return s;
    const int on = 1;
    (void)::setsockopt(s->fd_, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
    const bool v6 = group.family() == SocketAddr::Family::IPv6;
#ifdef __linux__ // else it also gets what is sent to groups that others on this machine have joined
    const int off = 0;
    (void)(v6 ? ::setsockopt(s->fd_, IPPROTO_IPV6, 29 /* IPV6_MULTICAST_ALL */, &off, sizeof(off))
              : ::setsockopt(s->fd_, IPPROTO_IP, IP_MULTICAST_ALL, &off, sizeof(off)));
#endif
    const auto any = v6 ? SocketAddr::from_ipv6("::", group.port()) : SocketAddr::from_ipv4("0.0.0.0", group.port());
    sockaddr_storage a{};
    socklen_t size = 0;
    if (auto r = any->to_sockaddr(a, size); !r) return std::unexpected(r.error());
    if (::bind(s->fd_, reinterpret_cast<const sockaddr *>(&a), size) != 0) return std::unexpected(detail::last_error());
    if (auto r = s->join(group, interface); !r) return std::unexpected(r.error());
    return s;
  }

  // ─────────────────────────────────────────────────────────────────────────

  /// Where it is bound to: with port 0 this tells the port.
  [[nodiscard]] Result<SocketAddr> local_address() const noexcept {
    sockaddr_storage a{};
    socklen_t size = sizeof(a);
    if (::getsockname(fd_, reinterpret_cast<sockaddr *>(&a), &size) != 0) return std::unexpected(detail::last_error());
    return SocketAddr::from_sockaddr(a);
  }
  /** @brief -1 if there is none. */
  [[nodiscard]] int fd() const noexcept { return fd_; }

private:
  static Result<UdpSocket> open(const SocketAddr &addr, const UdpOptions &o) noexcept {
    if (addr.family() == SocketAddr::Family::Unix)
      return std::unexpected(std::make_error_code(std::errc::address_family_not_supported));
    UdpSocket s(net::make_socket(addr.family() == SocketAddr::Family::IPv6 ? AF_INET6 : AF_INET, SOCK_DGRAM, 0));
    if (s.fd_ < 0) return std::unexpected(detail::last_error());
    if (o.reuse_port)
      if (auto r = s.set(SOL_SOCKET, SO_REUSEPORT, 1); !r) return std::unexpected(r.error());
    if (o.receive_buffer > 0) (void)s.set(SOL_SOCKET, SO_RCVBUF, o.receive_buffer);
    if (o.send_buffer > 0) (void)s.set(SOL_SOCKET, SO_SNDBUF, o.send_buffer);
    return s;
  }
  template <typename T>
  [[nodiscard]] Result<void> set(int level, int name, const T &value) const noexcept {
    if (::setsockopt(fd_, level, name, &value, sizeof(value)) != 0) return std::unexpected(detail::last_error());
    return {};
  }
  [[nodiscard]] bool is_ipv6() const noexcept {
    sockaddr_storage a{};
    socklen_t size = sizeof(a);
    return ::getsockname(fd_, reinterpret_cast<sockaddr *>(&a), &size) == 0 && a.ss_family == AF_INET6;
  }
  static Result<unsigned> index_of(std::string_view interface) noexcept {
    if (interface.empty()) return 0U;
    std::array<char, IF_NAMESIZE> name{};
    if (interface.size() >= name.size()) return std::unexpected(std::make_error_code(std::errc::no_such_device));
    std::memcpy(name.data(), interface.data(), interface.size());
    const unsigned index = ::if_nametoindex(name.data());
    if (index == 0) return std::unexpected(std::make_error_code(std::errc::no_such_device));
    return index;
  }
  [[nodiscard]] Result<void> membership(const SocketAddr &group, std::string_view interface, int v4, int v6) const noexcept {
    const auto index = index_of(interface);
    if (!index) return std::unexpected(index.error());
    sockaddr_storage a{};
    socklen_t size = 0;
    if (auto r = group.to_sockaddr(a, size); !r) return r;
    if (group.family() == SocketAddr::Family::IPv6) {
      ipv6_mreq m{};
      m.ipv6mr_multiaddr = reinterpret_cast<const sockaddr_in6 &>(a).sin6_addr;
      m.ipv6mr_interface = *index != 0 ? *index : group.scope_id_;
      return set(IPPROTO_IPV6, v6, m);
    }
    if (group.family() != SocketAddr::Family::IPv4)
      return std::unexpected(std::make_error_code(std::errc::address_family_not_supported));
    ip_mreqn m{};
    m.imr_multiaddr = reinterpret_cast<const sockaddr_in &>(a).sin_addr;
    m.imr_ifindex = static_cast<int>(*index);
    return set(IPPROTO_IP, v4, m);
  }

  template <size_t N, size_t Size>
  struct RecvMany {
    UdpRecvBatch<N, Size> *batch;

    ssize_t operator()(int fd) noexcept {
      auto &b = *batch;
      b.size_ = 0;
#ifdef __linux__
      std::array<iovec, N> v; // NOLINT(cppcoreguidelines-pro-type-member-init)
      std::array<mmsghdr, N> m; // NOLINT(cppcoreguidelines-pro-type-member-init)
      for (size_t i = 0; i < N; ++i) {
        v[i] = {b.data_[i].data(), Size};
        m[i] = {};
        prepare(m[i].msg_hdr, v[i], b.from_[i]);
      }
      const int n = ::recvmmsg(fd, m.data(), static_cast<unsigned>(N), MSG_DONTWAIT, nullptr);
      for (int i = 0; i < n; ++i) took(m[static_cast<size_t>(i)].msg_hdr, m[static_cast<size_t>(i)].msg_len);
      return n;
#else // one after the other
      while (b.size_ < N) {
        iovec v{b.data_[b.size_].data(), Size};
        msghdr m{};
        prepare(m, v, b.from_[b.size_]);
        const ssize_t n = ::recvmsg(fd, &m, MSG_DONTWAIT);
        if (n < 0) return b.size_ == 0 ? -1 : static_cast<ssize_t>(b.size_);
        took(m, static_cast<size_t>(n));
      }
      return static_cast<ssize_t>(N);
#endif
    }
    static size_t value(ssize_t n) noexcept { return static_cast<size_t>(n); }

  private:
    static void prepare(msghdr &m, iovec &v, sockaddr_storage &from) noexcept {
      m.msg_iov = &v;
      m.msg_iovlen = 1;
      m.msg_name = &from;
      m.msg_namelen = sizeof(from);
    }
    void took(const msghdr &m, size_t n) noexcept {
      batch->length_[batch->size_] = static_cast<uint32_t>(n);
      batch->truncated_[batch->size_] = (m.msg_flags & MSG_TRUNC) != 0;
      ++batch->size_;
    }
  };

  template <size_t N>
  struct SendMany {
    const UdpSendBatch<N> *batch;
    size_t sent;

    ssize_t operator()(int fd) noexcept {
      const auto &b = *batch;
      while (sent < b.size_) {
#ifdef __linux__
        std::array<mmsghdr, N> m; // NOLINT(cppcoreguidelines-pro-type-member-init)
        const size_t left = b.size_ - sent;
        for (size_t i = 0; i < left; ++i) {
          m[i] = {};
          prepare(m[i].msg_hdr, sent + i);
        }
        const int n = ::sendmmsg(fd, m.data(), static_cast<unsigned>(left), MSG_DONTWAIT | detail::kNoSignal);
        if (n < 0) return -1;
        sent += static_cast<size_t>(n);
#else
        msghdr m{};
        prepare(m, sent);
        if (::sendmsg(fd, &m, MSG_DONTWAIT) < 0) return -1;
        ++sent;
#endif
      }
      return static_cast<ssize_t>(sent);
    }
    static size_t value(ssize_t n) noexcept { return static_cast<size_t>(n); }

  private:
    void prepare(msghdr &m, size_t i) const noexcept { // sending does not change what it points to
      m.msg_iov = const_cast<iovec *>(&batch->bytes_[i]);                // NOLINT(cppcoreguidelines-pro-type-const-cast)
      m.msg_iovlen = 1;
      m.msg_name = const_cast<sockaddr_storage *>(&batch->to_[i]);       // NOLINT(cppcoreguidelines-pro-type-const-cast)
      m.msg_namelen = batch->to_size_[i];
    }
  };

  int fd_ = -1;
};

} // namespace qbuem

/** @} */
