#pragma once
// The part of io_uring that IOUringReactor needs, by the system calls themselves: rings, entries, buffers.
// See io_uring(7), io_uring_setup(2), io_uring_enter(2) and io_uring_register(2). One thread at a time, except where the
// kernel is the other side. Everything returns 0 or more, or -errno.

#include <algorithm>
#include <bit>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <linux/io_uring.h>
#include <linux/time_types.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <unistd.h>

namespace qbuem::uring {

/// Buffers of which the kernel takes one when something arrives. The first entry's `resv` is where the kernel reads the tail:
/// `io_uring_buf_ring` says the same, but in C++ its layout is wrong with the headers of some kernels.
struct Buffers {
  io_uring_buf *entries = nullptr;
  uint16_t count = 0; // 32768 fit
  uint16_t tail = 0;

  /// The kernel sees it after publish().
  void add(void *memory, uint32_t size, uint16_t id) noexcept {
    io_uring_buf &b = entries[tail++ & (count - 1)];
    b.addr = reinterpret_cast<uintptr_t>(memory); // NOLINT(performance-no-int-to-ptr)
    b.len = size;
    b.bid = id;
  }
  void publish() noexcept { __atomic_store_n(&entries[0].resv, tail, __ATOMIC_RELEASE); }
  [[nodiscard]] size_t bytes() const noexcept { return count * sizeof(io_uring_buf); }
};

class Ring {
public:
  Ring() = default;
  Ring(const Ring &) = delete;
  Ring &operator=(const Ring &) = delete;
  ~Ring() { close(); }

  int open(unsigned entries, unsigned flags) noexcept {
    io_uring_params p{};
    p.flags = flags;
    const auto fd = static_cast<int>(syscall(__NR_io_uring_setup, entries, &p));
    if (fd < 0) return -errno;
    fd_ = fd;
    // Both have been in every kernel since 5.11, and polls that stay came with 5.13.
    if ((p.features & IORING_FEAT_SINGLE_MMAP) == 0 || (p.features & IORING_FEAT_EXT_ARG) == 0) return give_up(ENOSYS);
    rings_size_ = std::max<size_t>(p.sq_off.array + p.sq_entries * sizeof(unsigned), p.cq_off.cqes + p.cq_entries * sizeof(io_uring_cqe));
    sqes_size_ = p.sq_entries * sizeof(io_uring_sqe);
    void *rings = mmap(nullptr, rings_size_, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE, fd_, IORING_OFF_SQ_RING);
    if (rings == MAP_FAILED) return give_up(errno);
    rings_ = static_cast<std::byte *>(rings);
    void *sqes = mmap(nullptr, sqes_size_, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE, fd_, IORING_OFF_SQES);
    if (sqes == MAP_FAILED) return give_up(errno);
    sqes_ = static_cast<io_uring_sqe *>(sqes);
    sq_head_ = at(p.sq_off.head);
    sq_tail_ = at(p.sq_off.tail);
    sq_entries_ = p.sq_entries;
    cq_head_ = at(p.cq_off.head);
    cq_tail_ = at(p.cq_off.tail);
    cq_mask_ = *at(p.cq_off.ring_mask);
    cqes_ = reinterpret_cast<io_uring_cqe *>(rings_ + p.cq_off.cqes);
    for (unsigned i = 0; i < sq_entries_; ++i) at(p.sq_off.array)[i] = i; // entry i always in place i
    tail_ = *sq_tail_;
    return 0;
  }

  void close() noexcept {
    if (sqes_ != nullptr) munmap(sqes_, sqes_size_);
    if (rings_ != nullptr) munmap(rings_, rings_size_);
    if (fd_ != -1) ::close(fd_);
    sqes_ = nullptr;
    rings_ = nullptr;
    fd_ = -1;
  }

  [[nodiscard]] bool is_open() const noexcept { return fd_ != -1; }

  int enable() const noexcept { return control(IORING_REGISTER_ENABLE_RINGS, nullptr, 0); }

  /// An empty entry, or null if the queue is full: submit() then.
  io_uring_sqe *entry() noexcept {
    if (tail_ - __atomic_load_n(sq_head_, __ATOMIC_ACQUIRE) >= sq_entries_) return nullptr;
    io_uring_sqe *e = &sqes_[tail_++ & (sq_entries_ - 1)];
    std::memset(e, 0, sizeof *e);
    return e;
  }

  int submit() noexcept { return enter(0, 0, nullptr, 0); }
  /// And take what has finished, without waiting.
  int submit_and_look() noexcept { return enter(0, IORING_ENTER_GETEVENTS, nullptr, 0); }
  /// And wait until something has finished: for so long (-ETIME), or without a limit if it is null.
  int submit_and_wait(const __kernel_timespec *limit) noexcept {
    io_uring_getevents_arg arg{};
    arg.sigmask_sz = kSignals / 8;
    arg.ts = reinterpret_cast<uintptr_t>(limit);
    return enter(1, IORING_ENTER_GETEVENTS | IORING_ENTER_EXT_ARG, &arg, sizeof arg);
  }

  /// Calls f(const io_uring_cqe &) for up to `most` that have finished, and returns how many.
  template <typename F>
  unsigned completions(unsigned most, F &&f) {
    const unsigned head = *cq_head_;
    const unsigned n = std::min(__atomic_load_n(cq_tail_, __ATOMIC_ACQUIRE) - head, most);
    for (unsigned i = 0; i < n; ++i) f(static_cast<const io_uring_cqe &>(cqes_[(head + i) & cq_mask_]));
    __atomic_store_n(cq_head_, head + n, __ATOMIC_RELEASE);
    return n;
  }

  int register_memory(const iovec *v, unsigned n) const noexcept { return control(IORING_REGISTER_BUFFERS, v, n); }
  int unregister_memory() const noexcept { return control(IORING_UNREGISTER_BUFFERS, nullptr, 0); }

  int make_buffers(Buffers &b, uint16_t count, uint16_t group) const noexcept {
    b = {.entries = nullptr, .count = count, .tail = 0};
    void *m = mmap(nullptr, b.bytes(), PROT_READ | PROT_WRITE, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
    if (m == MAP_FAILED) return -errno;
    io_uring_buf_reg r{};
    r.ring_addr = reinterpret_cast<uintptr_t>(m);
    r.ring_entries = count;
    r.bgid = group;
    if (const int rc = control(IORING_REGISTER_PBUF_RING, &r, 1); rc < 0) {
      munmap(m, b.bytes());
      return rc;
    }
    b.entries = static_cast<io_uring_buf *>(m);
    return 0;
  }
  void free_buffers(Buffers &b, uint16_t group) const noexcept {
    if (b.entries == nullptr) return;
    io_uring_buf_reg r{};
    r.bgid = group;
    control(IORING_UNREGISTER_PBUF_RING, &r, 1);
    munmap(b.entries, b.bytes());
    b.entries = nullptr;
  }

private:
  static constexpr unsigned kSignals = 64; // what the kernel calls _NSIG, where it is 64

  int control(unsigned what, const void *arg, unsigned n) const noexcept {
    const auto rc = static_cast<int>(syscall(__NR_io_uring_register, fd_, what, arg, n));
    return rc < 0 ? -errno : rc;
  }
  int enter(unsigned wait_for, unsigned flags, const void *arg, size_t size) noexcept {
    __atomic_store_n(sq_tail_, tail_, __ATOMIC_RELEASE);
    const unsigned waiting = tail_ - __atomic_load_n(sq_head_, __ATOMIC_ACQUIRE);
    const auto rc = static_cast<int>(syscall(__NR_io_uring_enter, fd_, waiting, wait_for, flags, arg, size));
    return rc < 0 ? -errno : rc;
  }
  unsigned *at(unsigned offset) const noexcept { return reinterpret_cast<unsigned *>(rings_ + offset); }
  int give_up(int e) noexcept {
    close();
    return -e;
  }

  int fd_ = -1;
  std::byte *rings_ = nullptr;
  size_t rings_size_ = 0;
  io_uring_sqe *sqes_ = nullptr;
  size_t sqes_size_ = 0;
  unsigned *sq_head_ = nullptr;
  unsigned *sq_tail_ = nullptr;
  unsigned sq_entries_ = 0;
  unsigned tail_ = 0; // of the entries given out; the kernel learns of them in enter()
  unsigned *cq_head_ = nullptr;
  unsigned *cq_tail_ = nullptr;
  unsigned cq_mask_ = 0;
  io_uring_cqe *cqes_ = nullptr;
};

// ── What an entry asks for ───────────────────────────────────────────────────

inline void poll(io_uring_sqe *e, int fd, uint32_t events, bool stays) noexcept {
  if constexpr (std::endian::native == std::endian::big) events = std::rotl(events, 16);
  e->opcode = IORING_OP_POLL_ADD;
  e->fd = fd;
  e->poll32_events = events;
  e->len = stays ? IORING_POLL_ADD_MULTI : 0;
}
inline void end_poll(io_uring_sqe *e, uint64_t user_data) noexcept {
  e->opcode = IORING_OP_POLL_REMOVE;
  e->fd = -1;
  e->addr = user_data;
}
inline void transfer(io_uring_sqe *e, uint8_t opcode, int fd, const void *memory, size_t size, uint64_t offset) noexcept {
  e->opcode = opcode;
  e->fd = fd;
  e->addr = reinterpret_cast<uintptr_t>(memory);
  e->len = static_cast<uint32_t>(size);
  e->off = offset;
}

} // namespace qbuem::uring
