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
 *
 * A coroutine may be destroyed while it waits, on the thread of its reactor: the wait is taken
 * back. `with_timeout()` in cancel.hpp makes use of that.
 * @{
 */

#include <qbuem/core/reactor.hpp>
#include <qbuem/core/socket_calls.hpp>
#include <qbuem/core/task.hpp>
#include <qbuem/net/socket_compat.hpp>

#include <chrono>
#include <cerrno>
#include <coroutine>
#include <cstdint>
#include <fcntl.h>
#include <netinet/in.h>
#include <new>
#include <span>
#include <sys/socket.h>
#include <sys/uio.h>
#include <system_error>
#include <unistd.h>
#include <utility>

namespace qbuem {

namespace detail {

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

/// What a call of `AsyncIo` returns that has more to do but has gone on for 100 us. It is called again when the others
/// have had their turn. Not EAGAIN: the reactor would not tell a second time that the fd is ready.
inline constexpr ssize_t kOthersFirst = -2;

// Run `io.attempt()` whenever the fd is ready, until it returns true; then resume. An error is
// returned if the reactor does not take the fd.
template <EventType Type, typename Io>
int wait_for(Reactor *reactor, int fd, Io *io, std::coroutine_handle<> handle, uint64_t *ticket = nullptr) {
  auto callback = [io, handle, reactor](int ready) {
    if (!io->attempt()) return;
    reactor->unregister_event(ready, Type);
    io->waiting.reactor = nullptr;
    if constexpr (requires { io->pauses(reactor, handle); })
      if (io->pauses(reactor, handle)) return;
    handle.resume(); // last: it may destroy the awaiter
  };
  const auto r = ticket != nullptr ? reactor->wait_event(fd, Type, callback, *ticket)
                                   : reactor->register_event(fd, Type, callback);
  if (!r) return r.error().value();
  io->waiting.reactor = reactor;
  io->waiting.fd = fd;
  return 0;
}

/// Takes back a wait that is not over when the coroutine is destroyed.
template <EventType Type>
struct Waiting : private Reactor::Soon {
  Reactor *reactor = nullptr;
  int fd = -1; ///< Or -1: the reactor has been asked to call back soon.

  Waiting() = default;
  Waiting(const Waiting & /*other*/) noexcept : Reactor::Soon() {} // of an awaiter that has not begun to wait
  Waiting &operator=(const Waiting &) = delete;
  ~Waiting() {
    if (reactor != nullptr) [[unlikely]] cancel();
  }
  /// Let the others have a turn, then call `f(self, handle)`. Needs no memory, so it cannot fail.
  template <typename Self>
  void yield(Reactor *r, Self *self, std::coroutine_handle<> handle, void (*f)(Self *, std::coroutine_handle<>)) {
    reactor = r;
    fd = -1;
    self_ = self;
    handle_ = handle;
    then_ = reinterpret_cast<void (*)()>(f);
    this->run_ = [](Reactor::Soon *s) {
      auto *const me = static_cast<Waiting *>(s);
      me->reactor = nullptr;
      reinterpret_cast<void (*)(Self *, std::coroutine_handle<>)>(me->then_)(static_cast<Self *>(me->self_), me->handle_); // last
    };
    r->run_next_turn(this);
  }

private:
  [[gnu::noinline]] void cancel() {
    if (fd >= 0) (void)reactor->unregister_event(fd, Type);
    else reactor->cancel_soon(this);
  }
  void *self_ = nullptr;
  std::coroutine_handle<> handle_;
  void (*then_)() = nullptr;
};

/// Lets everything else of this thread have its turn. Does nothing without a reactor.
class [[nodiscard]] NextTurn {
public:
  [[nodiscard]] static bool await_ready() noexcept { return Reactor::current() == nullptr; }
  void await_suspend(std::coroutine_handle<> h) {
    waiting_.yield(Reactor::current(), this, h, +[](NextTurn * /*me*/, std::coroutine_handle<> handle) { handle.resume(); });
  }
  void await_resume() const noexcept {}

private:
  Waiting<EventType::Read> waiting_;
};

} // namespace detail

/** @brief What a system call returned, and `errno` if that was -1. */
struct IoResult {
  /// What the call gave.
  ssize_t value;
  /// 0 if it worked.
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
 * A coroutine whose I/O never has to wait goes through the loop after 100 us, or 128 calls, so that it
 * cannot keep the other connections of its thread from running.
 *
 * Without a reactor on the calling thread the call is made once and its result returned.
 *
 * @tparam Op `ssize_t(int fd)`, a system call: -1 and `errno` on failure. If it is a loop of them that has gone on for
 *            long, `detail::kOthersFirst`.
 */
template <EventType Type, IoStart Start, typename Op>
class [[nodiscard]] AsyncIo {
public:
  /// Nothing happens before it is awaited.
  AsyncIo(int fd, Op op) noexcept : fd_(fd), op_(std::move(op)) {}

  bool await_ready() {
    if constexpr (Start == IoStart::Wait) return false;
    if (detail::io_turn_is_over()) {
      yield_ = true;
      return false;
    }
    ++detail::t_immediate_io;
    if (!attempt()) return false;
    yield_ = result_.value == detail::kOthersFirst;
    return !yield_;
  }

  bool await_suspend(std::coroutine_handle<> handle) {
    Reactor *reactor = Reactor::current();
    if (reactor == nullptr) {
      if (Start == IoStart::Wait || yield_)
        do attempt();
        while (result_.value == detail::kOthersFirst);
      return false;
    }
    if (yield_) {
      yield(reactor, handle);
      return true;
    }
    return wait(reactor, handle);
  }

  /// Internal. If the call is not done, but others are to have their turn.
  bool pauses(Reactor *reactor, std::coroutine_handle<> handle) {
    if (result_.value != detail::kOthersFirst) return false;
    yield(reactor, handle);
    return true;
  }

  IoResult await_resume() const noexcept { return result_; } // NOLINT(modernize-use-nodiscard)
  /// What else the call has left.
  Op &op() noexcept { return op_; }

  /// Make the call. True if it is over, one way or the other.
  bool attempt() {
    do {
      if constexpr (noexcept(op_(fd_))) {
        result_.value = op_(fd_);
      } else {
        try {
          result_.value = op_(fd_);
        } catch (const std::bad_alloc &) { // in the reactor, where nobody could tell the one who waits
          result_.value = -1;
          errno = ENOMEM;
        }
      }
      result_.error = result_.value == -1 ? errno : 0;
    } while (result_.error == EINTR);
    return !detail::would_block(result_.error);
  }

private:
  void yield(Reactor *reactor, std::coroutine_handle<> handle) {
    waiting.yield(reactor, this, handle, +[](AsyncIo *me, std::coroutine_handle<> h) {
      Reactor *const r = Reactor::current();
      if (me->attempt() ? !me->pauses(r, h) : !me->wait(r, h)) h.resume();
    });
  }
  bool wait(Reactor *reactor, std::coroutine_handle<> handle) {
    const int error = detail::wait_for<Type>(reactor, fd_, this, handle);
    if (error != 0) result_ = {.value = -1, .error = error};
    return error == 0;
  }

public:
  detail::Waiting<Type> waiting; ///< Internal.

private:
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

/** @brief What a stream socket remembers from one wait to the next. Lives and dies with the open fd. */
struct StreamState {
  /// Of the last wait for reading, see `Reactor::wait_event()`.
  uint64_t read_ticket = 0;
  /// Of the last wait for writing.
  uint64_t write_ticket = 0;
  uint64_t look = 0;    ///< `Reactor::last_look()` when the socket was found empty.
  bool drained = false; ///< The last read took everything there was.

  /**
   * @brief Whether a read that got less than it asked for has emptied the socket.
   *
   * Not with a Unix socket: the system ends a read where file descriptors come with the next bytes, or came with these. Their other side
   * decides whether there are any. The socket is asked once what it is.
   */
  [[nodiscard]] bool less_is_all(int fd) noexcept {
    if (kind == Kind::Unknown) [[unlikely]] {
      sockaddr_storage own; // NOLINT(cppcoreguidelines-pro-type-member-init)
      socklen_t n = sizeof(own);
      const bool is_known = ::getsockname(fd, reinterpret_cast<sockaddr *>(&own), &n) == 0;
      kind = is_known && (own.ss_family == AF_INET || own.ss_family == AF_INET6) ? Kind::NeverStopsEarly : Kind::MayStopEarly;
    }
    return kind == Kind::NeverStopsEarly;
  }
  /// What a read that got less than it asked for says about the socket.
  enum class Kind : uint8_t { Unknown, NeverStopsEarly, MayStopEarly };
  Kind kind = Kind::Unknown; ///< See less_is_all().
};

/**
 * @brief One read from or write to a stream socket: `Result<size_t>`, without an allocation.
 *
 * Tries first and waits if it must. The read is skipped if the last one emptied the socket and
 * the reactor has watched it since, or has not looked at its fds since and will do so. So what the reactor
 * could know is always found. Converts to a `Task` where one is needed.
 *
 * @tparam Op `ssize_t(int fd)` that does not block.
 */
template <EventType Type, typename Op>
class [[nodiscard]] StreamIo {
public:
  /// @param wanted Bytes asked for: a read of fewer has emptied the socket, see StreamState::less_is_all().
  StreamIo(int fd, Op op, size_t wanted, StreamState &state) noexcept
      : fd_(fd), op_(op), wanted_(wanted), state_(&state) {}

  bool await_ready() {
    if (detail::io_turn_is_over()) {
      yield_ = true;
      return false;
    }
    if constexpr (Type == EventType::Read) {
      if (state_->drained) {
        Reactor *reactor = Reactor::current();
        if (reactor != nullptr && ((state_->look != 0 && state_->look == reactor->last_look()) || reactor->is_watching(fd_, Type, state_->read_ticket)))
          return false;
      }
    }
    ++detail::t_immediate_io;
    return attempt();
  }

  bool await_suspend(std::coroutine_handle<> handle) {
    Reactor *reactor = Reactor::current();
    if (reactor == nullptr) {
      if (yield_) attempt();
      return false;
    }
    if (yield_) {
      waiting.yield(reactor, this, handle, +[](StreamIo *me, std::coroutine_handle<> h) {
        if (me->attempt() || !me->wait(Reactor::current(), h)) h.resume();
      });
      return true;
    }
    return wait(reactor, handle);
  }

  Result<size_t> await_resume() const noexcept { // NOLINT(modernize-use-nodiscard)
    if (result_ < 0) return std::unexpected(std::error_code(error_, std::system_category()));
    return static_cast<size_t>(result_);
  }

  /// For code that wants a Task. That allocates.
  operator Task<Result<size_t>>() && { // NOLINT(google-explicit-constructor)
    return [](StreamIo io) -> Task<Result<size_t>> { co_return co_await io; }(std::move(*this));
  }

  /// For the reactor: make the call. False if it has to wait.
  bool attempt() {
    do result_ = op_(fd_);
    while (result_ < 0 && errno == EINTR);
    error_ = result_ < 0 ? errno : 0;
    if constexpr (Type == EventType::Read) {
      state_->drained = result_ > 0 ? static_cast<size_t>(result_) < wanted_ && state_->less_is_all(fd_) : detail::would_block(error_);
      if (state_->drained)
        if (const Reactor *reactor = Reactor::current()) state_->look = reactor->last_look();
    }
    return !detail::would_block(error_);
  }

private:
  bool wait(Reactor *reactor, std::coroutine_handle<> handle) {
    uint64_t &ticket = Type == EventType::Read ? state_->read_ticket : state_->write_ticket;
    const int error = detail::wait_for<Type>(reactor, fd_, this, handle, &ticket);
    if (error == 0) return true;
    result_ = -1;
    error_ = error;
    return false;
  }

public:
  detail::Waiting<Type> waiting; ///< Internal.

private:
  int fd_;
  bool yield_ = false;
  int error_ = EAGAIN;
  Op op_;
  size_t wanted_;
  ssize_t result_ = -1;
  StreamState *state_;
};

namespace detail {

struct RecvOp {
  void *buf;
  size_t count;
  ssize_t operator()(int fd) const noexcept { return recv_now(fd, buf, count); }
};
struct SendOp {
  const void *buf;
  size_t count;
  ssize_t operator()(int fd) const noexcept { return send_now(fd, buf, count, kNoSignal); }
};
template <EventType Type>
struct MsgOp {
  std::span<const iovec> parts;
  ssize_t operator()(int fd) const noexcept {
    if (parts.empty()) return 0; // for macOS an error, for Linux not
    msghdr m{};
    m.msg_iov = const_cast<iovec *>(parts.data()); // NOLINT(cppcoreguidelines-pro-type-const-cast)
    m.msg_iovlen = static_cast<decltype(m.msg_iovlen)>(parts.size());
    if constexpr (Type == EventType::Read) return ::recvmsg(fd, &m, MSG_DONTWAIT);
    else return ::sendmsg(fd, &m, MSG_DONTWAIT | kNoSignal);
  }
  [[nodiscard]] size_t size() const noexcept {
    size_t n = 0;
    for (const iovec &v : parts) n += v.iov_len;
    return n;
  }
};

} // namespace detail

/// Read from a stream socket, see `TcpStream::read()`.
using StreamRead = StreamIo<EventType::Read, detail::RecvOp>;
/// Write to a stream socket, see `TcpStream::write()`.
using StreamWrite = StreamIo<EventType::Write, detail::SendOp>;
/// Read into several pieces of memory at once.
using StreamReadv = StreamIo<EventType::Read, detail::MsgOp<EventType::Read>>;
/// Write several pieces of memory at once.
using StreamWritev = StreamIo<EventType::Write, detail::MsgOp<EventType::Write>>;

namespace detail {

/// Awaits `Result<Value>` from a system call that is repeated until it does not have to wait.
/// `Op` has `ssize_t operator()(int fd)` and `Value value(ssize_t)`. No allocation.
template <EventType Type, typename Op>
class [[nodiscard]] SocketCall {
public:
  using Value = decltype(std::declval<Op &>().value(ssize_t{}));
  SocketCall(int fd, Op op) : io_(fd, std::move(op)) {}

  bool await_ready() { return io_.await_ready(); }
  bool await_suspend(std::coroutine_handle<> h) { return io_.await_suspend(h); }
  Result<Value> await_resume() {
    const IoResult r = io_.await_resume();
    if (r.error != 0) return std::unexpected(std::error_code(r.error, std::system_category()));
    return io_.op().value(r.value);
  }
  operator Task<Result<Value>>() && { // NOLINT(google-explicit-constructor)
    return [](SocketCall c) -> Task<Result<Value>> { co_return co_await c; }(std::move(*this));
  }

private:
  AsyncIo<Type, IoStart::Try, Op> io_;
};

/// Awaits `io` and gives what `make(io)` makes of it. No allocation.
template <typename Io, typename Make>
class [[nodiscard]] MappedIo {
public:
  using Value = std::invoke_result_t<Make &, Io &>;
  MappedIo(Io io, Make make) : io_(std::move(io)), make_(std::move(make)) {}

  bool await_ready() { return io_.await_ready(); }
  bool await_suspend(std::coroutine_handle<> h) { return io_.await_suspend(h); }
  Value await_resume() { return make_(io_); }
  operator Task<Value>() && { // NOLINT(google-explicit-constructor)
    return [](MappedIo io) -> Task<Value> { co_return co_await io; }(std::move(*this));
  }

private:
  Io io_;
  Make make_;
};
inline std::error_code error_of_io(int e) noexcept { return {e, std::system_category()}; }

} // namespace detail

/** @brief Receive from a socket: at once if there is data, else when there is. */
inline auto async_recv(int fd, void *buf, size_t count) noexcept {
  return async_try<EventType::Read>(fd, [buf, count](int f) { return detail::recv_now(f, buf, count); });
}

/** @brief Send to a socket, maybe less than `count` bytes. A closed peer is an error (EPIPE), not a signal. */
inline auto async_send(int fd, const void *buf, size_t count) noexcept {
  return async_try<EventType::Write>(
      fd, [buf, count](int f) { return detail::send_now(f, buf, count, detail::kNoSignal); });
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
  /// What to read from.
  int fd;
  /// Where to.
  void *buf;
  /// Bytes at most.
  size_t count;
  /// Of the call.
  ssize_t result = -1;
  /// `errno` of the call.
  int error = 0;
  /// For the reactor.
  detail::Waiting<EventType::Read> waiting{};

  [[nodiscard]] bool await_ready() const noexcept { return false; }
  bool await_suspend(std::coroutine_handle<> handle) { return detail::suspend<EventType::Read>(this, fd, handle); }
  [[nodiscard]] ssize_t await_resume() const noexcept {
    if (result < 0) errno = error;
    return result;
  }
  /// For the reactor: make the call. False if it has to wait.
  bool attempt() {
    return detail::attempt(this, [this] { return ::read(fd, buf, count); });
  }
};

/** @brief Wait until the fd is writable, then `write()` once, maybe less than `count` bytes. */
struct AsyncWrite {
  /// What to write to.
  int fd;
  /// What to write.
  const void *buf;
  /// Bytes.
  size_t count;
  /// Of the call.
  ssize_t result = -1;
  /// `errno` of the call.
  int error = 0;
  /// For the reactor.
  detail::Waiting<EventType::Write> waiting{};

  [[nodiscard]] bool await_ready() const noexcept { return false; }
  bool await_suspend(std::coroutine_handle<> handle) { return detail::suspend<EventType::Write>(this, fd, handle); }
  [[nodiscard]] ssize_t await_resume() const noexcept {
    if (result < 0) errno = error;
    return result;
  }
  /// For the reactor: make the call. False if it has to wait.
  bool attempt() {
    return detail::attempt(this, [this] { return ::write(fd, buf, count); });
  }
};

namespace detail {
/// What is left of a buffer. The call returns 0 when all of it is written.
template <typename Write>
struct Rest {
  const char *buf;
  size_t left;
  ssize_t operator()(int fd) noexcept {
    const Stopwatch turn;
    while (left > 0) {
      const ssize_t n = Write{}(fd, buf, std::min(left, kMaxAtOnce));
      if (n < 0) return -1;
      buf += n;
      left -= static_cast<size_t>(n);
      if (left > 0 && turn.is_over()) return kOthersFirst;
    }
    return 0;
  }
};

template <typename Write>
struct Everything {
  Everything(int fd, const void *buf, size_t count) noexcept
      : io_(fd, Rest<Write>{static_cast<const char *>(buf), count}) {}

  bool await_ready() { return io_.await_ready(); }
  bool await_suspend(std::coroutine_handle<> handle) { return io_.await_suspend(handle); }
  [[nodiscard]] bool await_resume() const noexcept { return io_.await_resume().value == 0; }

private:
  AsyncIo<EventType::Write, IoStart::Try, Rest<Write>> io_;
};

struct CallWrite {
  ssize_t operator()(int fd, const char *buf, size_t n) const noexcept { return ::write(fd, buf, n); }
};
struct CallSend {
  ssize_t operator()(int fd, const char *buf, size_t n) const noexcept {
    return send_now(fd, buf, n, kNoSignal);
  }
};
} // namespace detail

/**
 * @brief Awaiter that writes an ENTIRE buffer to a non-blocking fd. False on an error.
 *
 * The caller must keep `buf` alive across the `co_await`: a string in the coroutine frame does
 * that. For a socket use `SendAll`: writing to one that the other side has closed raises SIGPIPE.
 */
using WriteAll = detail::Everything<detail::CallWrite>;

/// Like `WriteAll`, for sockets.
using SendAll = detail::Everything<detail::CallSend>;

/**
 * @brief Awaiter for asynchronous sleep.
 */
struct AsyncSleep : private Reactor::Soon {
  /// How long.
  std::chrono::nanoseconds time;
  /// The one that has the timer while this waits.
  Reactor *reactor = nullptr;
  /// Its number there, or -1.
  int timer = -1;

  /// Milliseconds.
  explicit AsyncSleep(int ms) noexcept : time(int64_t{ms} * 1'000'000) {}
  /// Any duration.
  explicit AsyncSleep(std::chrono::nanoseconds t) noexcept : time(t) {}
  AsyncSleep(const AsyncSleep &o) noexcept : Reactor::Soon(), time(o.time) {} // before it is awaited
  AsyncSleep &operator=(const AsyncSleep &) = delete;

  /// Without a time it only lets others go first if this coroutine has gone on for 100 us.
  [[nodiscard]] bool await_ready() const noexcept {
    if (time.count() > 0 || detail::io_turn_is_over()) return false;
    ++detail::t_immediate_io;
    return true;
  }

  /// Goes on at once if there is no reactor. If that has no memory for a timer, this looks at the clock in every turn until it has.
  [[nodiscard]] bool await_suspend(std::coroutine_handle<> handle) {
    reactor = Reactor::current();
    if (reactor == nullptr) return false;
    handle_ = handle;
    if (!start(time)) [[unlikely]] {
      until_ = std::chrono::steady_clock::now() + std::min<std::chrono::nanoseconds>(time, std::chrono::hours(24 * 365));
      look_again();
    }
    return true;
  }

  void await_resume() const noexcept {}

  ~AsyncSleep() {
    if (timer != kNone) [[unlikely]] take_back();
  }

private:
  static constexpr int kNone = -1;
  static constexpr int kLooks = -2;

  bool start(std::chrono::nanoseconds t) {
    const auto id = reactor->register_timer(t, [this](int) {
      timer = kNone;
      handle_.resume(); // last
    });
    if (id) timer = *id;
    return id.has_value();
  }
  [[gnu::noinline]] void look_again() {
    timer = kLooks;
    this->run_ = [](Reactor::Soon *s) {
      auto *const me = static_cast<AsyncSleep *>(s);
      const auto left = me->until_ - std::chrono::steady_clock::now();
      if (left.count() <= 0) {
        me->timer = kNone;
        return me->handle_.resume(); // last
      }
      if (!me->start(left)) me->look_again();
    };
    reactor->run_next_turn(this);
  }
  [[gnu::noinline]] void take_back() {
    if (timer == kLooks) reactor->cancel_soon(this);
    else (void)reactor->unregister_timer(timer);
  }

  std::coroutine_handle<> handle_;
  std::chrono::steady_clock::time_point until_;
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
  /// The socket that listens.
  int listen_fd;
  /// The new connection, or -1.
  int client_fd = -1;
  /// Of the call.
  int result = -1;
  /// `errno` of the call.
  int error = 0;
  /// For the reactor.
  detail::Waiting<EventType::Read> waiting{};

  [[nodiscard]] bool await_ready() const noexcept { return false; }
  bool await_suspend(std::coroutine_handle<> handle) {
    return detail::suspend<EventType::Read>(this, listen_fd, handle);
  }
  [[nodiscard]] int await_resume() const noexcept {
    if (client_fd < 0) errno = error;
    return client_fd;
  }
  /// For the reactor: make the call. False if it has to wait.
  bool attempt() {
    const bool done = detail::attempt(this, [this] { return ::accept(listen_fd, nullptr, nullptr); });
    client_fd = result;
    return done;
  }
};

/// Wait so many milliseconds: `co_await sleep(5)`. The thread goes on with other work meanwhile.
inline AsyncSleep sleep(int ms) { return AsyncSleep{ms}; }
/** @brief The same with a duration: `co_await sleep(250us)`. Never too short; see `Reactor::register_timer()`. */
inline AsyncSleep sleep(std::chrono::nanoseconds time) { return AsyncSleep{time}; }

/** @brief See `yield()`. */
class [[nodiscard]] AsyncYield : private Reactor::Soon {
public:
  AsyncYield() = default;
  AsyncYield(const AsyncYield &) = delete;
  AsyncYield &operator=(const AsyncYield &) = delete;
  ~AsyncYield() {
    if (reactor_ != nullptr) [[unlikely]] reactor_->cancel_soon(this);
  }

  [[nodiscard]] bool await_ready() const noexcept { return false; }
  /// Goes on at once if there is no reactor.
  [[nodiscard]] bool await_suspend(std::coroutine_handle<> handle) {
    reactor_ = Reactor::current();
    if (reactor_ == nullptr) return false;
    handle_ = handle;
    run_ = [](Soon *s) {
      auto *const me = static_cast<AsyncYield *>(s);
      me->reactor_ = nullptr;
      me->handle_.resume(); // last: it may destroy the awaiter
    };
    reactor_->run_next_turn(this);
    return true;
  }
  void await_resume() const noexcept {}

private:
  Reactor *reactor_ = nullptr;
  std::coroutine_handle<> handle_;
};
/**
 * @brief `co_await yield()`: let all the others of this thread have a turn, then go on.
 *
 * For a long computation: other coroutines, sockets and timers that are ready are served first, every
 * time. Call it about every 100 us; it costs one question to the kernel. What takes long and cannot be
 * divided belongs into an `OffloadPool`.
 */
inline AsyncYield yield() { return {}; }

} // namespace qbuem

/** @} */
