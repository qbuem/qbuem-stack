#pragma once

/**
 * @file qbuem/net/unix_socket.hpp
 * @brief Unix domain sockets: streams between processes of one machine, which can also carry fds.
 * @defgroup qbuem_unix Unix domain sockets
 * @ingroup qbuem_net
 *
 * @code
 * auto listener = UnixSocket::bind("/run/app.sock");      // or "@app": no file, Linux only
 * while (auto client = co_await listener->accept()) {
 *   if (client->peer()->uid != ::getuid()) continue;      // the kernel vouches for it
 *   ...
 * }
 *
 * auto socket = co_await UnixSocket::connect("/run/app.sock");
 * co_await socket->write(bytes);
 * co_await socket->send_fds(std::span(&file, 1), bytes);  // the other process gets a copy of the fd
 * @endcode
 * @{
 */

#include <qbuem/common.hpp>
#include <qbuem/core/awaiters.hpp>
#include <qbuem/core/reactor.hpp>
#include <qbuem/core/task.hpp>
#include <qbuem/net/socket_compat.hpp>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstddef>
#include <cstring>
#include <fcntl.h>
#include <span>
#include <string_view>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#include <utility>

#ifdef __APPLE__
#include <sys/ucred.h>
#endif

namespace qbuem {

/** @brief The process at the other end, as it was when it connected. */
struct UnixPeer {
  /// Its user.
  uid_t uid;
  /// Its group.
  gid_t gid;
  /// The process.
  pid_t pid;
};

/** @brief A connection, or what listens for them. Closed when it is destroyed. */
class UnixSocket {
public:
  /** @brief The most fds in one call. */
  static constexpr size_t kMaxFds = 253;

  UnixSocket() noexcept = default;
  /// Takes over a non-blocking stream socket.
  explicit UnixSocket(int fd) noexcept : fd_(fd) {}
  ~UnixSocket() { close(); }
  UnixSocket(const UnixSocket &) = delete;
  UnixSocket &operator=(const UnixSocket &) = delete;
  UnixSocket(UnixSocket &&other) noexcept : fd_(std::exchange(other.fd_, -1)), listens_(other.listens_), state_(other.state_) {}
  UnixSocket &operator=(UnixSocket &&other) noexcept {
    if (this != &other) {
      close();
      fd_ = std::exchange(other.fd_, -1);
      listens_ = other.listens_;
      state_ = other.state_;
    }
    return *this;
  }

  /**
   * @brief Listen.
   *
   * The file is left behind when the socket is closed. If there is one that nobody listens to any
   * more, it is replaced; if somebody does, or it is no socket, the error is `address_in_use`.
   *
   * @param path At most 103 bytes on macOS and 107 on Linux, else `filename_too_long`. With '@'
   *        in front it is a name that needs no file (Linux).
   */
  [[nodiscard]] static Result<UnixSocket> bind(std::string_view path) noexcept {
    const auto a = Address::of(path);
    if (!a) return std::unexpected(a.error());
    UnixSocket s(net::make_socket(AF_UNIX, SOCK_STREAM, 0));
    if (s.fd_ < 0) return std::unexpected(last_error());
    if (::bind(s.fd_, a->get(), a->size) != 0) {
      if (errno != EADDRINUSE || !a->is_abandoned()) return std::unexpected(last_error(EADDRINUSE));
      if (::unlink(a->name.sun_path) != 0 || ::bind(s.fd_, a->get(), a->size) != 0) return std::unexpected(last_error());
    }
    if (::listen(s.fd_, SOMAXCONN) != 0) return std::unexpected(last_error());
    s.listens_ = true;
    return s;
  }

  /** @brief Connect to who listens at `path`. If too many are waiting there it waits, too. */
  [[nodiscard]] static Task<Result<UnixSocket>> connect(std::string_view path) {
    const auto a = Address::of(path);
    if (!a) co_return std::unexpected(a.error());
    UnixSocket s(net::make_socket(AF_UNIX, SOCK_STREAM, 0));
    if (s.fd_ < 0) co_return std::unexpected(last_error());
    while (::connect(s.fd_, a->get(), a->size) != 0) {
      if (errno == EINTR) continue;
      if (errno == EAGAIN && Reactor::current() != nullptr) { // Linux: nothing tells when there is room
        co_await sleep(1);
        continue;
      }
      if (errno != EINPROGRESS) co_return std::unexpected(last_error());
      if (const int e = (co_await async_connected(s.fd_)).error; e != 0)
        co_return std::unexpected(std::error_code(e, std::system_category()));
      break;
    }
    co_return s;
  }

  /** @brief The next connection, as `Result<UnixSocket>`. */
  auto accept() noexcept {
    return detail::MappedIo(async_accept(fd_), [](const auto &io) -> Result<UnixSocket> {
      const IoResult r = io.await_resume();
      if (r.error != 0) return std::unexpected(detail::error_of_io(r.error));
      return UnixSocket(static_cast<int>(r.value));
    });
  }

  /** @brief Up to `buf.size()` bytes, as `Result<size_t>`. 0: the other side has closed. */
  StreamRead read(std::span<std::byte> buf) noexcept { return {fd_, {buf.data(), buf.size()}, buf.size(), state_}; }
  /** @brief Write some of `buf`, `Result<size_t>` tells how much. */
  StreamWrite write(std::span<const std::byte> buf) noexcept { return {fd_, {buf.data(), buf.size()}, buf.size(), state_}; }

  // ── File descriptors ─────────────────────────────────────────────────────

  /**
   * @brief Send copies of `fds` along with the first byte of `bytes`.
   * @param bytes Not empty.
   * @returns `Result<size_t>`: how many of the bytes were sent. Write the rest with `write()`.
   */
  auto send_fds(std::span<const int> fds, std::span<const std::byte> bytes) const noexcept {
    return detail::SocketCall<EventType::Write, SendFds>(fd_, {fds, bytes});
  }

  /** @brief What `recv_fds()` got. The fds belong to the caller, who has to close them. */
  struct Received {
    size_t bytes = 0; ///< 0: the other side has closed.
    size_t fds = 0; ///< How many have come.
  };

  /**
   * @brief Receive bytes, and the fds that came with them.
   *
   * Those `fds` has no room for are closed. The fds are lost if the bytes they came with are read
   * with `read()`.
   */
  [[nodiscard]] Task<Result<Received>> recv_fds(std::span<int> fds, std::span<std::byte> bytes) {
    size_t n = 0;
    std::error_code lost;
    const IoResult r = co_await async_try<EventType::Read>(fd_, [&](int fd) { return receive(fd, fds, bytes, n, lost); });
    if (r.error != 0) co_return std::unexpected(std::error_code(r.error, std::system_category()));
    state_ = {}; // of read(): this was not one
    if (lost) co_return std::unexpected(lost);
    co_return Received{.bytes = static_cast<size_t>(r.value), .fds = n};
  }

  /** @brief Who is at the other end. */
  [[nodiscard]] Result<UnixPeer> peer() const noexcept {
#ifdef __linux__
    ucred c{};
    socklen_t size = sizeof(c);
    if (::getsockopt(fd_, SOL_SOCKET, SO_PEERCRED, &c, &size) != 0) return std::unexpected(last_error());
    if (c.pid == 0 && c.uid == static_cast<uid_t>(-1)) return std::unexpected(std::make_error_code(std::errc::not_connected));
    return UnixPeer{.uid = c.uid, .gid = c.gid, .pid = c.pid};
#else
    xucred c{};
    socklen_t size = sizeof(c);
    if (::getsockopt(fd_, SOL_LOCAL, LOCAL_PEERCRED, &c, &size) != 0) return std::unexpected(last_error());
    pid_t pid = -1;
    size = sizeof(pid);
    if (::getsockopt(fd_, SOL_LOCAL, LOCAL_PEERPID, &pid, &size) != 0) return std::unexpected(last_error());
    return UnixPeer{.uid = c.cr_uid, .gid = c.cr_gid, .pid = pid};
#endif
  }

  /** @brief -1 if there is none. */
  [[nodiscard]] int fd() const noexcept { return fd_; }

  /** @brief Give the descriptor away: the caller closes it. */
  [[nodiscard]] int release() noexcept { return std::exchange(fd_, -1); }

private:
  void close() noexcept {
    if (fd_ < 0) return;
    if (listens_) net::close_listener(fd_);
    else ::close(fd_);
  }

  static std::error_code last_error(int instead_of_ok = EIO) noexcept {
    return {errno != 0 ? errno : instead_of_ok, std::system_category()};
  }

  struct Address {
    sockaddr_un name{};
    socklen_t size = 0;

    static Result<Address> of(std::string_view path) noexcept {
      Address a;
      a.name.sun_family = AF_UNIX;
      if (path.empty()) return std::unexpected(std::make_error_code(std::errc::invalid_argument));
      if (path.size() >= sizeof(a.name.sun_path)) return std::unexpected(std::make_error_code(std::errc::filename_too_long));
      std::memcpy(a.name.sun_path, path.data(), path.size());
      a.size = static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + path.size() + 1);
      if (path[0] == '@') {
#ifdef __linux__
        a.name.sun_path[0] = '\0';
        --a.size; // here the size counts, and no end
#else
        return std::unexpected(std::make_error_code(std::errc::not_supported));
#endif
      }
      return a;
    }
    [[nodiscard]] const sockaddr *get() const noexcept { return reinterpret_cast<const sockaddr *>(&name); }
    /// Whether there is a socket that nobody listens to. Leaves EADDRINUSE in errno if not.
    [[nodiscard]] bool is_abandoned() const noexcept {
      struct stat st{};
      bool is = false;
      if (name.sun_path[0] != '\0' && ::lstat(name.sun_path, &st) == 0 && S_ISSOCK(st.st_mode)) {
        const int fd = net::make_socket(AF_UNIX, SOCK_STREAM, 0);
        is = fd >= 0 && ::connect(fd, get(), size) != 0 && errno == ECONNREFUSED;
        if (fd >= 0) ::close(fd);
      }
      errno = EADDRINUSE;
      return is;
    }
  };

  union Control {
    cmsghdr align;
    std::array<char, CMSG_SPACE(kMaxFds * sizeof(int))> bytes;
  };

  struct SendFds {
    std::span<const int> fds;
    std::span<const std::byte> bytes;
    ssize_t operator()(int fd) const noexcept {
      if (fds.empty() || fds.size() > kMaxFds || bytes.empty()) {
        errno = EINVAL;
        return -1;
      }
      iovec v{const_cast<std::byte *>(bytes.data()), bytes.size()}; // NOLINT(cppcoreguidelines-pro-type-const-cast)
      Control control; // NOLINT(cppcoreguidelines-pro-type-member-init)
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
      return ::sendmsg(fd, &m, MSG_DONTWAIT | detail::kNoSignal);
    }
    static size_t value(ssize_t n) noexcept { return static_cast<size_t>(n); }
  };

  static ssize_t receive(int fd, std::span<int> fds, std::span<std::byte> bytes, size_t &n, std::error_code &lost) noexcept {
    if (bytes.empty()) {
      errno = EINVAL;
      return -1;
    }
    iovec v{bytes.data(), bytes.size()};
    Control control; // NOLINT(cppcoreguidelines-pro-type-member-init)
    msghdr m{};
    m.msg_iov = &v;
    m.msg_iovlen = 1;
    m.msg_control = &control;
    m.msg_controllen = sizeof(control);
    int flags = MSG_DONTWAIT;
#ifdef MSG_CMSG_CLOEXEC
    flags |= MSG_CMSG_CLOEXEC;
#endif
    const ssize_t got = ::recvmsg(fd, &m, flags);
    if (got < 0) return got;
    for (cmsghdr *c = CMSG_FIRSTHDR(&m); c != nullptr; c = CMSG_NXTHDR(&m, c)) {
      if (c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_RIGHTS) continue;
      const size_t count = (c->cmsg_len - CMSG_LEN(0)) / sizeof(int);
      for (size_t i = 0; i < count; ++i) {
        int one = -1;
        std::memcpy(&one, CMSG_DATA(c) + i * sizeof(int), sizeof(int));
        if (n == fds.size()) {
          ::close(one);
          continue;
        }
#ifndef MSG_CMSG_CLOEXEC
        ::fcntl(one, F_SETFD, FD_CLOEXEC);
#endif
        fds[n++] = one;
      }
    }
    if ((m.msg_flags & MSG_CTRUNC) != 0) { // some did not get here: this process may have too many open
      for (; n > 0; --n) ::close(fds[n - 1]);
      lost = std::make_error_code(std::errc::too_many_files_open);
    }
    return got;
  }

  int fd_ = -1;
  bool listens_ = false;
  StreamState state_;
};

} // namespace qbuem

/** @} */
