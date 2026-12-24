#include <qbuem/core/io_uring_reactor.hpp>

#include <algorithm>
#include <atomic>
#include <bit>
#include <cerrno>
#include <liburing.h>
#include <limits>
#include <poll.h>
#include <sys/eventfd.h>
#include <unistd.h>
#include <unordered_map>
#include <vector>

#if defined(__SANITIZE_THREAD__)
#  define QBUEM_TSAN 1
#elif defined(__has_feature)
#  if __has_feature(thread_sanitizer)
#    define QBUEM_TSAN 1
#  endif
#endif
#ifdef QBUEM_TSAN
#  include <sanitizer/tsan_interface.h>
#endif

namespace qbuem {

namespace {

// liburing maps memory without the C library, so TSan does not see that a new ring at the address of an old one is
// something else. These tell it that the old one ended first.
#ifdef QBUEM_TSAN
char g_rings; // NOLINT(cppcoreguidelines-avoid-non-const-global-variables)
void before_unmapping() noexcept { __tsan_release(&g_rings); }
void after_mapping() noexcept { __tsan_acquire(&g_rings); }
#else
void before_unmapping() noexcept {}
void after_mapping() noexcept {}
#endif

// user_data of a poll: generation, side and fd. The generations 0 and kOther are never used for one.
constexpr uint32_t kOther = std::numeric_limits<uint32_t>::max();
constexpr uint32_t kWriteBit = 1U << 31;
constexpr uint32_t kRemoveBit = 1U << 30; // the removal of that poll. No system has so many fds
constexpr uint64_t kWake = 1;

constexpr uint64_t poll_tag(int fd, bool read, uint32_t generation) noexcept {
  return uint64_t{generation} << 32 | (read ? 0U : kWriteBit) | static_cast<uint32_t>(fd);
}
constexpr uint64_t other_tag(uint32_t index) noexcept { return uint64_t{kOther} << 32 | index; }

// Unlike std::thread::id this is not used again for a later thread.
uint64_t this_thread_number() noexcept {
  static std::atomic<uint64_t> last{0};
  thread_local const uint64_t number = ++last;
  return number;
}

std::unexpected<std::error_code> failure(int e) { return std::unexpected(std::error_code(e, std::system_category())); }

} // namespace

struct IOUringReactor::Impl {
  struct Poll {
    uint64_t tag;
    bool add;
    bool multishot = false;
  };
  struct Transfer { // read_fixed(), write_fixed(), recv_buffered()
    EventCallback done;
    BufferCallback received;
    uint16_t group = 0;
    uint32_t ring_number = 0; // a group may be registered again
  };
  struct Completion {
    uint32_t index;
    int result;
    uint32_t flags;
  };
  struct BufferRing {
    io_uring_buf_ring *ring = nullptr;
    size_t size = 0;
    size_t count = 0;
    uint32_t number = 0;
    std::unique_ptr<std::byte[]> memory; // NOLINT(modernize-avoid-c-arrays)
    std::vector<bool> lent; // to callbacks, until they give them back

    void add(uint16_t id, int place) noexcept {
      io_uring_buf_ring_add(ring, memory.get() + id * size, static_cast<unsigned>(size), id,
                            io_uring_buf_ring_mask(static_cast<uint32_t>(count)), place);
    }
  };

  io_uring ring{};
  bool created = false;
  bool enabled = true;
  bool one_thread = false; // the kernel takes calls only from the thread that enabled the ring
  uint64_t owner = 0;
  int wake_fd = -1;
  bool wake_armed = false;
  std::vector<Poll> polls; // asked for since the last wait
  detail::Slab<Transfer> transfers;
  std::vector<Completion> finished; // their callbacks have not run yet
  size_t next_finished = 0;
  std::unordered_map<uint16_t, BufferRing> buffers;
  uint32_t last_ring_number = 0;
  std::vector<iovec> fixed_buffers;

  io_uring_sqe *sqe() noexcept {
    io_uring_sqe *e = io_uring_get_sqe(&ring);
    if (e == nullptr && enable() == 0 && io_uring_submit(&ring) >= 0) e = io_uring_get_sqe(&ring);
    return e;
  }

  // A queue entry for a transfer and its index, or null. An entry must not be left unused.
  std::pair<io_uring_sqe *, uint32_t> transfer() noexcept {
    const uint32_t i = transfers.allocate();
    if (i == detail::Slab<Transfer>::kNone) return {nullptr, i};
    io_uring_sqe *e = sqe();
    if (e == nullptr) transfers.free(i);
    return {e, i};
  }

  int enable() noexcept {
    if (enabled) return 0;
    const int rc = io_uring_enable_rings(&ring);
    enabled = rc == 0;
    return -rc;
  }

  // Submits as often as the queue is full. False only if the kernel refuses to take more.
  bool flush_polls() {
    if (!wake_armed) {
      io_uring_sqe *e = sqe();
      if (e == nullptr) return false;
      io_uring_prep_poll_multishot(e, wake_fd, POLLIN);
      io_uring_sqe_set_data64(e, kWake);
      wake_armed = true;
    }
    size_t done = 0;
    for (; done < polls.size(); ++done) {
      io_uring_sqe *e = sqe();
      if (e == nullptr) break;
      const auto [tag, add, multishot] = polls[done];
      if (add) {
        const auto low = static_cast<uint32_t>(tag);
        const int fd = static_cast<int>(low & ~kWriteBit);
        const unsigned events = (low & kWriteBit) != 0 ? POLLOUT : POLLIN | POLLRDHUP;
        if (multishot) io_uring_prep_poll_multishot(e, fd, events);
        else io_uring_prep_poll_add(e, fd, events);
        io_uring_sqe_set_data64(e, tag);
      } else {
        io_uring_prep_poll_remove(e, tag);
        io_uring_sqe_set_data64(e, tag | kRemoveBit);
      }
    }
    polls.erase(polls.begin(), polls.begin() + static_cast<std::ptrdiff_t>(done));
    return polls.empty();
  }

  void finish(const Completion &c) {
    Transfer t = std::move(transfers[c.index]);
    transfers.free(c.index);
    if (t.done) {
      t.done(c.result);
    } else if (t.received) {
      const auto it = buffers.find(t.group);
      const auto id = static_cast<uint16_t>(c.flags >> IORING_CQE_BUFFER_SHIFT);
      if ((c.flags & IORING_CQE_F_BUFFER) == 0) {
        t.received(c.result, 0, nullptr);
      } else if (it == buffers.end() || it->second.number != t.ring_number) {
        t.received(-ECANCELED, 0, nullptr); // unregistered in the meantime, and the bytes with it
      } else if (c.result <= 0) {
        give_back(it->second, id);
        t.received(c.result, 0, nullptr);
      } else {
        it->second.lent[id] = true;
        t.received(c.result, id, it->second.memory.get() + id * it->second.size);
      }
    }
  }

  static void give_back(BufferRing &b, uint16_t id) noexcept {
    b.add(id, 0);
    io_uring_buf_ring_advance(b.ring, 1);
  }

  void release(uint16_t group, BufferRing &b) noexcept {
    if (b.ring != nullptr) io_uring_free_buf_ring(&ring, b.ring, static_cast<unsigned>(b.count), group);
    b.ring = nullptr;
  }

  int create() noexcept {
    int rc = -EINVAL;
#if defined(IORING_SETUP_SINGLE_ISSUER) && defined(IORING_SETUP_DEFER_TASKRUN)
    // Completions are handled when we ask for them and not by interrupting the thread (6.1).
    // R_DISABLED: the ring belongs to the thread that enables it, which may not be this one.
    rc = io_uring_queue_init(QUEUE_DEPTH, &ring,
                             IORING_SETUP_SINGLE_ISSUER | IORING_SETUP_DEFER_TASKRUN | IORING_SETUP_R_DISABLED);
    enabled = rc != 0;
    one_thread = rc == 0;
#endif
    if (rc == -EINVAL) rc = io_uring_queue_init(QUEUE_DEPTH, &ring, 0);
    created = rc == 0;
    after_mapping();
    return -rc;
  }

  void destroy() noexcept {
    before_unmapping();
    for (auto &[group, b] : buffers) release(group, b);
    if (created) io_uring_queue_exit(&ring);
    created = false;
    wake_armed = false;
    polls.clear();
  }

  int provide(uint16_t group, BufferRing &b) noexcept {
    int rc = 0;
    b.ring = io_uring_setup_buf_ring(&ring, static_cast<unsigned>(b.count), group, 0, &rc);
    if (b.ring == nullptr) return -rc;
    int n = 0;
    for (size_t i = 0; i < b.count; ++i)
      if (!b.lent[i]) b.add(static_cast<uint16_t>(i), n++);
    io_uring_buf_ring_advance(b.ring, n);
    return 0;
  }

  int register_fixed() noexcept {
    return fixed_buffers.empty()
               ? 0
               : -io_uring_register_buffers(&ring, fixed_buffers.data(), static_cast<unsigned>(fixed_buffers.size()));
  }

  /// Another thread runs the loop now. It needs a ring of its own.
  int move_here() {
    destroy();
    if (const int e = create(); e != 0) return e;
    for (auto &[group, b] : buffers)
      if (const int e = provide(group, b); e != 0) return e;
    return register_fixed();
  }

  ~Impl() {
    destroy();
    if (wake_fd != -1) close(wake_fd);
  }
};

IOUringReactor::IOUringReactor() : ReactorBase(/*keeps_interest=*/false) {
  auto impl = std::make_unique<Impl>();
  if (const int e = impl->create(); e != 0) throw std::system_error(e, std::system_category(), "io_uring_queue_init");
  impl->wake_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
  if (impl->wake_fd == -1) throw std::system_error(errno, std::system_category(), "eventfd");
  impl_ = std::move(impl);
}

IOUringReactor::~IOUringReactor() { shutdown(); }

std::error_code IOUringReactor::arm(const Request &r, uint8_t & /*changed*/) {
  // Awaiters wait once. Ending a multishot poll for each of them would cost more than the wait.
  impl_->polls.push_back({.tag = poll_tag(r.fd, r.side == kRead, r.generation), .add = true, .multishot = r.repeated});
  return {};
}

void IOUringReactor::disarm(int fd, Side side, uint8_t /*others*/, uint32_t generation) {
  const uint64_t tag = poll_tag(fd, side == kRead, generation);
  // Often it was asked for in this very round.
  if (!impl_->polls.empty() && impl_->polls.back().add && impl_->polls.back().tag == tag) impl_->polls.pop_back();
  else impl_->polls.push_back({.tag = tag, .add = false});
}

int IOUringReactor::wait(int64_t timeout_ns) {
  ++looks_;
  io_uring *ring = &impl_->ring;
  if (const uint64_t self = this_thread_number(); impl_->owner != self) {
    if (impl_->one_thread && impl_->owner != 0) {
      if (const int e = impl_->move_here(); e != 0) return e;
      arm_all_again();
      // Reads and writes that were under way went with the old ring.
      for (uint32_t i = 0; i < impl_->transfers.capacity(); ++i)
        if (impl_->transfers.used(i) && std::ranges::find(impl_->finished, i, &Impl::Completion::index) == impl_->finished.end())
          impl_->finished.push_back({.index = i, .result = -ECANCELED, .flags = 0});
    }
    impl_->owner = self;
  }
  if (const int e = impl_->enable(); e != 0) return e;
  if (!impl_->flush_polls() || !impl_->finished.empty()) timeout_ns = 0;

  io_uring_cqe *cqe = nullptr;
  int rc = 0;
  if (timeout_ns == 0) {
    rc = io_uring_submit_and_get_events(ring);
  } else {
    __kernel_timespec ts{.tv_sec = timeout_ns / 1'000'000'000, .tv_nsec = timeout_ns % 1'000'000'000};
    rc = io_uring_submit_and_wait_timeout(ring, &cqe, 1, timeout_ns < 0 ? nullptr : &ts, nullptr);
  }
  // EBUSY and EAGAIN: completions must be taken first, which happens now.
  if (rc < 0 && rc != -ETIME && rc != -EINTR && rc != -EBUSY && rc != -EAGAIN) return -rc;

  unsigned head = 0;
  unsigned seen = 0;
  io_uring_for_each_cqe(ring, head, cqe) {
    if (seen == kMaxEvents) break;
    ++seen;
    const uint64_t tag = cqe->user_data;
    const bool more = (cqe->flags & IORING_CQE_F_MORE) != 0;
    const auto low = static_cast<uint32_t>(tag);
    const auto generation = static_cast<uint32_t>(tag >> 32);
    if (tag == kWake) {
      impl_->wake_armed = more;
    } else if (generation == kOther) {
      impl_->finished.push_back({.index = low, .result = cqe->res, .flags = cqe->flags});
    } else if ((low & kRemoveBit) != 0) {
      // Something happened to the fd at that moment, and the poll has stayed. It would for ever,
      // and with it the file, also after close().
      if (cqe->res == -EALREADY) impl_->polls.push_back({.tag = tag & ~uint64_t{kRemoveBit}, .add = false});
    } else if (cqe->res != -ECANCELED) {
      add_event({.fd = static_cast<int>(low & ~kWriteBit),
                 .generation = generation,
                 .sides = (low & kWriteBit) != 0 ? kWrite : kRead,
                 .forced = cqe->res < 0,
                 .ended = cqe->res < 0 || (cqe->res & (POLLRDHUP | POLLHUP | POLLERR)) != 0,
                 .rearm = cqe->res >= 0 && !more});
    }
  }
  io_uring_cq_advance(ring, seen);
  has_finished_ = !impl_->finished.empty();
  return rc == -EINTR && seen == 0 ? EINTR : 0;
}

int IOUringReactor::run_finished() {
  int n = 0;
  while (impl_->next_finished < impl_->finished.size()) { // one may throw: the others come in the next round
    ++n;
    impl_->finish(impl_->finished[impl_->next_finished++]);
  }
  impl_->finished.clear();
  impl_->next_finished = 0;
  has_finished_ = false;
  return n;
}

void IOUringReactor::wake() noexcept {
  const uint64_t one = 1;
  [[maybe_unused]] const ssize_t n = write(impl_->wake_fd, &one, sizeof(one));
}

// ─── Registered buffers ──────────────────────────────────────────────────────

Result<void> IOUringReactor::register_fixed_buffers(std::span<const iovec> iovecs) {
  const int rc = io_uring_register_buffers(&impl_->ring, iovecs.data(), static_cast<unsigned>(iovecs.size()));
  if (rc < 0) return failure(-rc);
  impl_->fixed_buffers.assign(iovecs.begin(), iovecs.end());
  return {};
}

void IOUringReactor::unregister_fixed_buffers() noexcept {
  if (!impl_->fixed_buffers.empty()) io_uring_unregister_buffers(&impl_->ring);
  impl_->fixed_buffers.clear();
}

size_t IOUringReactor::fixed_buffer_count() const noexcept { return impl_->fixed_buffers.size(); }

Result<void> IOUringReactor::read_fixed(int fd, int buf_idx, std::span<std::byte> buf, int64_t file_offset,
                                        EventCallback callback) {
  const auto [e, i] = impl_->transfer();
  if (e == nullptr) return failure(EAGAIN);
  impl_->transfers[i].done = std::move(callback);
  io_uring_prep_read_fixed(e, fd, buf.data(), static_cast<unsigned>(buf.size()),
                           static_cast<uint64_t>(file_offset), buf_idx);
  io_uring_sqe_set_data64(e, other_tag(i));
  return {};
}

Result<void> IOUringReactor::write_fixed(int fd, int buf_idx, std::span<const std::byte> buf,
                                         int64_t file_offset, EventCallback callback) {
  const auto [e, i] = impl_->transfer();
  if (e == nullptr) return failure(EAGAIN);
  impl_->transfers[i].done = std::move(callback);
  io_uring_prep_write_fixed(e, fd, buf.data(), static_cast<unsigned>(buf.size()),
                            static_cast<uint64_t>(file_offset), buf_idx);
  io_uring_sqe_set_data64(e, other_tag(i));
  return {};
}

Result<void> IOUringReactor::register_buf_ring(uint16_t bgid, size_t buf_size, size_t buf_count) {
  if (impl_->buffers.contains(bgid)) return failure(EEXIST);
  if (buf_size == 0 || buf_size > std::numeric_limits<uint32_t>::max() || !std::has_single_bit(buf_count) || buf_count > 32768) return failure(EINVAL);
  Impl::BufferRing b;
  b.size = buf_size;
  b.count = buf_count;
  b.number = ++impl_->last_ring_number;
  b.lent.resize(buf_count);
  b.memory = std::make_unique_for_overwrite<std::byte[]>(buf_size * buf_count); // NOLINT(modernize-avoid-c-arrays)
  if (const int e = impl_->provide(bgid, b); e != 0) return failure(e);
  impl_->buffers.emplace(bgid, std::move(b));
  return {};
}

void IOUringReactor::unregister_buf_ring(uint16_t bgid) noexcept {
  const auto it = impl_->buffers.find(bgid);
  if (it == impl_->buffers.end()) return;
  impl_->release(bgid, it->second);
  impl_->buffers.erase(it);
}

Result<void> IOUringReactor::recv_buffered(int fd, uint16_t bgid, BufferCallback callback) {
  const auto it = impl_->buffers.find(bgid);
  if (it == impl_->buffers.end()) return failure(EINVAL);
  const auto [e, i] = impl_->transfer();
  if (e == nullptr) return failure(EAGAIN);
  impl_->transfers[i].received = std::move(callback);
  impl_->transfers[i].group = bgid;
  impl_->transfers[i].ring_number = it->second.number;
  io_uring_prep_recv(e, fd, nullptr, it->second.size, 0);
  e->flags |= IOSQE_BUFFER_SELECT;
  e->buf_group = bgid;
  io_uring_sqe_set_data64(e, other_tag(i));
  return {};
}

void IOUringReactor::return_buf_to_ring(uint16_t bgid, uint16_t buf_id) noexcept {
  const auto it = impl_->buffers.find(bgid);
  if (it == impl_->buffers.end() || buf_id >= it->second.count) return;
  Impl::BufferRing &b = it->second;
  if (!b.lent[buf_id]) return; // twice: the kernel would write into it for two
  b.lent[buf_id] = false;
  Impl::give_back(b, buf_id);
}

} // namespace qbuem
