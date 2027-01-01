#include <qbuem/core/epoll_reactor.hpp>
#include <qbuem/core/socket_calls.hpp>

#include <algorithm>
#include <cerrno>
#include <ctime>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/syscall.h>
#include <sys/timerfd.h>
#include <unistd.h>
#include <utility>

namespace qbuem {

namespace {

uint64_t tag(int fd, uint32_t generation) noexcept {
  return uint64_t{generation} << 32 | static_cast<uint32_t>(fd);
}

uint32_t mask(unsigned sides, unsigned read, unsigned write) noexcept {
  return EPOLLET | ((sides & read) != 0 ? EPOLLIN | EPOLLRDHUP : 0U) | ((sides & write) != 0 ? EPOLLOUT : 0U);
}

uint64_t monotonic_ns() noexcept {
  timespec t{};
  ::clock_gettime(CLOCK_MONOTONIC, &t);
  return static_cast<uint64_t>(t.tv_sec) * 1'000'000'000 + static_cast<uint64_t>(t.tv_nsec);
}

constexpr uint64_t kAlarm = ~uint64_t{0}; // no fd has this tag

} // namespace

EpollReactor::EpollReactor() : ReactorBase(/*keeps_interest=*/true), epoll_(epoll_create1(EPOLL_CLOEXEC)) {
  if (epoll_ == -1) throw std::system_error(errno, std::system_category(), "epoll_create1");
  wake_ = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
  struct epoll_event ev{};
  // Edge-triggered: every write is reported once and the counter never has to be read.
  ev.events = EPOLLIN | EPOLLET;
  const bool ok = wake_ != -1 && epoll_ctl(epoll_, EPOLL_CTL_ADD, wake_, &ev) == 0;
  if (ok) timer_ = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
  ev.data.u64 = kAlarm;
  if (!ok || timer_ == -1 || epoll_ctl(epoll_, EPOLL_CTL_ADD, timer_, &ev) == -1) {
    const int e = errno;
    if (timer_ != -1) close(timer_);
    if (wake_ != -1) close(wake_);
    close(epoll_);
    throw std::system_error(e, std::system_category(), "eventfd or timerfd");
  }
}

EpollReactor::~EpollReactor() {
  shutdown();
  EpollReactor::close_all();
}

void EpollReactor::close_all() noexcept {
  for (int *fd : {&timer_, &wake_, &epoll_})
    if (*fd >= 0) close(std::exchange(*fd, -1));
}

std::error_code EpollReactor::arm(const Request &r, uint8_t &changed) {
  struct epoll_event ev{};
  ev.events = mask(r.side | r.others, kRead, kWrite);
  ev.data.u64 = tag(r.fd, r.generation);
  changed = r.side | r.others;
  // Changing the registration also reports what is ready already, like adding it does.
  if (epoll_ctl(epoll_, r.known ? EPOLL_CTL_MOD : EPOLL_CTL_ADD, r.fd, &ev) == 0) return {};
  // ENOENT: the fd was closed, and its number belongs to another file now.
  // EEXIST: the fd was passed back to us while a duplicate kept the registration alive.
  if (errno == ENOENT || errno == EEXIST) {
    if (r.known) {
      changed = r.side | kReplaced;
      ev.events = mask(r.side, kRead, kWrite);
    }
    if (epoll_ctl(epoll_, r.known ? EPOLL_CTL_ADD : EPOLL_CTL_MOD, r.fd, &ev) == 0) return {};
  }
  return {errno, std::system_category()};
}

void EpollReactor::disarm(int fd, Side /*side*/, uint8_t others, uint32_t generation) {
  struct epoll_event ev{};
  ev.events = mask(others, kRead, kWrite);
  ev.data.u64 = tag(fd, generation);
  // The fd may be closed already, and its number belong to a socket of another thread: it is not in the list of this one, so
  // nothing happens. ThreadSanitizer would call that a race if it saw it.
  ::syscall(SYS_epoll_ctl, epoll_, others != 0 ? EPOLL_CTL_MOD : EPOLL_CTL_DEL, fd, &ev);
}

int EpollReactor::wait(int64_t timeout_ns) {
  std::array<struct epoll_event, kMaxEvents> events; // NOLINT(cppcoreguidelines-pro-type-member-init)
  const uint64_t until = timeout_ns > 0 ? monotonic_ns() + static_cast<uint64_t>(timeout_ns) : 0;
  for (;;) {
    // The timeout of the call would have to be set for every sleep, and may be 50 us late. This one stays in
    // the kernel until it has to come earlier.
    if (until != 0 && (alarm_ == 0 || until + 1'000 < alarm_)) {
      const itimerspec when{.it_interval = {}, .it_value = {.tv_sec = static_cast<time_t>(until / 1'000'000'000),
                                                            .tv_nsec = static_cast<long>(until % 1'000'000'000)}};
      if (timerfd_settime(timer_, TFD_TIMER_ABSTIME, &when, nullptr) != 0) return errno;
      alarm_ = until;
    }
#ifdef QBUEM_DIRECT_CALLS
    const int n = static_cast<int>(::syscall(SYS_epoll_pwait, epoll_, events.data(), kMaxEvents, timeout_ns == 0 ? 0 : -1, nullptr, 0));
#else
    const int n = epoll_wait(epoll_, events.data(), kMaxEvents, timeout_ns == 0 ? 0 : -1);
#endif
    if (n < 0) return errno;
    bool rang = false;
    for (int i = 0; i < n; ++i) {
      const auto &[flags, data] = events[static_cast<size_t>(i)];
      if (data.u64 == 0) continue; // a wake-up
      if (data.u64 == kAlarm) {
        rang = true;
        alarm_ = 0;
        continue;
      }
      // Both callbacks learn of an error or a hang-up, from their read or write.
      const bool failed = (flags & (EPOLLERR | EPOLLHUP)) != 0;
      unsigned sides = 0;
      if ((flags & (EPOLLIN | EPOLLRDHUP)) != 0 || failed) sides |= kRead;
      if ((flags & EPOLLOUT) != 0 || failed) sides |= kWrite;
      add_event({.fd = static_cast<int>(static_cast<uint32_t>(data.u64)),
                 .generation = static_cast<uint32_t>(data.u64 >> 32),
                 .sides = static_cast<uint8_t>(sides),
                 .ended = failed || (flags & EPOLLRDHUP) != 0});
    }
    // It was for a timer that is gone: sleep on.
    if (n == 1 && rang && timeout_ns != 0 && (until == 0 || monotonic_ns() < until)) continue;
    return 0;
  }
}

void EpollReactor::wake() noexcept {
  const uint64_t one = 1;
  [[maybe_unused]] const ssize_t n = write(wake_, &one, sizeof(one));
}

} // namespace qbuem
