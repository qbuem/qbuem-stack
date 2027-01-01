#include <qbuem/core/io_uring_reactor.hpp>

#include "uring.hpp"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cerrno>
#include <limits>
#include <new>
#include <poll.h>
#include <sys/eventfd.h>
#include <unistd.h>
#include <unordered_map>
#include <utility>
#include <vector>

namespace qbuem {

namespace {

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
    uring::Buffers ring;
    size_t size = 0;
    size_t count = 0;
    uint32_t number = 0;
    std::unique_ptr<std::byte[]> memory; // NOLINT(modernize-avoid-c-arrays)
    std::vector<bool> lent; // to callbacks, until they give them back

    void add(uint16_t id) noexcept { ring.add(memory.get() + id * size, static_cast<uint32_t>(size), id); }
  };

  uring::Ring ring;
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

  /// Ask the kernel to end that poll. Nobody can be told that it was not possible, so it has to be.
  void end_poll(uint64_t tag) noexcept {
    try {
      polls.push_back({.tag = tag, .add = false});
    } catch (const std::bad_alloc &) { // make room: what the kernel has been told can go
      (void)flush_polls();
      if (polls.size() < polls.capacity()) polls.push_back({.tag = tag, .add = false});
    }
  }

  io_uring_sqe *sqe() noexcept {
    io_uring_sqe *e = ring.entry();
    if (e == nullptr && enable() == 0 && ring.submit() >= 0) e = ring.entry();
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
    const int rc = ring.enable();
    enabled = rc >= 0;
    return enabled ? 0 : -rc;
  }

  // Submits as often as the queue is full. False only if the kernel refuses to take more.
  bool flush_polls() noexcept {
    if (!wake_armed) {
      io_uring_sqe *e = sqe();
      if (e == nullptr) return false;
      uring::poll(e, wake_fd, POLLIN, true);
      e->user_data = kWake;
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
        uring::poll(e, fd, events, multishot);
        e->user_data = tag;
      } else {
        uring::end_poll(e, tag);
        e->user_data = tag | kRemoveBit;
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
        // not covered from here: it depends on the kernel whether it takes a buffer before it finds the end
        give_back(it->second, id);
        t.received(c.result, 0, nullptr);
        // covered again
      } else {
        it->second.lent[id] = true;
        t.received(c.result, id, it->second.memory.get() + id * it->second.size);
      }
    }
  }

  static void give_back(BufferRing &b, uint16_t id) noexcept {
    b.add(id);
    b.ring.publish();
  }

  int create() noexcept {
    // Completions are handled when we ask for them and not by interrupting the thread (6.1).
    // R_DISABLED: the ring belongs to the thread that enables it, which may not be this one.
    int rc = ring.open(QUEUE_DEPTH, IORING_SETUP_SINGLE_ISSUER | IORING_SETUP_DEFER_TASKRUN | IORING_SETUP_R_DISABLED);
    enabled = rc != 0;
    one_thread = rc == 0;
    if (rc == -EINVAL) rc = ring.open(QUEUE_DEPTH, 0);
    return -rc;
  }

  void destroy() noexcept {
    if (!ring.is_open()) return;
    for (auto &[group, b] : buffers) ring.free_buffers(b.ring, group);
    ring.close();
    wake_armed = false;
    polls.clear();
  }

  int provide(uint16_t group, BufferRing &b) noexcept {
    if (const int rc = ring.make_buffers(b.ring, static_cast<uint16_t>(b.count), group); rc < 0) return -rc;
    for (size_t i = 0; i < b.count; ++i)
      if (!b.lent[i]) b.add(static_cast<uint16_t>(i));
    b.ring.publish();
    return 0;
  }

  int register_fixed() noexcept {
    if (fixed_buffers.empty()) return 0;
    const int rc = ring.register_memory(fixed_buffers.data(), static_cast<unsigned>(fixed_buffers.size()));
    return rc < 0 ? -rc : 0;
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
  if (const int e = impl->create(); e != 0) throw std::system_error(e, std::system_category(), "io_uring_setup");
  impl->wake_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
  if (impl->wake_fd == -1) throw std::system_error(errno, std::system_category(), "eventfd");
  impl->polls.reserve(256);
  impl->finished.reserve(size_t{2} * kMaxEvents); // see wait()
  impl_ = std::move(impl);
}

IOUringReactor::~IOUringReactor() { shutdown(); }

void IOUringReactor::close_all() noexcept {
  impl_->destroy();
  if (impl_->wake_fd >= 0) close(std::exchange(impl_->wake_fd, -1));
}

std::error_code IOUringReactor::arm(const Request &r, uint8_t & /*changed*/) {
  // Awaiters wait once. Ending a multishot poll for each of them would cost more than the wait.
  try {
    impl_->polls.push_back({.tag = poll_tag(r.fd, r.side == kRead, r.generation), .add = true, .multishot = r.repeated});
  } catch (const std::bad_alloc &) {
    return std::make_error_code(std::errc::not_enough_memory);
  }
  return {};
}

void IOUringReactor::disarm(int fd, Side side, uint8_t /*others*/, uint32_t generation) {
  const uint64_t tag = poll_tag(fd, side == kRead, generation);
  // Often it was asked for in this very round.
  if (!impl_->polls.empty() && impl_->polls.back().add && impl_->polls.back().tag == tag) impl_->polls.pop_back();
  else impl_->end_poll(tag);
}

int IOUringReactor::wait(int64_t timeout_ns) {
  ++looks_;
  uring::Ring &ring = impl_->ring;
  if (const uint64_t self = this_thread_number(); impl_->owner != self) {
    if (impl_->one_thread && impl_->owner != 0) {
      try {
        impl_->finished.reserve(impl_->finished.size() + impl_->transfers.capacity());
      } catch (const std::bad_alloc &) {
        return ENOMEM; // nothing has changed yet
      }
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

  int rc = 0;
  if (timeout_ns == 0) {
    rc = ring.submit_and_look();
  } else {
    const __kernel_timespec ts{.tv_sec = timeout_ns / 1'000'000'000, .tv_nsec = timeout_ns % 1'000'000'000};
    rc = ring.submit_and_wait(timeout_ns < 0 ? nullptr : &ts);
  }
  // EBUSY and EAGAIN: completions must be taken first, which happens now.
  if (rc < 0 && rc != -ETIME && rc != -EINTR && rc != -EBUSY && rc != -EAGAIN) return -rc;

  // Only as many as there is room for: one that is taken cannot be put back.
  impl_->finished.erase(impl_->finished.begin(), impl_->finished.begin() + static_cast<std::ptrdiff_t>(std::exchange(impl_->next_finished, 0)));
  const auto room = static_cast<unsigned>(std::min<size_t>(kMaxEvents, impl_->finished.capacity() - impl_->finished.size()));
  const unsigned seen = ring.completions(room, [&](const io_uring_cqe &c) {
    const uint64_t tag = c.user_data;
    const bool more = (c.flags & IORING_CQE_F_MORE) != 0;
    const auto low = static_cast<uint32_t>(tag);
    const auto generation = static_cast<uint32_t>(tag >> 32);
    if (tag == kWake) {
      impl_->wake_armed = more;
    } else if (generation == kOther) {
      impl_->finished.push_back({.index = low, .result = c.res, .flags = c.flags});
    } else if ((low & kRemoveBit) != 0) {
      // Something happened to the fd at that moment, and the poll has stayed. It would for ever,
      // and with it the file, also after close().
      if (c.res == -EALREADY) impl_->end_poll(tag & ~uint64_t{kRemoveBit});
    } else if (c.res != -ECANCELED) {
      add_event({.fd = static_cast<int>(low & ~kWriteBit),
                 .generation = generation,
                 .sides = (low & kWriteBit) != 0 ? kWrite : kRead,
                 .forced = c.res < 0,
                 .ended = c.res < 0 || (c.res & (POLLRDHUP | POLLHUP | POLLERR)) != 0,
                 .rearm = c.res >= 0 && !more});
    }
  });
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
  const int rc = impl_->ring.register_memory(iovecs.data(), static_cast<unsigned>(iovecs.size()));
  if (rc < 0) return failure(-rc);
  impl_->fixed_buffers.assign(iovecs.begin(), iovecs.end());
  return {};
}

void IOUringReactor::unregister_fixed_buffers() noexcept {
  if (!impl_->fixed_buffers.empty()) impl_->ring.unregister_memory();
  impl_->fixed_buffers.clear();
}

size_t IOUringReactor::fixed_buffer_count() const noexcept { return impl_->fixed_buffers.size(); }

Result<void> IOUringReactor::read_fixed(int fd, int buf_idx, std::span<std::byte> buf, int64_t file_offset,
                                        EventCallback callback) {
  const auto [e, i] = impl_->transfer();
  if (e == nullptr) return failure(EAGAIN);
  impl_->transfers[i].done = std::move(callback);
  uring::transfer(e, IORING_OP_READ_FIXED, fd, buf.data(), buf.size(), static_cast<uint64_t>(file_offset));
  e->buf_index = static_cast<uint16_t>(buf_idx);
  e->user_data = other_tag(i);
  return {};
}

Result<void> IOUringReactor::write_fixed(int fd, int buf_idx, std::span<const std::byte> buf,
                                         int64_t file_offset, EventCallback callback) {
  const auto [e, i] = impl_->transfer();
  if (e == nullptr) return failure(EAGAIN);
  impl_->transfers[i].done = std::move(callback);
  uring::transfer(e, IORING_OP_WRITE_FIXED, fd, buf.data(), buf.size(), static_cast<uint64_t>(file_offset));
  e->buf_index = static_cast<uint16_t>(buf_idx);
  e->user_data = other_tag(i);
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
  impl_->ring.free_buffers(it->second.ring, bgid);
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
  uring::transfer(e, IORING_OP_RECV, fd, nullptr, it->second.size, 0);
  e->flags |= IOSQE_BUFFER_SELECT;
  e->buf_group = bgid;
  e->user_data = other_tag(i);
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
