#pragma once
// Makes calls of the system fail, one at a time: those that never fail on a healthy machine, or only with
// many processes. To be included by one file of a program, because it defines the calls itself. The libraries are
// static, so theirs are these, too.

#include "test.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <dlfcn.h>
#include <fcntl.h>
#include <functional>
#include <mutex>
#include <netdb.h>
#include <new>
#include <poll.h>
#include <pthread.h>
#include <string_view>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <termios.h>
#include <unistd.h>
#include <vector>
#ifdef __linux__
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/random.h>
#include <sys/syscall.h>
#include <sys/timerfd.h>
#include <linux/io_uring.h>
#else
#include <sys/event.h>
#endif

namespace faults {

/// As long as it lives, `call` fails with `error`: after `skip` more that work, `times` times.
class Fault {
public:
  Fault(std::string_view call, int error, int skip = 0, int times = 1) : call_(call), error_(error), skip_(skip), times_(times) {
    const std::scoped_lock lock(mutex());
    all().push_back(this);
    ++count();
  }
  Fault(const Fault &) = delete;
  Fault &operator=(const Fault &) = delete;
  ~Fault() {
    const std::scoped_lock lock(mutex());
    std::erase(all(), this);
    --count();
  }
  /// How often it has failed because of this.
  [[nodiscard]] int hits() const {
    const std::scoped_lock lock(mutex());
    return hits_;
  }

  /// The error of the call that is being made, or 0.
  static int due(std::string_view call) {
    if (count().load(std::memory_order_relaxed) == 0) return 0;
    const std::scoped_lock lock(mutex());
    for (Fault *f : all()) {
      if (f->call_ != call) continue;
      if (f->skip_ > 0) {
        --f->skip_;
        return 0;
      }
      if (f->hits_ >= f->times_) return 0;
      ++f->hits_;
      return f->error_;
    }
    return 0;
  }

private:
  static std::mutex &mutex() {
    static std::mutex m;
    return m;
  }
  static std::vector<Fault *> &all() {
    static std::vector<Fault *> a;
    return a;
  }
  static std::atomic<int> &count() {
    static std::atomic<int> n{0};
    return n;
  }
  std::string_view call_;
  int error_;
  int skip_;
  int times_;
  int hits_ = 0;
};

inline constexpr const char *kKnownNames = ".known.test";

/// True, with errno set, if the call has to fail.
inline bool fails(std::string_view call) {
  const int e = Fault::due(call);
  if (e != 0) errno = e;
  return e != 0;
}
template <typename F>
F *next(const char *name) {
  void *p = dlsym(RTLD_NEXT, name);
  if (p == nullptr) std::abort();
  return reinterpret_cast<F *>(p);
}

/// Memory runs out for this thread: the next allocation of at least `at_least` bytes fails.
struct NoMemory {
  static inline thread_local std::size_t at_least = 0;
  /// Or is preceded by this.
  static inline thread_local std::function<void()> *before = nullptr;
  explicit NoMemory(std::size_t bytes) { at_least = bytes; }
  NoMemory(const NoMemory &) = delete;
  NoMemory &operator=(const NoMemory &) = delete;
  ~NoMemory() { at_least = 0; }
};

inline void *take(std::size_t n) noexcept {
  if (NoMemory::before != nullptr) (*std::exchange(NoMemory::before, nullptr))();
  if (NoMemory::at_least != 0 && n >= NoMemory::at_least) {
    NoMemory::at_least = 0;
    return nullptr;
  }
  return std::malloc(n == 0 ? 1 : n);
}

} // namespace faults

// NOLINTBEGIN(misc-definitions-in-headers)
void *operator new(std::size_t n) {
  if (void *p = faults::take(n)) return p;
  throw std::bad_alloc();
}
void *operator new[](std::size_t n) { return operator new(n); }
void *operator new(std::size_t n, const std::nothrow_t & /*t*/) noexcept { return faults::take(n); }
void *operator new[](std::size_t n, const std::nothrow_t & /*t*/) noexcept { return faults::take(n); }
void operator delete(void *p) noexcept { std::free(p); }
void operator delete[](void *p) noexcept { std::free(p); }
void operator delete(void *p, std::size_t /*n*/) noexcept { std::free(p); }
void operator delete[](void *p, std::size_t /*n*/) noexcept { std::free(p); }

#define QBUEM_FAILING(result, name, parameters, arguments)                                                              \
  extern "C" result name parameters {                                                                                   \
    static auto *const real = faults::next<result parameters>(#name);                                                   \
    if (faults::fails(#name)) return -1;                                                                                \
    return real arguments;                                                                                              \
  }

#ifdef __linux__
#define QBUEM_NOTHROW noexcept
#else
#define QBUEM_NOTHROW
#endif

QBUEM_FAILING(int, mkfifo, (const char *path, mode_t mode) QBUEM_NOTHROW, (path, mode))
QBUEM_FAILING(int, rename, (const char *from, const char *to) QBUEM_NOTHROW, (from, to))
QBUEM_FAILING(int, fsync, (int fd), (fd))
QBUEM_FAILING(int, tcflush, (int fd, int what) QBUEM_NOTHROW, (fd, what))
QBUEM_FAILING(int, listen, (int fd, int n) QBUEM_NOTHROW, (fd, n))

/// The real one is done all the same: "connect-now" waits until it has ended, "connect-later" says that it has not.
extern "C" int connect(int fd, const sockaddr *to, socklen_t size) {
  static auto *const real = faults::next<int(int, const sockaddr *, socklen_t)>("connect");
  if (faults::fails("connect")) return -1;
  const int r = real(fd, to, size);
  if (faults::fails("connect-later")) return -1;
  if (r != 0 && errno == EINPROGRESS && faults::fails("connect-now")) {
    pollfd p{.fd = fd, .events = POLLOUT, .revents = 0};
    return ::poll(&p, 1, 10'000) == 1 ? 0 : -1;
  }
  return r;
}
/// It is closed in any case, as with real errors.
extern "C" int close(int fd) {
  static auto *const real = faults::next<int(int)>("close");
  const int r = real(fd);
  return faults::fails("close") ? -1 : r;
}
/// "recvmsg": says that some descriptors got lost.
extern "C" ssize_t recvmsg(int fd, msghdr *m, int flags) {
  static auto *const real = faults::next<ssize_t(int, msghdr *, int)>("recvmsg");
  const ssize_t r = real(fd, m, flags);
  if (r >= 0 && faults::Fault::due("recvmsg") != 0) m->msg_flags |= MSG_CTRUNC;
  return r;
}
#ifdef __linux__
extern "C" int shm_open(const char *name, int flags, mode_t mode) {
#else
extern "C" int shm_open(const char *name, int flags, ...) {
  va_list more;
  va_start(more, flags);
  const auto mode = static_cast<mode_t>(va_arg(more, int));
  va_end(more);
#endif
  if (faults::fails((flags & O_CREAT) != 0 ? "shm_open-create" : "shm_open")) return -1;
#ifdef __linux__
  static auto *const real = faults::next<int(const char *, int, mode_t)>("shm_open");
#else
  static auto *const real = faults::next<int(const char *, int, ...)>("shm_open");
#endif
  return real(name, flags, mode);
}
extern "C" int pthread_create(pthread_t *thread, const pthread_attr_t *attributes, void *(*f)(void *), void *argument) QBUEM_NOTHROW {
  static auto *const real = faults::next<int(pthread_t *, const pthread_attr_t *, void *(*)(void *), void *)>("pthread_create");
  if (const int e = faults::Fault::due("pthread_create"); e != 0) return e;
  return real(thread, attributes, f, argument);
}
/// Names that end with kKnownNames are this machine, without asking anybody.
extern "C" int getaddrinfo(const char *host, const char *service, const addrinfo *hints, addrinfo **to) {
  static auto *const real = faults::next<int(const char *, const char *, const addrinfo *, addrinfo **)>("getaddrinfo");
  return real(host != nullptr && std::string_view(host).ends_with(faults::kKnownNames) ? "127.0.0.1" : host, service, hints, to);
}
#ifdef __linux__
QBUEM_FAILING(int, eventfd, (unsigned n, int flags) noexcept, (n, flags))
QBUEM_FAILING(int, timerfd_create, (int clock, int flags) noexcept, (clock, flags))
QBUEM_FAILING(int, epoll_ctl, (int ep, int what, int fd, epoll_event *e) noexcept, (ep, what, fd, e))
QBUEM_FAILING(ssize_t, getrandom, (void *to, size_t n, unsigned flags), (to, n, flags))
/// "io_uring": the registration of buffers. "io_uring-setup": a kernel that can do less.
extern "C" long syscall(long number, ...) noexcept {
  // No local static: libc++abi calls this itself while it makes one.
  static constinit std::atomic<long (*)(long, ...)> known{nullptr};
  auto *real = known.load(std::memory_order_relaxed);
  if (real == nullptr) known.store(real = faults::next<long(long, ...)>("syscall"), std::memory_order_relaxed);
  va_list more;
  va_start(more, number);
  long a[6]; // NOLINT(modernize-avoid-c-arrays)
  for (long &x : a) x = va_arg(more, long);
  va_end(more);
  constexpr long kBuffers = 22; // IORING_REGISTER_PBUF_RING
  if (number == SYS_io_uring_register && a[1] == kBuffers && faults::fails("io_uring")) return -1;
  const long r = real(number, a[0], a[1], a[2], a[3], a[4], a[5]);
  // It is made, and lacks something that it should have.
  if (number == SYS_io_uring_setup && r >= 0 && faults::fails("io_uring-setup")) reinterpret_cast<io_uring_params *>(a[1])->features = 0; // NOLINT(performance-no-int-to-ptr)
  return r;
}
#else
/// Changes only: not when the reactor waits.
extern "C" int kevent64(int kq, const kevent64_s *changes, int n, kevent64_s *events, int m, unsigned flags, const timespec *limit) {
  static auto *const real = faults::next<int(int, const kevent64_s *, int, kevent64_s *, int, unsigned, const timespec *)>("kevent64");
  if (n > 0 && events == nullptr && faults::fails("kevent64")) return -1;
  return real(kq, changes, n, events, m, flags, limit);
}
extern "C" int fcntl(int fd, int what, ...) {
  static auto *const real = faults::next<int(int, int, ...)>("fcntl");
  va_list more;
  va_start(more, what);
  void *const argument = va_arg(more, void *);
  va_end(more);
  if (faults::fails("fcntl")) return -1;
  return real(fd, what, argument);
}
#endif
#undef QBUEM_FAILING
// NOLINTEND(misc-definitions-in-headers)
