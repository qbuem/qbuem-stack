#pragma once

/**
 * @file qbuem/core/awaiters.hpp
 * @brief C++20 coroutine Awaiter set for asynchronous I/O and timers
 * @defgroup qbuem_awaiters Coroutine Awaiters
 * @ingroup qbuem_core
 *
 * Provides AsyncRead, AsyncWrite, AsyncSleep, and AsyncAccept structs.
 * Each registers an event with the Reactor, suspends the coroutine, then
 * resumes it on completion. All are non-blocking and access the current
 * thread's Reactor via `Reactor::current()`.
 * @{
 */

#include <qbuem/core/reactor.hpp>
#include <qbuem/core/task.hpp>
#include <qbuem/net/socket_compat.hpp>

#include <cerrno>
#include <coroutine>
#include <cstdint>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#include <utility>

namespace qbuem {

namespace detail {

inline constexpr int kMaxImmediateIo = 128;

#ifdef MSG_NOSIGNAL
inline constexpr int kNoSignal = MSG_NOSIGNAL;
#else
inline constexpr int kNoSignal = 0; // macOS: a socket option, see net::make_socket()
#endif

inline bool would_block(int e) noexcept {
#if EAGAIN != EWOULDBLOCK
  if (e == EWOULDBLOCK) return true;
#endif
  return e == EAGAIN;
}

} // namespace detail

namespace detail {

// Run `io.attempt()` whenever the fd is ready, until it returns true; then resume. An error is
// returned if the reactor does not take the fd.
template <EventType Type, typename Io>
int wait_for(Reactor *reactor, int fd, Io *io, std::coroutine_handle<> handle) {
  const auto r = reactor->register_event(fd, Type, [io, handle, reactor](int ready) {
    if (!io->attempt()) return;
    reactor->unregister_event(ready, Type);
    handle.resume(); // last: it may destroy the awaiter
  });
  return r ? 0 : r.error().value();
}

} // namespace detail

/** @brief What a system call returned, and `errno` if that was -1. */
struct IoResult {
  ssize_t value;
  int error;
};

/** @brief Whether `AsyncIo` makes the call before it waits. */
enum class IoStart : uint8_t {
  Try, ///< Yes. The call must not block, whatever the mode of the fd.
  Wait ///< Only when the fd is reported ready. Also works with an fd that is in blocking mode.
};

/**
 * @brief Awaiter that repeats a system call until it does not fail with EAGAIN.
 *
 * All awaiters of the library for an fd are made of it. Errors, also those of the registration,
 * reach the caller. A reactor may report an fd that turns out not to be ready; that is not an
 * error, and the wait goes on.
 *
 * A coroutine whose I/O never has to wait goes through the loop after 128 calls, so that it
 * cannot keep the other connections of its thread from running.
 *
 * Without a reactor on the calling thread the call is made once and its result returned.
 *
 * @tparam Op `ssize_t(int fd)`, a system call: -1 and `errno` on failure.
 */
template <EventType Type, IoStart Start, typename Op>
class [[nodiscard]] AsyncIo {
public:
  AsyncIo(int fd, Op op) noexcept : fd_(fd), op_(std::move(op)) {}

  bool await_ready() {
    if constexpr (Start == IoStart::Wait) return false;
    if (detail::t_immediate_io >= detail::kMaxImmediateIo) {
      yield_ = true;
      return false;
    }
    ++detail::t_immediate_io;
    return attempt();
  }

  bool await_suspend(std::coroutine_handle<> handle) {
    Reactor *reactor = Reactor::current();
    if (reactor == nullptr) {
      if (Start == IoStart::Wait || yield_) attempt();
      return false;
    }
    if (yield_) {
      reactor->post([this, handle, reactor] {
        if (attempt() || !wait(reactor, handle)) handle.resume();
      });
      return true;
    }
    return wait(reactor, handle);
  }

  IoResult await_resume() const noexcept { return result_; }

  /// Make the call. True if it is over, one way or the other.
  bool attempt() {
    do {
      result_.value = op_(fd_);
      result_.error = result_.value < 0 ? errno : 0;
    } while (result_.error == EINTR);
    return !detail::would_block(result_.error);
  }

private:
  bool wait(Reactor *reactor, std::coroutine_handle<> handle) {
    const int error = detail::wait_for<Type>(reactor, fd_, this, handle);
    if (error != 0) result_ = {.value = -1, .error = error};
    return error == 0;
  }

  int fd_;
  bool yield_ = false;
  Op op_;
  IoResult result_{.value = -1, .error = EAGAIN};
};

/** @brief Wait until the fd is ready, then call `op`: see `AsyncIo`. */
template <EventType Type, typename Op>
auto async_when_ready(int fd, Op op) noexcept {
  return AsyncIo<Type, IoStart::Wait, Op>(fd, std::move(op));
}

/** @brief Call `op`, and wait only if it fails with EAGAIN: see `AsyncIo`. */
template <EventType Type, typename Op>
auto async_try(int fd, Op op) noexcept {
  return AsyncIo<Type, IoStart::Try, Op>(fd, std::move(op));
}

/** @brief Wait until a socket's `connect()` is over. Returns its error in `IoResult::error`. */
inline auto async_connected(int fd) noexcept {
  return async_when_ready<EventType::Write>(fd, [](int f) -> ssize_t {
    int e = 0;
    socklen_t len = sizeof(e);
    if (::getsockopt(f, SOL_SOCKET, SO_ERROR, &e, &len) != 0) return -1;
    errno = e;
    return e == 0 ? 0 : -1;
  });
}

/** @brief Accept a connection as a non-blocking, close-on-exec fd in `IoResult::value`. */
inline auto async_accept(int fd) noexcept {
  return async_when_ready<EventType::Read>(fd, [](int f) -> ssize_t {
    int client = -1;
    do { // ECONNABORTED: this client has given up, the next one may be waiting
#ifdef __linux__
      client = ::accept4(f, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
#else
      client = ::accept(f, nullptr, nullptr);
#endif
    } while (client < 0 && errno == ECONNABORTED);
#ifndef __linux__
    if (client >= 0) {
      ::fcntl(client, F_SETFL, ::fcntl(client, F_GETFL, 0) | O_NONBLOCK);
      ::fcntl(client, F_SETFD, FD_CLOEXEC);
      net::no_sigpipe(client);
    }
#endif
    return client;
  });
}

/** @brief Receive from a socket: at once if there is data, else when there is. */
inline auto async_recv(int fd, void *buf, size_t count) noexcept {
  return async_try<EventType::Read>(fd, [buf, count](int f) { return ::recv(f, buf, count, MSG_DONTWAIT); });
}

/** @brief Send to a socket, maybe less than `count` bytes. A closed peer is an error (EPIPE), not a signal. */
inline auto async_send(int fd, const void *buf, size_t count) noexcept {
  return async_try<EventType::Write>(
      fd, [buf, count](int f) { return ::send(f, buf, count, MSG_DONTWAIT | detail::kNoSignal); });
}

namespace detail {

// The awaiters that return the bare result and leave the error in errno. They stay aggregates.
template <EventType Type, typename Io>
bool suspend(Io *io, int fd, std::coroutine_handle<> handle) {
  Reactor *reactor = Reactor::current();
  if (reactor == nullptr) {
    io->attempt();
    return false;
  }
  if (io->error = wait_for<Type>(reactor, fd, io, handle); io->error == 0) return true;
  io->result = -1;
  return false;
}

template <typename Io, typename Op>
bool attempt(Io *io, Op op) {
  do {
    io->result = op();
    io->error = io->result < 0 ? errno : 0;
  } while (io->error == EINTR);
  return !would_block(io->error);
}

} // namespace detail

/**
 * @brief Wait until the fd is readable, then `read()` once. -1 and `errno` on failure.
 *
 * Usage: `ssize_t n = co_await AsyncRead{fd, buf, size};`
 */
struct AsyncRead {
  int fd;
  void *buf;
  size_t count;
  ssize_t result = -1;
  int error = 0;

  [[nodiscard]] bool await_ready() const noexcept { return false; }
  bool await_suspend(std::coroutine_handle<> handle) { return detail::suspend<EventType::Read>(this, fd, handle); }
  [[nodiscard]] ssize_t await_resume() const noexcept {
    if (result < 0) errno = error;
    return result;
  }
  bool attempt() {
    return detail::attempt(this, [this] { return ::read(fd, buf, count); });
  }
};

/** @brief Wait until the fd is writable, then `write()` once, maybe less than `count` bytes. */
struct AsyncWrite {
  int fd;
  const void *buf;
  size_t count;
  ssize_t result = -1;
  int error = 0;

  [[nodiscard]] bool await_ready() const noexcept { return false; }
  bool await_suspend(std::coroutine_handle<> handle) { return detail::suspend<EventType::Write>(this, fd, handle); }
  [[nodiscard]] ssize_t await_resume() const noexcept {
    if (result < 0) errno = error;
    return result;
  }
  bool attempt() {
    return detail::attempt(this, [this] { return ::write(fd, buf, count); });
  }
};

/**
 * @brief Awaiter that writes an ENTIRE buffer to a non-blocking fd. False on an error.
 *
 * Used for mid-handler chunked/SSE flushes (`Response::flush`). The caller must keep `buf`
 * alive across the `co_await`: a string in the coroutine frame does that.
 */
struct WriteAll {
  WriteAll(int fd, const char *buf, size_t count) noexcept : io_(fd, Rest{buf, count}) {}

  bool await_ready() { return io_.await_ready(); }
  bool await_suspend(std::coroutine_handle<> handle) { return io_.await_suspend(handle); }
  [[nodiscard]] bool await_resume() const noexcept { return io_.await_resume().value == 0; }

private:
  struct Rest {
    const char *buf;
    size_t left;
    // 0 when all is written; what is left is kept for the next call.
    ssize_t operator()(int fd) noexcept {
      while (left > 0) {
        const ssize_t n = ::write(fd, buf, left);
        if (n < 0) return -1;
        buf += n;
        left -= static_cast<size_t>(n);
      }
      return 0;
    }
  };
  AsyncIo<EventType::Write, IoStart::Try, Rest> io_;
};

/**
 * @brief Awaiter for asynchronous sleep.
 */
struct AsyncSleep {
  int timeout_ms;

  [[nodiscard]] bool await_ready() const noexcept { return timeout_ms <= 0; }

  /// Goes on at once if there is no reactor or it cannot take another timer.
  [[nodiscard]] bool await_suspend(std::coroutine_handle<> handle) const {
    Reactor *reactor = Reactor::current();
    return reactor != nullptr &&
           reactor->register_timer(timeout_ms, [handle](int) { handle.resume(); }).has_value();
  }

  void await_resume() const noexcept {}
};

/**
 * @brief Awaiter for asynchronous accept (Phase 5).
 *
 * Suspends the coroutine until the listening socket becomes readable, then
 * calls accept(2) and resumes.  Returns the accepted client fd, or -1 on
 * error.  The caller must set O_NONBLOCK on the client fd if needed.
 *
 * Usage (inside a Task<void> coroutine):
 *   while (true) {
 *     int client_fd = co_await AsyncAccept{listen_fd};
 *     if (client_fd < 0) break;
 *     // handle client_fd …
 *   }
 */
struct AsyncAccept {
  int listen_fd;
  int client_fd = -1;
  int result = -1;
  int error = 0;

  [[nodiscard]] bool await_ready() const noexcept { return false; }
  bool await_suspend(std::coroutine_handle<> handle) {
    return detail::suspend<EventType::Read>(this, listen_fd, handle);
  }
  [[nodiscard]] int await_resume() const noexcept {
    if (client_fd < 0) errno = error;
    return client_fd;
  }
  bool attempt() {
    const bool done = detail::attempt(this, [this] { return ::accept(listen_fd, nullptr, nullptr); });
    client_fd = result;
    return done;
  }
};

inline AsyncSleep sleep(int ms) { return AsyncSleep{ms}; }

} // namespace qbuem

/** @} */
