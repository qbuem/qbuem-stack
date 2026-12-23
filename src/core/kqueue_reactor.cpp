#include <qbuem/core/kqueue_reactor.hpp>

#include <algorithm>
#include <cerrno>
#include <fcntl.h>
#include <stdexcept>
#include <unistd.h>

namespace qbuem {

namespace {
void *tag(int fd, uint32_t generation) noexcept {
  static_assert(sizeof(void *) == 8);
  return reinterpret_cast<void *>(uint64_t{generation} << 32 | static_cast<uint32_t>(fd)); // NOLINT
}
short filter_of(bool read) noexcept { return read ? EVFILT_READ : EVFILT_WRITE; }
} // namespace

KqueueReactor::KqueueReactor() : ReactorBase(/*keeps_interest=*/true), kq_(kqueue()) {
  if (kq_ == -1) throw std::system_error(errno, std::system_category(), "kqueue");
  (void)fcntl(kq_, F_SETFD, FD_CLOEXEC);
  struct kevent ev{};
  EV_SET(&ev, 0, EVFILT_USER, EV_ADD | EV_CLEAR, 0, 0, nullptr);
  if (kevent(kq_, &ev, 1, nullptr, 0, nullptr) == -1) {
    const int e = errno;
    close(kq_);
    throw std::system_error(e, std::system_category(), "kevent");
  }
  changes_.reserve(kMaxEvents);
}

KqueueReactor::~KqueueReactor() {
  shutdown();
  close(kq_);
}

std::error_code KqueueReactor::arm(int fd, Side side, uint8_t /*others*/, bool /*known*/,
                                   uint32_t generation, uint8_t & /*changed*/) {
  struct kevent ev{};
  EV_SET(&ev, fd, filter_of(side == kRead), EV_ADD | EV_CLEAR, 0, 0, tag(fd, generation));
  changes_.push_back(ev);
  return {};
}

void KqueueReactor::disarm(int fd, Side side, uint8_t /*others*/, uint32_t /*generation*/) {
  struct kevent ev{};
  EV_SET(&ev, fd, filter_of(side == kRead), EV_DELETE, 0, 0, nullptr);
  changes_.push_back(ev);
}

void KqueueReactor::add(const struct kevent &e) noexcept {
  if (e.udata == nullptr) return; // a wake-up, or a deletion
  if ((e.flags & EV_ERROR) != 0 && e.data == 0) return;
  const auto t = reinterpret_cast<uint64_t>(e.udata); // NOLINT
  add_event({.fd = static_cast<int>(static_cast<uint32_t>(t)),
             .generation = static_cast<uint32_t>(t >> 32),
             .sides = e.filter == EVFILT_READ ? kRead : kWrite,
             .forced = (e.flags & EV_ERROR) != 0});
}

int KqueueReactor::wait(int64_t timeout_ns) {
  // Failed changes come back as events. Without room for them the kernel would skip the rest.
  const auto apply_first = [this](size_t n) {
    for (size_t i = 0; i < n; ++i) changes_[i].flags |= EV_RECEIPT;
    const int got = kevent(kq_, changes_.data(), static_cast<int>(n), buffer_.data(), static_cast<int>(n), nullptr);
    for (int i = 0; i < got; ++i) {
      if (buffer_[static_cast<size_t>(i)].data == 0) continue;
      const struct kevent &e = buffer_[static_cast<size_t>(i)];
      if (e.udata == nullptr) continue;
      const auto t = reinterpret_cast<uint64_t>(e.udata); // NOLINT
      inject_event({.fd = static_cast<int>(static_cast<uint32_t>(t)),
                    .generation = static_cast<uint32_t>(t >> 32),
                    .sides = e.filter == EVFILT_READ ? kRead : kWrite,
                    .forced = true});
      timeout_now_ = true;
    }
    changes_.erase(changes_.begin(), changes_.begin() + static_cast<std::ptrdiff_t>(n));
  };
  timeout_now_ = false;
  while (changes_.size() > kMaxEvents) apply_first(kMaxEvents);
  if (timeout_now_) timeout_ns = 0;

  struct timespec ts{};
  if (timeout_ns > 0) {
    ts.tv_sec = static_cast<time_t>(timeout_ns / 1'000'000'000);
    ts.tv_nsec = static_cast<long>(timeout_ns % 1'000'000'000);
  }
  const int n = kevent(kq_, changes_.data(), static_cast<int>(changes_.size()), buffer_.data(),
                       static_cast<int>(kMaxEvents), timeout_ns < 0 ? nullptr : &ts);
  const int e = errno;
  changes_.clear(); // applied even if the wait was interrupted
  if (n < 0) return e;
  for (int i = 0; i < n; ++i) add(buffer_[static_cast<size_t>(i)]);
  return 0;
}

void KqueueReactor::wake() noexcept {
  struct kevent ev{};
  EV_SET(&ev, 0, EVFILT_USER, 0, NOTE_TRIGGER, 0, nullptr);
  kevent(kq_, &ev, 1, nullptr, 0, nullptr);
}

} // namespace qbuem
