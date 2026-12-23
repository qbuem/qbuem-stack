#include <qbuem/core/epoll_reactor.hpp>

#include <algorithm>
#include <cerrno>
#include <ctime>
#include <limits>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/syscall.h>
#include <unistd.h>

namespace qbuem {

namespace {

uint64_t tag(int fd, uint32_t generation) noexcept {
  return uint64_t{generation} << 32 | static_cast<uint32_t>(fd);
}

uint32_t mask(unsigned sides, unsigned read, unsigned write) noexcept {
  return EPOLLET | ((sides & read) != 0 ? EPOLLIN | EPOLLRDHUP : 0U) | ((sides & write) != 0 ? EPOLLOUT : 0U);
}

} // namespace

EpollReactor::EpollReactor() : ReactorBase(/*keeps_interest=*/true), epoll_(epoll_create1(EPOLL_CLOEXEC)) {
  if (epoll_ == -1) throw std::system_error(errno, std::system_category(), "epoll_create1");
  wake_ = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
  struct epoll_event ev{};
  // Edge-triggered: every write is reported once and the counter never has to be read.
  ev.events = EPOLLIN | EPOLLET;
  if (wake_ == -1 || epoll_ctl(epoll_, EPOLL_CTL_ADD, wake_, &ev) == -1) {
    const int e = errno;
    if (wake_ != -1) close(wake_);
    close(epoll_);
    throw std::system_error(e, std::system_category(), "eventfd");
  }
}

EpollReactor::~EpollReactor() {
  shutdown();
  close(wake_);
  close(epoll_);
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
  epoll_ctl(epoll_, others != 0 ? EPOLL_CTL_MOD : EPOLL_CTL_DEL, fd, &ev);
}

int EpollReactor::wait(int64_t timeout_ns) {
  std::array<struct epoll_event, kMaxEvents> events; // NOLINT(cppcoreguidelines-pro-type-member-init)
  int n = -1;
  bool waited = false;
#ifdef SYS_epoll_pwait2
  if (nanoseconds_ && timeout_ns > 0) {
    struct {
      int64_t sec, nsec;
    } const ts{.sec = timeout_ns / 1'000'000'000, .nsec = timeout_ns % 1'000'000'000};
    n = static_cast<int>(syscall(SYS_epoll_pwait2, epoll_, events.data(), kMaxEvents, &ts, nullptr, 0));
    // Not there if the kernel is older, or in a sandbox that does not know the call.
    nanoseconds_ = n != -1 || (errno != ENOSYS && errno != EPERM);
    waited = nanoseconds_;
  }
#endif
  if (!waited) {
    const int64_t ms = timeout_ns < 0 ? -1 : (timeout_ns + 999'999) / 1'000'000;
    n = epoll_wait(epoll_, events.data(), kMaxEvents,
                   static_cast<int>(std::min<int64_t>(ms, std::numeric_limits<int>::max())));
  }
  if (n < 0) return errno;
  for (int i = 0; i < n; ++i) {
    const auto &[flags, data] = events[static_cast<size_t>(i)];
    if (data.u64 == 0) continue; // a wake-up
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
  return 0;
}

void EpollReactor::wake() noexcept {
  const uint64_t one = 1;
  [[maybe_unused]] const ssize_t n = write(wake_, &one, sizeof(one));
}

} // namespace qbuem
