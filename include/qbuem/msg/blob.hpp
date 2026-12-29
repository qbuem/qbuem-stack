#pragma once

/**
 * @file qbuem/msg/blob.hpp
 * @brief Large data in a message: pictures, tensors, files. `Blob` and `BlobPool`.
 * @ingroup qbuem_msg
 *
 * A `Blob` is a member of a message like any other. It does not change any more, and copies of it share the bytes.
 *
 * | The module is | What happens to the bytes | Copies |
 * | :-- | :-- | --: |
 * | in this process | nothing | 0 |
 * | in another one, `shm:` | it sees the same memory, if they are from a `BlobPool` | 0 |
 * | | otherwise they are copied into such memory first | 1 |
 * | behind `tcp:` or `unix:` | they take a connection of their own, so that small messages need not wait for them | |
 *
 * @code
 * struct Frame { int64_t id; int32_t width, height; Blob pixels; };
 *
 * BlobPool pool;                                                          // at most 256 MB at a time
 * auto pixels = pool.make(size, [&](std::span<std::byte> to) { camera.read_into(to); });
 * if (pixels) (void)viewer.tell(Frame{id, w, h, std::move(*pixels)});     // no_buffer_space: the viewer has not let go of the others
 *
 * void on(Frame &f) { show(f.pixels.bytes()); }                           // keep f.pixels as long as you need them
 * @endcode
 *
 * The memory of a pool is used again when nobody has it any more. A process that is killed gives back what it had, and
 * leaves nothing behind: the memory has no name.
 *
 * **What a pool costs.** It keeps what it once needed, up to its two limits: bytes, and pieces, each of which is an open
 * file. What it gives back to the system the other processes let go of within a second, also if they hear nothing more.
 * `trim()` gives back all that nobody uses, after a rush for example. Blobs that are in no pool are copied into
 * `BlobPool::for_copies()` on their way to another process, and that one has the same limits and functions.
 * @{
 */

#include <qbuem/common.hpp>
#include <qbuem/crypto/random.hpp>
#include <qbuem/net/socket_compat.hpp>
#include <qbuem/shm/shm_segment.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <list>
#include <memory>
#include <mutex>
#include <new>
#include <poll.h>
#include <span>
#include <string>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <system_error>
#include <unistd.h>
#include <utility>
#include <vector>

namespace qbuem {

class Blob;
class BlobPool;

namespace msg::detail {

/// So that numbers of any kind can be read where they are, also by vector instructions.
inline constexpr size_t kBlobAlign = 64;
/// Bytes that nobody has written yet. `then()` is called when they are gone.
template <typename Then>
std::shared_ptr<std::byte> new_bytes(size_t n, Then then) {
  return {static_cast<std::byte *>(::operator new(n, std::align_val_t{kBlobAlign})), [then = std::move(then)](std::byte *p) {
            ::operator delete(p, std::align_val_t{kBlobAlign});
            then();
          }};
}
inline std::shared_ptr<std::byte> new_bytes(size_t n) {
  return new_bytes(n, [] {});
}

/// An fd that is closed at the end.
class Fd {
public:
  Fd() = default;
  explicit Fd(int fd) noexcept : fd_(fd) {}
  Fd(Fd &&o) noexcept : fd_(std::exchange(o.fd_, -1)) {}
  Fd &operator=(Fd &&o) noexcept {
    std::swap(fd_, o.fd_);
    return *this;
  }
  Fd(const Fd &) = delete;
  Fd &operator=(const Fd &) = delete;
  ~Fd() {
    if (fd_ >= 0) ::close(fd_);
  }
  [[nodiscard]] int get() const noexcept { return fd_; }

private:
  int fd_ = -1;
};

/// Memory that another process can have as well, if it is given the fd.
class SharedBlock {
public:
  /// So many others can have it at the same time.
  static constexpr size_t kLeases = 63;
  /// At its beginning. 1: somebody else has it, who writes 0 when it is not needed any more.
  struct Head {
    std::array<std::atomic<uint32_t>, kLeases> lent;
    std::atomic<uint32_t> is_gone; ///< 1: the pool does not have it any more, so it will be in no message.
  };
  static constexpr size_t kHead = 256;
  static_assert(sizeof(Head) == kHead);

  static Result<std::unique_ptr<SharedBlock>> create(size_t capacity) {
    std::string name = "/qb";
    std::array<uint8_t, 8> r{};
    if (auto e = crypto::random_fill(r); !e) return std::unexpected(e.error());
    for (const uint8_t b : r) name += {"0123456789abcdef"[b >> 4U], "0123456789abcdef"[b & 15U]};
    Fd fd(::shm_open(name.c_str(), O_RDWR | O_CREAT | O_EXCL, 0600));
    if (fd.get() < 0) return failure();
    ::shm_unlink(name.c_str()); // from here on it has no name
    (void)::fcntl(fd.get(), F_SETFD, FD_CLOEXEC);
    if (!shm::SHMSegment::resize(fd.get(), kHead + capacity)) return failure();
    auto b = map(std::move(fd), kHead + capacity);
    if (b) (*b)->is_ours_ = true;
    return b;
  }
  /// One that another process has made.
  static Result<std::unique_ptr<SharedBlock>> open(Fd fd) {
    struct stat st{};
    if (::fstat(fd.get(), &st) != 0) return failure();
    if (st.st_size < static_cast<off_t>(kHead)) return std::unexpected(std::make_error_code(std::errc::bad_message));
    auto b = map(std::move(fd), static_cast<size_t>(st.st_size));
    if (b) (*b)->fd_ = Fd(); // the memory stays without it, and a process may not have many
    return b;
  }
  SharedBlock(const SharedBlock &) = delete;
  SharedBlock &operator=(const SharedBlock &) = delete;
  ~SharedBlock() {
    if (is_ours_) head().is_gone.store(1, std::memory_order_release);
    ::munmap(base_, size_);
  }

  [[nodiscard]] std::byte *bytes() const noexcept { return static_cast<std::byte *>(base_) + kHead; }
  [[nodiscard]] size_t capacity() const noexcept { return size_ - kHead; }
  [[nodiscard]] std::atomic<uint32_t> &lent(size_t i) const noexcept { return head().lent[i]; }
  [[nodiscard]] bool is_gone() const noexcept { return head().is_gone.load(std::memory_order_acquire) != 0; }
  /// To give it to others. Only where it was made.
  [[nodiscard]] int fd() const noexcept { return fd_.get(); }
  /// The same in all processes, and never used twice.
  uint64_t id = 0;

private:
  SharedBlock(Fd fd, void *base, size_t size) noexcept : fd_(std::move(fd)), base_(base), size_(size) {}
  [[nodiscard]] Head &head() const noexcept { return *static_cast<Head *>(base_); }
  static std::unexpected<std::error_code> failure() { return std::unexpected(std::error_code(errno, std::system_category())); }
  static Result<std::unique_ptr<SharedBlock>> map(Fd fd, size_t size) {
    void *base = ::mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd.get(), 0);
    if (base == MAP_FAILED) return failure();
    try {
      return std::unique_ptr<SharedBlock>(new SharedBlock(std::move(fd), base, size));
    } catch (...) {
      ::munmap(base, size);
      throw;
    }
  }
  Fd fd_;
  void *base_;
  size_t size_;
  bool is_ours_ = false;
};

/// Whether the other side of a connection still has blobs: its end of a pipe is open as long as it does.
class Lease {
public:
  explicit Lease(Fd read_end) noexcept : fd_(std::move(read_end)) {}
  [[nodiscard]] bool is_over() const noexcept {
    pollfd p{.fd = fd_.get(), .events = POLLIN, .revents = 0};
    return ::poll(&p, 1, 0) > 0 && (p.revents & (POLLHUP | POLLIN | POLLERR)) != 0;
  }

private:
  Fd fd_;
};

/// The blocks of a pool. Outlives it as long as somebody has a blob of it.
class Blocks {
public:
  Blocks(size_t limit, size_t most) : limit_(limit), most_(most) {}

  /// A block that nobody has. `no_buffer_space` if that would be too much.
  Result<SharedBlock *> take(size_t size) {
    if (size > size_t{1} << 62U) return std::unexpected(std::make_error_code(std::errc::no_buffer_space));
    // Whole pages with the head, and not all sizes there are, so that a block fits the next one as well.
    const size_t whole = std::max<size_t>(size + SharedBlock::kHead, 8192);
    const size_t step = std::max<size_t>(std::bit_floor(whole) / 8, 4096);
    const size_t capacity = (whole + step - 1) / step * step - SharedBlock::kHead;
    const std::lock_guard lock(mu_);
    collect(false);
    if (!has_room(0)) drop_free([this] { return has_room(0); }); // the limits were higher when they were made
    // One that is much too large may be needed for something else.
    const auto fits = [capacity](const Entry *e) { return e != nullptr && e->block->capacity() / 4 <= capacity; };
    Entry *found = smallest_free(size);
    if (!fits(found)) { // perhaps because somebody was killed, but to look for that takes a system call for each
      collect(true);
      found = smallest_free(size);
    }
    if (!fits(found)) {
      drop_free([&] { return has_room(capacity); });
      if (has_room(capacity)) {
        auto b = SharedBlock::create(capacity);
        if (!b) { // the machine has less than our limits: 64 MB in a container, if nobody has said more, or no more files
          drop_free([] { return false; });
          b = SharedBlock::create(capacity);
        }
        if (!b) {
          const auto e = b.error();
          const bool is_full = e == std::errc::no_space_on_device || e == std::errc::not_enough_memory || e == std::errc::too_many_files_open ||
                               e == std::errc::too_many_files_open_in_system;
          return std::unexpected(is_full ? std::make_error_code(std::errc::no_buffer_space) : e);
        }
        if (auto r = crypto::random_fill({reinterpret_cast<uint8_t *>(&(*b)->id), 8}); !r) return std::unexpected(r.error());
        found = &all_.emplace_back(std::move(*b));
        used_ += capacity;
      } else { // some of those that were free may be gone now
        found = smallest_free(size);
        if (found == nullptr) return std::unexpected(std::make_error_code(std::errc::no_buffer_space));
      }
    }
    found->is_here = true;
    return found->block.get();
  }
  /// Nobody in this process has it any more.
  void give_back(const SharedBlock *b) noexcept {
    const std::lock_guard lock(mu_);
    if (Entry *e = find(b)) e->is_here = false;
  }
  /// A place in the head of it, for somebody else. -1: too many have it.
  int lend(const SharedBlock *b, std::shared_ptr<const Lease> to) {
    const std::lock_guard lock(mu_);
    Entry *e = find(b);
    if (e == nullptr) return -1;
    for (int round = 0; round < 3; ++round) {
      for (size_t i = 0; i < SharedBlock::kLeases; ++i) {
        if (e->to[i]) continue;
        e->to[i] = std::move(to);
        ++e->others;
        b->lent(i).store(1, std::memory_order_relaxed);
        return static_cast<int>(i);
      }
      look_at(*e, round == 1);
    }
    return -1;
  }
  std::shared_ptr<const SharedBlock> shared(const SharedBlock *b) {
    const std::lock_guard lock(mu_);
    const Entry *e = find(b);
    return e != nullptr ? e->block : nullptr;
  }
  static void take_back(const SharedBlock *b, int i) noexcept {
    b->lent(static_cast<size_t>(i)).store(0, std::memory_order_release);
  }
  void set_limits(size_t limit, size_t most) {
    const std::lock_guard lock(mu_);
    limit_ = limit;
    most_ = most;
    collect(true);
    drop_free([this] { return has_room(0); });
  }
  void trim() {
    const std::lock_guard lock(mu_);
    collect(true);
    drop_free([] { return false; });
  }
  [[nodiscard]] size_t count() const {
    const std::lock_guard lock(mu_);
    return all_.size();
  }
  [[nodiscard]] size_t used() const {
    const std::lock_guard lock(mu_);
    return used_;
  }

private:
  struct Entry {
    explicit Entry(std::unique_ptr<SharedBlock> b) : block(std::move(b)) {}
    std::shared_ptr<SharedBlock> block;
    bool is_here = false; ///< Somebody in this process has it.
    size_t others = 0;
    std::array<std::shared_ptr<const Lease>, SharedBlock::kLeases> to;
    [[nodiscard]] bool is_free() const noexcept { return !is_here && others == 0; }
  };
  Entry *find(const SharedBlock *b) noexcept {
    for (Entry &e : all_)
      if (e.block.get() == b) return &e;
    return nullptr;
  }
  Entry *smallest_free(size_t size) noexcept {
    Entry *found = nullptr;
    for (Entry &e : all_)
      if (e.is_free() && e.block->capacity() >= size && (found == nullptr || e.block->capacity() < found->block->capacity())) found = &e;
    return found;
  }
  static void look_at(Entry &e, bool also_killed) noexcept {
    for (size_t i = 0; e.others > 0 && i < SharedBlock::kLeases; ++i) {
      if (!e.to[i] || (e.block->lent(i).load(std::memory_order_acquire) != 0 && (!also_killed || !e.to[i]->is_over()))) continue;
      e.to[i].reset();
      --e.others;
    }
  }
  void collect(bool also_killed) noexcept {
    for (Entry &e : all_) look_at(e, also_killed);
  }
  /// For one more of that size, or for none if that is 0.
  [[nodiscard]] bool has_room(size_t capacity) const noexcept {
    return used_ <= limit_ && capacity <= limit_ - used_ && all_.size() + (capacity > 0 ? 1 : 0) <= most_;
  }
  template <typename Enough>
  void drop_free(Enough is_enough) noexcept {
    for (auto it = all_.begin(); it != all_.end() && !is_enough();) {
      if (!it->is_free()) {
        ++it;
        continue;
      }
      used_ -= it->block->capacity();
      it = all_.erase(it);
    }
  }

  mutable std::mutex mu_;
  std::list<Entry> all_;
  size_t used_ = 0;
  size_t limit_;
  size_t most_;
};

struct BlobAccess;

} // namespace msg::detail

/** @brief Bytes that do not change any more, for a message. Copies share them. */
class Blob {
public:
  /// No bytes.
  Blob() = default;
  /// These, without a copy.
  explicit Blob(std::vector<std::byte> bytes) {
    const auto v = std::make_shared<const std::vector<std::byte>>(std::move(bytes));
    size_ = v->size();
    data_ = std::shared_ptr<const std::byte>(v, v->data());
  }
  /// A copy of these.
  static Blob copy_of(std::span<const std::byte> bytes) {
    Blob b;
    if (bytes.empty()) return b;
    const auto to = msg::detail::new_bytes(bytes.size());
    std::memcpy(to.get(), bytes.data(), bytes.size());
    b.data_ = to;
    b.size_ = bytes.size();
    return b;
  }
  /// Those that somebody else has: `owner` is kept as long as they are needed.
  static Blob part_of(std::shared_ptr<const void> owner, std::span<const std::byte> bytes) {
    Blob b;
    b.data_ = std::shared_ptr<const std::byte>(std::move(owner), bytes.data());
    b.size_ = bytes.size();
    return b;
  }

  /// They begin at a multiple of 64, unless you have given them.
  [[nodiscard]] std::span<const std::byte> bytes() const noexcept { return {data_.get(), size_}; }
  /// Bytes.
  [[nodiscard]] size_t size() const noexcept { return size_; }
  /// Without any bytes.
  [[nodiscard]] bool empty() const noexcept { return size_ == 0; }

private:
  friend class BlobPool;
  friend struct msg::detail::BlobAccess;
  struct Origin { ///< In memory that can be shared.
    std::shared_ptr<msg::detail::Blocks> blocks;
    const msg::detail::SharedBlock *block = nullptr;
    Origin(std::shared_ptr<msg::detail::Blocks> b, const msg::detail::SharedBlock *k) noexcept : blocks(std::move(b)), block(k) {}
    Origin(const Origin &) = delete;
    Origin &operator=(const Origin &) = delete;
    ~Origin() { blocks->give_back(block); }
  };
  std::shared_ptr<const std::byte> data_;
  size_t size_ = 0;
  std::shared_ptr<const Origin> origin_;
};

/**
 * @brief Memory that processes on this machine can share. For any thread.
 *
 * Each piece of it needs a file descriptor as long as the pool has it, so this is not for thousands of small things. Who
 * gets a blob from another process needs none.
 */
class BlobPool {
public:
  /// @param limit Bytes, of all blobs that somebody has, here or elsewhere. Sizes are rounded up, by an eighth at most, and to 8 kB.
  /// @param most_pieces At most so many of them, so that files are left for the rest of the program.
  explicit BlobPool(size_t limit = size_t{256} << 20U, size_t most_pieces = usual_pieces())
      : blocks_(std::make_shared<msg::detail::Blocks>(limit, most_pieces)) {}

  /// The one for blobs that are in no pool and go to another process.
  static BlobPool &for_copies() {
    static BlobPool &p = *new BlobPool; // NOLINT(cppcoreguidelines-owning-memory): blobs may outlast the end of main()
    return p;
  }
  /// Half of the files that this process may have open (`ulimit -n`), and not more than 1024.
  static size_t usual_pieces() noexcept {
    rlimit r{};
    if (::getrlimit(RLIMIT_NOFILE, &r) != 0) return 128;
    return static_cast<size_t>(std::clamp<rlim_t>(r.rlim_cur / 2, 16, 1024));
  }
  /// From now on. What nobody uses goes back to the system if it is too much; what is in use stays.
  void set_limits(size_t limit, size_t most_pieces = usual_pieces()) { blocks_->set_limits(limit, most_pieces); }
  /// Give back to the system all that nobody uses. The next blobs take longer, for their memory has to be made again.
  void trim() { blocks_->trim(); }

  /**
   * @brief A blob of `size` bytes, which `fill(std::span<std::byte>)` writes. What was in them before is anything.
   *
   * `no_buffer_space` if too many are still in use, or if the machine has no more shared memory or files: leave this one
   * out, or wait.
   */
  template <typename Fill>
  Result<Blob> make(size_t size, Fill &&fill) {
    if (size == 0) return Blob();
    const auto block = blocks_->take(size);
    if (!block) return std::unexpected(block.error());
    Blob b;
    try {
      b.origin_ = std::make_shared<const Blob::Origin>(blocks_, *block);
    } catch (...) {
      blocks_->give_back(*block);
      throw;
    }
    std::forward<Fill>(fill)(std::span((*block)->bytes(), size));
    b.data_ = std::shared_ptr<const std::byte>(b.origin_, (*block)->bytes());
    b.size_ = size;
    return b;
  }
  /// Bytes that it has from the system. They are kept to be used again.
  [[nodiscard]] size_t reserved() const { return blocks_->used(); }
  /// In so many pieces.
  [[nodiscard]] size_t pieces() const { return blocks_->count(); }

private:
  std::shared_ptr<msg::detail::Blocks> blocks_;
};

namespace msg::detail {

/// What is in a message instead of the bytes, if both processes can see the same memory.
struct BlobPass {
  uint64_t block;
  uint64_t size;
  uint64_t lease;
};
static_assert(sizeof(BlobPass) == 24);

struct BlobAccess {
  static const SharedBlock *block(const Blob &b) noexcept { return b.origin_ ? b.origin_->block : nullptr; }
  static const std::shared_ptr<Blocks> &blocks(const Blob &b) noexcept { return b.origin_->blocks; }
};

/// A blob that another process can have as it is, perhaps after a copy.
inline Result<Blob> in_shared_memory(const Blob &b) {
  if (BlobAccess::block(b) != nullptr) return b;
  return BlobPool::for_copies().make(b.size(), [&b](std::span<std::byte> to) { std::memcpy(to.data(), b.bytes().data(), to.size()); });
}

/// Passes blocks over a Unix socket. One for each connection with shared memory, whose lock is needed for it.
class BlobSender {
public:
  /// Lend all of `blobs`, which are in shared memory, or none.
  Result<std::vector<BlobPass>> lend(int socket, const std::vector<Blob> &blobs) {
    std::vector<BlobPass> passes;
    try {
      return lend(socket, blobs, passes);
    } catch (...) {
      undo(blobs, passes);
      throw;
    }
  }
  /// The message was not sent.
  static void undo(const std::vector<Blob> &blobs, const std::vector<BlobPass> &passes) noexcept {
    for (size_t i = 0; i < passes.size(); ++i) Blocks::take_back(BlobAccess::block(blobs[i]), static_cast<int>(passes[i].lease));
  }

private:
  Result<std::vector<BlobPass>> lend(int socket, const std::vector<Blob> &blobs, std::vector<BlobPass> &passes) {
    const auto fail = [&](std::error_code e) {
      undo(blobs, passes);
      return std::unexpected(e);
    };
    if (!lease_)
      if (auto r = begin(socket); !r) return fail(r.error());
    passes.reserve(blobs.size());
    std::erase_if(sent_, [](const Known &k) { return k.block.expired(); }); // the other side sees for itself that they are gone
    for (const Blob &b : blobs) {
      const SharedBlock *block = BlobAccess::block(b);
      if (std::ranges::find(sent_, block->id, &Known::id) == sent_.end()) {
        if (sent_.size() == sent_.capacity()) sent_.reserve(2 * sent_.size() + 8); // before it is sent
        if (auto r = send_fd(socket, block->id, block->fd()); !r) return fail(r.error());
        sent_.push_back({.id = block->id, .block = BlobAccess::blocks(b)->shared(block)});
      }
      const int i = BlobAccess::blocks(b)->lend(block, lease_);
      if (i < 0) return fail(std::make_error_code(std::errc::no_buffer_space));
      passes.push_back({.block = block->id, .size = b.size(), .lease = static_cast<uint64_t>(i)});
    }
    return std::move(passes);
  }
  Result<void> begin(int socket) {
    std::array<int, 2> ends{-1, -1};
    if (::pipe(ends.data()) != 0) return std::unexpected(std::error_code(errno, std::system_category()));
    Fd here(ends[0]);
    const Fd there(ends[1]);
    (void)::fcntl(here.get(), F_SETFD, FD_CLOEXEC);
    (void)::fcntl(there.get(), F_SETFD, FD_CLOEXEC);
    if (auto r = send_fd(socket, 0, there.get()); !r) return r;
    lease_ = std::make_shared<const Lease>(std::move(here));
    return {};
  }
  static Result<void> send_fd(int socket, uint64_t id, int fd) {
    iovec data{.iov_base = &id, .iov_len = sizeof(id)};
    alignas(cmsghdr) std::array<char, CMSG_SPACE(sizeof(int))> control{};
    msghdr m{};
    m.msg_iov = &data;
    m.msg_iovlen = 1;
    m.msg_control = control.data();
    m.msg_controllen = control.size();
    cmsghdr *c = CMSG_FIRSTHDR(&m);
    c->cmsg_level = SOL_SOCKET;
    c->cmsg_type = SCM_RIGHTS;
    c->cmsg_len = CMSG_LEN(sizeof(int));
    std::memcpy(CMSG_DATA(c), &fd, sizeof(int));
#ifdef MSG_NOSIGNAL
    constexpr int kFlags = MSG_DONTWAIT | MSG_NOSIGNAL;
#else
    constexpr int kFlags = MSG_DONTWAIT;
#endif
    ssize_t n = 0;
    do n = ::sendmsg(socket, &m, kFlags);
    while (n < 0 && errno == EINTR);
    if (n == static_cast<ssize_t>(sizeof(id))) return {};
    // Full, because the other side does not read: that is no end.
    return std::unexpected(std::make_error_code(n >= 0 || errno == EAGAIN || errno == EWOULDBLOCK || errno == ENOBUFS ? std::errc::no_buffer_space : std::errc::not_connected));
  }
  std::shared_ptr<const Lease> lease_;
  struct Known { ///< By the other side.
    uint64_t id;
    std::weak_ptr<const SharedBlock> block;
  };
  std::vector<Known> sent_;
};

/// The other end of a BlobSender. For one thread.
class BlobReceiver {
public:
  /// False if it is no blob of the other side.
  bool take(int socket, const BlobPass &p, Blob &to) {
    auto b = known(p.block);
    // They were sent before the message was, so they are there.
    while (!b && receive_fd(socket)) b = known(p.block);
    if (!b || p.lease >= SharedBlock::kLeases || p.size > b->capacity() || !alive_) return false;
    struct Borrowed {
      std::shared_ptr<const SharedBlock> block;
      std::shared_ptr<const Fd> alive; ///< Closed after the last one: then the other side has all back, whatever happened.
      uint32_t lease;
      Borrowed(std::shared_ptr<const SharedBlock> k, std::shared_ptr<const Fd> a, uint32_t l) noexcept : block(std::move(k)), alive(std::move(a)), lease(l) {}
      Borrowed(const Borrowed &) = delete;
      Borrowed &operator=(const Borrowed &) = delete;
      ~Borrowed() { block->lent(lease).store(0, std::memory_order_release); }
    };
    const std::byte *at = b->bytes();
    to = Blob::part_of(std::make_shared<const Borrowed>(std::move(b), alive_, static_cast<uint32_t>(p.lease)), {at, p.size});
    return true;
  }
  /// Also when the socket can be read, for that is how its end is noticed. False if nothing was there, `is_over()` says why.
  bool receive_fd(int socket) {
    // If this process has as many files as it may, there is still room for this one. It is closed again a moment later.
    spare_ = Fd();
    const bool more = receive_one(socket);
    spare_ = Fd(::fcntl(socket, F_DUPFD_CLOEXEC, 0));
    return more;
  }
  [[nodiscard]] bool is_over() const noexcept { return is_over_; }
  /// Those that the other side does not have any more. Of blobs that are still somewhere the memory stays until they are gone.
  void let_go() noexcept {
    std::erase_if(blocks_, [](const auto &b) { return b->is_gone(); });
  }
  [[nodiscard]] bool has_blocks() const noexcept { return !blocks_.empty(); }
  /// Bytes.
  [[nodiscard]] size_t held() const noexcept {
    size_t n = 0;
    for (const auto &b : blocks_) n += b->capacity();
    return n;
  }

private:
  bool receive_one(int socket) {
    uint64_t id = 0;
    iovec data{.iov_base = &id, .iov_len = sizeof(id)};
    // Room for all that can be sent at once. One comes, but macOS opens the others as well and does not tell if they do not fit.
    alignas(cmsghdr) std::array<char, CMSG_SPACE(kMostFds * sizeof(int))> control; // NOLINT(cppcoreguidelines-pro-type-member-init)
    msghdr m{};
    m.msg_iov = &data;
    m.msg_iovlen = 1;
    m.msg_control = control.data();
    m.msg_controllen = control.size();
#ifdef MSG_CMSG_CLOEXEC
    constexpr int kFlags = MSG_DONTWAIT | MSG_CMSG_CLOEXEC;
#else
    constexpr int kFlags = MSG_DONTWAIT;
#endif
    ssize_t n = 0;
    do n = ::recvmsg(socket, &m, kFlags);
    while (n < 0 && errno == EINTR);
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return false;
    Fd fd;
    size_t count = 0;
    if (n > 0)
      for (cmsghdr *c = CMSG_FIRSTHDR(&m); c != nullptr; c = CMSG_NXTHDR(&m, c)) {
        if (c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_RIGHTS) continue;
        for (size_t at = CMSG_LEN(0); at + sizeof(int) <= c->cmsg_len; at += sizeof(int), ++count) {
          int raw = -1;
          std::memcpy(&raw, reinterpret_cast<const char *>(c) + at, sizeof(int));
          fd = Fd(raw); // closes the one before
        }
      }
    if (n != static_cast<ssize_t>(sizeof(id)) || count != 1) {
      is_over_ = true;
      return false;
    }
    (void)::fcntl(fd.get(), F_SETFD, FD_CLOEXEC);
    if (id == 0) {
      alive_ = std::make_shared<const Fd>(std::move(fd));
      return true;
    }
    auto b = SharedBlock::open(std::move(fd));
    if (!b) {
      is_over_ = true;
      return false;
    }
    (*b)->id = id;
    let_go();
    blocks_.push_back(std::move(*b));
    return true;
  }
  static constexpr size_t kMostFds = 512; ///< Linux: 253, macOS: 512.
  [[nodiscard]] std::shared_ptr<const SharedBlock> known(uint64_t id) const {
    const auto it = std::ranges::find_if(blocks_, [id](const auto &b) { return b->id == id; });
    return it == blocks_.end() ? nullptr : *it;
  }
  std::vector<std::shared_ptr<const SharedBlock>> blocks_;
  std::shared_ptr<const Fd> alive_;
  Fd spare_;
  bool is_over_ = false;
};

} // namespace msg::detail

} // namespace qbuem

/** @} */
