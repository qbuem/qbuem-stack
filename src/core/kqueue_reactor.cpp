#include <qbuem/core/exact_sleep.hpp>
#include <qbuem/core/kqueue_reactor.hpp>

#include <algorithm>
#include <cerrno>
#include <fcntl.h>
#include <stdexcept>
#include <unistd.h>
#include <utility>

namespace qbuem {

namespace {
uint64_t tag(int fd, uint32_t generation) noexcept {
  return uint64_t{generation} << 32 | static_cast<uint32_t>(fd);
}
short filter_of(bool read) noexcept { return read ? EVFILT_READ : EVFILT_WRITE; }
} // namespace

KqueueReactor::KqueueReactor() : ReactorBase(/*keeps_interest=*/true), kq_(kqueue()) {
  if (kq_ == -1) throw std::system_error(errno, std::system_category(), "kqueue");
  (void)fcntl(kq_, F_SETFD, FD_CLOEXEC);
  kevent64_s ev{};
  EV_SET64(&ev, 0, EVFILT_USER, EV_ADD | EV_CLEAR, 0, 0, 0, 0, 0);
  if (kevent64(kq_, &ev, 1, nullptr, 0, 0, nullptr) == -1) {
    const int e = errno;
    close(kq_);
    throw std::system_error(e, std::system_category(), "kevent");
  }
  changes_.reserve(kMaxEvents);
}

KqueueReactor::~KqueueReactor() {
  shutdown();
  KqueueReactor::close_all();
}

void KqueueReactor::close_all() noexcept {
  if (kq_ >= 0) close(std::exchange(kq_, -1));
}

std::error_code KqueueReactor::arm(const Request &r, uint8_t & /*changed*/) {
  kevent64_s ev{};
  EV_SET64(&ev, r.fd, filter_of(r.side == kRead), EV_ADD | EV_CLEAR, 0, 0, tag(r.fd, r.generation), 0, 0);
  try {
    changes_.push_back(ev);
  } catch (const std::bad_alloc &) {
    return std::make_error_code(std::errc::not_enough_memory);
  }
  return {};
}

void KqueueReactor::disarm(int fd, Side side, uint8_t /*others*/, uint32_t /*generation*/) {
  kevent64_s ev{};
  EV_SET64(&ev, fd, filter_of(side == kRead), EV_DELETE, 0, 0, 0, 0, 0);
  try {
    changes_.push_back(ev);
  } catch (const std::bad_alloc &) {
    // Now, then. If the kernel has yet to be asked to watch it, the first event will find nobody and end that.
    kevent64(kq_, &ev, 1, nullptr, 0, 0, nullptr);
  }
}

void KqueueReactor::add(const kevent64_s &e) noexcept {
  if (e.filter == EVFILT_TIMER) alarm_ = 0;
  if (e.udata == 0) return; // a wake-up, a timer or a deletion
  if ((e.flags & EV_ERROR) != 0 && e.data == 0) return;
  const uint64_t t = e.udata;
  add_event({.fd = static_cast<int>(static_cast<uint32_t>(t)),
             .generation = static_cast<uint32_t>(t >> 32),
             .sides = e.filter == EVFILT_READ ? kRead : kWrite,
             .forced = (e.flags & EV_ERROR) != 0,
             .ended = (e.flags & EV_EOF) != 0});
}

int KqueueReactor::wait(int64_t timeout_ns) {
  // Failed changes come back as events. Without room for them the kernel would skip the rest.
  const auto apply_first = [this](size_t n) {
    for (size_t i = 0; i < n; ++i) changes_[i].flags |= EV_RECEIPT;
    const int got = kevent64(kq_, changes_.data(), static_cast<int>(n), buffer_.data(), static_cast<int>(n), 0, nullptr);
    for (int i = 0; i < got; ++i) {
      if (buffer_[static_cast<size_t>(i)].data == 0) continue;
      const kevent64_s &e = buffer_[static_cast<size_t>(i)];
      if (e.udata == 0) continue;
      const uint64_t t = e.udata;
      inject_event({.fd = static_cast<int>(static_cast<uint32_t>(t)),
                    .generation = static_cast<uint32_t>(t >> 32),
                    .sides = e.filter == EVFILT_READ ? kRead : kWrite,
                    .forced = true});
      timeout_now_ = true;
    }
    changes_.erase(changes_.begin(), changes_.begin() + static_cast<std::ptrdiff_t>(n));
  };
  timeout_now_ = false;
  while (changes_.size() >= kMaxEvents) apply_first(kMaxEvents);
  if (timeout_now_) timeout_ns = 0;

  // The timeout of the call may be late by a quarter of its length, a timer of this kind is not.
  // It stays in the kernel, so it need not be set again as long as the first to expire is the same.
  if (timeout_ns > 0) {
    const uint64_t at = detail::mach_time_in(timeout_ns);
    static const uint64_t near = detail::mach_time_in(1'000) - detail::mach_time_in(0);
    if (alarm_ == 0 || at + near < alarm_ || alarm_ + near < at) {
      changes_.push_back(detail::critical_timer(at));
      alarm_ = at;
    }
  }
  const struct timespec none{};
  // Without the flag a call with a timeout of zero gives the processor away: 12 us instead of 0.2.
  const int n = kevent64(kq_, changes_.data(), static_cast<int>(changes_.size()), buffer_.data(),
                         static_cast<int>(kMaxEvents), timeout_ns == 0 ? KEVENT_FLAG_IMMEDIATE : 0,
                         timeout_ns == 0 ? &none : nullptr);
  const int e = errno;
  changes_.clear(); // applied even if the wait was interrupted
  if (n < 0) return e;
  for (int i = 0; i < n; ++i) add(buffer_[static_cast<size_t>(i)]);
  return 0;
}

void KqueueReactor::wake() noexcept {
  kevent64_s ev{};
  EV_SET64(&ev, 0, EVFILT_USER, 0, NOTE_TRIGGER, 0, 0, 0, 0);
  kevent64(kq_, &ev, 1, nullptr, 0, 0, nullptr);
}

} // namespace qbuem
