#pragma once

/**
 * @file qbuem/msg/connection.hpp
 * @brief Frames between two processes, over a socket or through shared memory. For `Link` and `Door`.
 * @ingroup qbuem_msg
 *
 * A connection is always a socket. With shared memory it is a Unix socket, and says only who is there: when a process is
 * killed the other side knows it at once. The frames go through two rings then, one for each direction.
 *
 * Whoever sends does so on its own thread, under a lock: no other thread has to wake up for it. Only what the socket or
 * the ring has no room for is left to a coroutine.
 *
 * Blobs are not in the frames. With shared memory the frame says in which block they are, see BlobSender. Otherwise they
 * go through a second socket, the lane, one after the other: size, bytes. A frame waits for its blobs, and those without
 * blobs do not wait for it.
 *
 * TCP lets a wrong bit through now and then. In a text that is a wrong text. In a length the connection would wait for what
 * nobody sends, and in the number of a question somebody else would get the answer: so what goes through a socket has a check
 * of its header, see sealed(). A connection with a wrong one ends, and the link makes a new one.
 */

#include <qbuem/core/socket_calls.hpp>
#include <qbuem/common.hpp>
#include <qbuem/core/awaiters.hpp>
#include <qbuem/core/cancel.hpp>
#include <qbuem/core/reactor.hpp>
#include <qbuem/core/task.hpp>
#include <qbuem/msg/blob.hpp>
#include <qbuem/msg/errors.hpp>
#include <qbuem/net/tcp_stream.hpp>
#include <qbuem/channel/async_channel.hpp>
#include <qbuem/pipeline/task_group.hpp>
#include <qbuem/shm/shm_byte_channel.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <span>
#include <sys/socket.h>
#include <system_error>
#include <utility>
#include <vector>

namespace qbuem::msg::detail {

enum class FrameKind : uint8_t {
  Tell = 1,
  Ask = 2,
  Answer = 3,
  Failed = 4, ///< The answer is an error: `value` says which.
  Credit = 5, ///< `value` more messages may be sent to module `type`.
  Ping = 6,
  Open = 7,   ///< The client wants to send to a module, from now on number `type`.
  Opened = 8, ///< Whether it can.
  Gone = 9    ///< Module `type` has ended.
};

/// Before each message. 16 bytes, little endian.
struct Frame {
  uint32_t size;    ///< Bytes that follow.
  uint16_t type;    ///< Number of the module, and below that the one of the message: a byte each.
  FrameKind kind;
  uint8_t priority; ///< And kWithBlobs.
  uint32_t call;    ///< Number of a question.
  uint32_t value;   ///< Of a question: microseconds until nobody waits any more, or all ones for never.
};
/// The bytes end with how many (32 bits), and before that a BlobPass for each if there is shared memory.
inline constexpr uint8_t kWithBlobs = 0x80;
inline constexpr size_t kMaxBlobs = 1024;
static_assert(sizeof(Frame) == 16 && std::is_trivially_copyable_v<Frame>);

/// CRC-8 (0x07) of 15 bytes, all but the one that the check itself has: one table for each place, so that no step waits for
/// the one before. Finds every single wrong bit, and all pairs but one.
inline constexpr auto kCheckTables = [] {
  std::array<std::array<uint8_t, 256>, 16> all{};
  for (unsigned b = 0; b < 256; ++b) {
    unsigned crc = b;
    for (size_t place = 16; place-- > 0;) {
      if (place == 7) continue; // stays 0
      for (int i = 0; i < 8; ++i) crc = (crc << 1U ^ ((crc & 0x80U) != 0 ? 0x07U : 0U)) & 0xFFU;
      all[place][b] = static_cast<uint8_t>(crc);
    }
  }
  return all;
}();
inline uint8_t check_of(uint64_t first, uint64_t second) noexcept {
  unsigned crc = 0xFF; // so that zeros alone are wrong
  for (size_t i = 0; i < 8; ++i) crc ^= kCheckTables[i][first >> 8 * i & 0xFFU] ^ static_cast<unsigned>(kCheckTables[i + 8][second >> 8 * i & 0xFFU]);
  return static_cast<uint8_t>(crc);
}
inline uint8_t check_of(const Frame &f) noexcept {
  const auto words = std::bit_cast<std::array<uint64_t, 2>>(f);
  return check_of(words[0], words[1]);
}
/// As it goes through a socket: kind and priority share a byte, and the other one is the check of all.
inline Frame sealed(Frame f) noexcept {
  f.kind = static_cast<FrameKind>((static_cast<unsigned>(f.kind) & 0x0FU) | (f.priority & 0x07U) << 4U | (f.priority & kWithBlobs));
  f.priority = 0;
  f.priority = check_of(f);
  return f;
}
/// And back. False: a bit is wrong.
inline bool unseal(Frame &f) noexcept {
  const uint8_t check = std::exchange(f.priority, uint8_t{0});
  if (check != check_of(f)) return false;
  const auto both = static_cast<unsigned>(f.kind);
  f.kind = static_cast<FrameKind>(both & 0x0FU);
  f.priority = static_cast<uint8_t>((both >> 4U & 0x07U) | (both & kWithBlobs));
  return true;
}
/// The size of a blob, before it in the lane. Its last byte is the check.
inline uint64_t sealed_size(uint64_t size) noexcept { return size | static_cast<uint64_t>(check_of(size, 0)) << 56U; }
/// 0, which no blob has: a bit is wrong.
inline uint64_t unsealed_size(uint64_t s) noexcept {
  const uint64_t size = s & ~uint64_t{0} >> 8U;
  return sealed_size(size) == s ? size : 0;
}

struct ConnectionLimits {
  size_t max_message;     ///< That we take.
  size_t max_message_out; ///< That the other side takes.
  size_t max_blobs;       ///< Bytes of blobs from the lane that somebody still has. One alone cannot be larger.
  size_t max_blobs_out;   ///< What the other side says of that, and the most that may wait to be sent.
  size_t max_unsent;      ///< Bytes that wait for a socket or a ring that has no room.
  std::chrono::milliseconds dead_after;
};

class Connection {
public:
  Connection(TcpStream stream, const ConnectionLimits &limits) : limits_(limits), stream_(std::move(stream)) {
    stream_.expect_no_files(); // they come with the greeting only
  }
  Connection(TcpStream stream, const ConnectionLimits &limits, shm::SHMSender::Ptr out, shm::SHMReceiver::Ptr in)
      : limits_(limits), stream_(std::move(stream)), ring_out_(std::move(out)), ring_in_(std::move(in)), is_shm_(true) {
    limits_.max_message_out = std::min(limits_.max_message_out, ring_out_->max_size() - sizeof(Frame));
  }
  Connection(const Connection &) = delete;
  Connection &operator=(const Connection &) = delete;
  ~Connection() = default;

  /**
   * Send a frame, from any thread. `write(std::byte *)` puts `f.size` bytes there.
   *
   * `not_connected`, `message_size` and `no_buffer_space` mean that the other side will not see any of it.
   */
  template <typename Write>
  Result<void> send(const Frame &f, Write &&write) {
    if (f.size > limits_.max_message_out) return error(std::errc::message_size);
    const std::lock_guard lock(mu_);
    if (is_over_) return error(std::errc::not_connected);
    return send_now(f, write);
  }
  Result<void> send(const Frame &f) {
    return send(f, [](std::byte *) {});
  }
  /// With these blobs.
  template <typename Write>
  Result<void> send(Frame f, Write &&write, std::vector<Blob> blobs) {
    if (blobs.empty()) return send(f, write);
    const auto count = static_cast<uint32_t>(blobs.size());
    const size_t size = f.size;
    f.size += static_cast<uint32_t>(sizeof(count) + (is_shm_ ? count * sizeof(BlobPass) : 0));
    f.priority |= kWithBlobs;
    if (count > kMaxBlobs || f.size > limits_.max_message_out) return error(std::errc::message_size);
    if (!is_shm_) {
      size_t all = 0;
      for (const Blob &b : blobs) {
        if (b.size() > limits_.max_blobs_out) return error(std::errc::message_size);
        all += b.size();
      }
      const std::lock_guard lock(mu_);
      if (is_over_) return error(std::errc::not_connected);
      if (unsent_blobs_ > 0 && unsent_blobs_ + all > limits_.max_blobs_out) return error(std::errc::no_buffer_space);
      const auto put_all = [&](std::byte *to) {
        write(to);
        std::memcpy(to + size, &count, sizeof(count));
      };
      // First the blobs: if there is no memory for them the message must not go either. The lane begins with them only after this.
      size_t queued = 0;
      const auto back = [&] {
        for (; queued > 0; --queued) {
          blobs[queued - 1] = std::move(lane_out_.back()); // not destroyed with the lock
          lane_out_.pop_back();
        }
      };
      try {
        for (; queued < blobs.size(); ++queued) lane_out_.push_back(blobs[queued]);
        if (const auto r = send_now(f, put_all); !r) {
          back();
          return r;
        }
      } catch (...) {
        back();
        throw;
      }
      unsent_blobs_ += all;
      (void)lane_to_send_.try_send(0);
      return {};
    }
    for (Blob &b : blobs) { // without the lock, because this may be a copy
      auto shared = in_shared_memory(b);
      if (!shared) return std::unexpected(shared.error());
      b = std::move(*shared);
    }
    const std::lock_guard lock(mu_);
    if (is_over_) return error(std::errc::not_connected);
    const auto passes = blobs_out_.lend(stream_.fd(), blobs);
    if (!passes) return std::unexpected(passes.error());
    const auto put_all = [&](std::byte *to) {
      write(to);
      std::memcpy(to + size, passes->data(), count * sizeof(BlobPass));
      std::memcpy(to + size + count * sizeof(BlobPass), &count, sizeof(count));
    };
    try {
      const auto r = send_now(f, put_all);
      if (!r) blobs_out_.undo(blobs, *passes);
      return r;
    } catch (...) {
      blobs_out_.undo(blobs, *passes);
      throw;
    }
  }
  /// The second socket. From the thread of run(), once.
  void use_lane(TcpStream lane) {
    const std::lock_guard lock(mu_);
    if (is_over_ || lane_.fd() >= 0) return;
    lane_ = std::move(lane);
    lane_.expect_no_files();
    // TCP finds out for itself how much is good. A Unix socket does not, and has 8 kB on macOS.
    sockaddr_storage a{};
    socklen_t n = sizeof(a);
    if (::getsockname(lane_.fd(), reinterpret_cast<sockaddr *>(&a), &n) == 0 && a.ss_family == AF_UNIX) {
      const int size = 1 << 20;
      (void)::setsockopt(lane_.fd(), SOL_SOCKET, SO_SNDBUF, &size, sizeof(size));
      (void)::setsockopt(lane_.fd(), SOL_SOCKET, SO_RCVBUF, &size, sizeof(size));
    }
    (void)lane_begins_.try_send(0);
    (void)lane_begins_.try_send(0); // one for each direction
  }

  /**
   * Give all frames to `on_frame(const Frame &, std::span<const std::byte>, std::span<const Blob>)`, until the end of the
   * connection. If it returns false that is the end.
   */
  template <typename F>
  Task<void> run(F on_frame) {
    {
      const std::lock_guard lock(mu_);
      home_ = Reactor::current();
    }
    TaskGroup others;
    std::optional<Task<Result<void>>> receiving;
    try {
      others.spawn(part(flush()));
      if (ring_in_) {
        others.spawn(part(watch_socket()));
        others.spawn(part(watch_end()));
        others.spawn(part(let_go_of_blocks()));
      } else {
        others.spawn(part(watch_time()));
        others.spawn(part(send_blobs()));
        others.spawn(part(receive_blobs(on_frame)));
      }
      receiving.emplace(part(receive(on_frame)));
    } catch (const std::bad_alloc &) { // without one of its parts a connection is none
      end();
    }
    if (receiving) (void)co_await std::move(*receiving);
    end();
    co_await others.wait();
    {
      const std::lock_guard lock(mu_);
      stream_ = TcpStream();
      lane_ = TcpStream();
      blobs_in_ = {};
      waiting_.clear();
      arrived_.clear();
      ring_out_.reset();
      ring_in_.reset();
    }
    // Last, and without the lock: whoever has made them may be told, and send something.
    for (Blob b;; b = Blob()) {
      const std::lock_guard lock(mu_);
      if (lane_out_.empty()) break;
      std::swap(b, lane_out_.front());
      lane_out_.pop_front();
    }
  }

  /// Now, from any thread. What has been sent may not arrive.
  void end() {
    const std::lock_guard lock(mu_);
    if (!is_over_) break_off();
  }
  /// When all has been sent. The other side still gets it.
  void end_when_sent() {
    const std::lock_guard lock(mu_);
    if (is_over_) return;
    end_when_flushed_ = true;
    (void)to_end_.try_send(0);
    finish_if_all_sent();
  }
  /// Nothing can be sent any more. Those who wait for answers hear of it a moment later.
  [[nodiscard]] bool is_over() const {
    const std::lock_guard lock(mu_);
    return is_over_;
  }
  [[nodiscard]] size_t max_message() const noexcept { return limits_.max_message_out; }

private:
  static std::unexpected<std::error_code> error(std::errc e) { return std::unexpected(std::make_error_code(e)); }
  template <typename Write>
  void put(const Frame &f, Write &write, std::byte *to) const {
    const Frame header = is_shm_ ? f : sealed(f);
    std::memcpy(to, &header, sizeof(Frame));
    write(to + sizeof(Frame));
  }
  template <typename Write>
  Result<void> send_now(const Frame &f, Write &write) { // with the lock
    const size_t size = sizeof(Frame) + f.size;
    if (ring_out_ && !flushing_) {
      if (const auto room = ring_out_->prepare(size)) {
        put(f, write, room->data());
        ring_out_->commit(size);
        return {};
      }
    }
    const size_t before = unsent_.size();
    if (before + size > limits_.max_unsent && before > 0) return error(std::errc::no_buffer_space);
    unsent_.resize(before + size); // may throw, and then nothing has changed
    try {
      put(f, write, unsent_.data() + before);
    } catch (...) {
      unsent_.resize(before);
      throw;
    }
    if (flushing_) return {}; // in its turn
    size_t sent = 0;
    // An event from the thread of this connection: often there are more to come before it does anything else, and a call of
    // the system for each would take most of the time. All that has come until flush() has its turn goes at once.
    const bool may_wait = f.kind == FrameKind::Tell && home_ != nullptr && Reactor::current() == home_;
    if (!ring_out_ && !may_wait) {
      const ssize_t n = ::send(stream_.fd(), unsent_.data(), size, MSG_DONTWAIT | qbuem::detail::kNoSignal);
      if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR && errno != ENOBUFS) {
        unsent_.clear();
        break_off();
        return error(std::errc::not_connected);
      }
      sent = n > 0 ? static_cast<size_t>(n) : 0;
    }
    if (sent == size) {
      unsent_.clear();
      return {};
    }
    unsent_.erase(unsent_.begin(), unsent_.begin() + static_cast<ptrdiff_t>(sent));
    flushing_ = true;
    (void)to_flush_.try_send(0);
    return {};
  }
  void finish_if_all_sent() { // with the lock. Without a lane nobody waits for a blob: it begins before the first message
    if (!end_when_flushed_ || is_over_ || flushing_ || (unsent_blobs_ > 0 && lane_.fd() >= 0)) return;
    if (ring_out_) ring_out_->close();
    break_off();
  }
  void break_off() { // with the lock
    is_over_ = true;
    if (stream_.fd() >= 0) qbuem::detail::shut(stream_.fd());
    if (ring_out_) ring_out_->stop();
    if (ring_in_) ring_in_->stop();
    if (lane_.fd() >= 0) qbuem::detail::shut(lane_.fd());
    to_flush_.close();
    to_end_.close();
    lane_begins_.close();
    lane_to_send_.close();
    in_use_->changed.close();
    held_.close();
    over_.close();
    has_blocks_.close();
  }

  /// No memory, for example: without one of its parts a connection is none.
  Task<Result<void>> part(Task<Result<void>> work) {
    try {
      (void)co_await std::move(work);
    } catch (...) {
      end();
    }
    co_return Result<void>{};
  }
  template <typename F>
  Task<Result<void>> receive(F &on_frame) {
    if (ring_in_) co_await receive_from_ring(on_frame);
    else co_await receive_from_socket(on_frame);
    co_return Result<void>{};
  }
  template <typename F>
  Task<void> receive_from_socket(F &on_frame) {
    std::vector<std::byte> buffer(kKeepBuffer);
    int64_t was_large = 0; // when that was needed last
    size_t have = 0;
    for (;;) {
      while (waiting_bytes_ > limits_.max_unsent && !over_.is_closed()) (void)co_await held_.recv();
      const auto n = co_await stream_.read(std::span(buffer).subspan(have));
      if (!n || *n == 0) {
        is_draining_ = true; // what still waits for blobs was sent before the end
        while (!waiting_.empty() && !over_.is_closed()) (void)co_await held_.recv();
        co_return;
      }
      last_heard_.store(now(), std::memory_order_relaxed);
      have += *n;
      size_t at = 0;
      size_t needed = 0; // of the frame that has not come as a whole
      while (have - at >= sizeof(Frame)) {
        Frame f; // NOLINT(cppcoreguidelines-pro-type-member-init)
        std::memcpy(&f, buffer.data() + at, sizeof(Frame));
        if (!unseal(f) || f.size > limits_.max_message) co_return;
        needed = sizeof(Frame) + f.size;
        if (have - at < needed) break;
        if (!take(f, std::span<const std::byte>(buffer).subspan(at + sizeof(Frame), f.size), on_frame)) co_return;
        at += needed;
      }
      if (at > 0) std::memmove(buffer.data(), buffer.data() + at, have - at);
      have -= at;
      if (needed > kKeepBuffer) was_large = now();
      if (needed > buffer.size()) {
        buffer.resize(needed);
      } else if (have == 0 && buffer.size() > kKeepBuffer && now() - was_large >= limits_.dead_after.count() / 4) {
        buffer = std::vector<std::byte>(kKeepBuffer); // the other side says something at least that often
      }
    }
  }
  template <typename F>
  Task<void> receive_from_ring(F &on_frame) {
    while (auto m = co_await ring_in_->recv())
      if (!give(*m, on_frame)) co_return;
    while (auto m = ring_in_->try_recv()) // sent before the end, but we heard of the end first
      if (!give(*m, on_frame)) co_return;
  }
  template <typename F>
  bool give(const shm::SHMReceiver::Message &m, F &on_frame) {
    Frame f; // NOLINT(cppcoreguidelines-pro-type-member-init)
    if (m.size() < sizeof(Frame)) return false;
    std::memcpy(&f, m.bytes().data(), sizeof(Frame));
    return f.size == m.size() - sizeof(Frame) && take(f, m.bytes().subspan(sizeof(Frame)), on_frame);
  }

  template <typename F>
  bool take(Frame f, std::span<const std::byte> bytes, F &on_frame) {
    if ((f.priority & kWithBlobs) == 0) return on_frame(f, bytes, std::span<const Blob>());
    f.priority &= static_cast<uint8_t>(~kWithBlobs);
    uint32_t count = 0;
    if (bytes.size() < sizeof(count)) return false;
    std::memcpy(&count, bytes.last(sizeof(count)).data(), sizeof(count));
    bytes = bytes.first(bytes.size() - sizeof(count));
    if (count == 0 || count > kMaxBlobs) return false;
    if (!is_shm_) {
      f.size = static_cast<uint32_t>(bytes.size());
      waiting_bytes_ += sizeof(Waiting) + bytes.size(); // an empty one takes memory, too
      waiting_.push_back({.frame = f, .bytes = {bytes.begin(), bytes.end()}, .blobs = count});
      return give_complete(on_frame);
    }
    if (bytes.size() < count * sizeof(BlobPass)) return false;
    const auto passes = bytes.last(count * sizeof(BlobPass));
    bytes = bytes.first(bytes.size() - passes.size());
    std::vector<Blob> blobs(count);
    for (size_t i = 0; i < count; ++i) {
      BlobPass p; // NOLINT(cppcoreguidelines-pro-type-member-init)
      std::memcpy(&p, passes.data() + i * sizeof(p), sizeof(p));
      if (!blobs_in_.take(stream_.fd(), p, blobs[i])) return false;
    }
    (void)has_blocks_.try_send(0);
    f.size = static_cast<uint32_t>(bytes.size());
    return on_frame(f, bytes, blobs);
  }
  /// Those whose blobs have all come. Both are in the order in which they were sent.
  template <typename F>
  bool give_complete(F &on_frame) {
    while (!waiting_.empty() && arrived_.size() >= waiting_.front().blobs) {
      const Waiting w = std::move(waiting_.front());
      waiting_.pop_front();
      waiting_bytes_ -= sizeof(Waiting) + w.bytes.size();
      const auto end = arrived_.begin() + w.blobs;
      const std::vector<Blob> blobs(std::move_iterator(arrived_.begin()), std::move_iterator(end));
      arrived_.erase(arrived_.begin(), end);
      (void)held_.try_send(0);
      if (!on_frame(w.frame, w.bytes, blobs)) return false;
    }
    return true;
  }

  /// One large message must not cost its size as long as the connection is there.
  static constexpr size_t kKeepBuffer = size_t{64} * 1024;
  // Large blobs go in pieces, and after each the others on this thread have their turn.
  static constexpr size_t kPiece = size_t{128} * 1024;

  Task<Result<void>> send_blobs() {
    if (!co_await lane_begins_.recv()) co_return Result<void>{};
    while (co_await lane_to_send_.recv()) {
      for (;;) {
        Blob b;
        {
          const std::lock_guard lock(mu_);
          if (is_over_) co_return Result<void>{};
          if (lane_out_.empty()) break;
          b = std::move(lane_out_.front());
          lane_out_.pop_front();
        }
        const uint64_t size = b.size();
        const uint64_t header = sealed_size(size);
        auto r = co_await lane_.write_all(std::as_bytes(std::span(&header, 1)));
        for (auto left = b.bytes(); r && !left.empty();) {
          const auto piece = left.first(std::min(left.size(), kPiece));
          left = left.subspan(piece.size());
          r = co_await lane_.write_all(piece);
          co_await yield();
        }
        if (!r) {
          end();
          co_return Result<void>{};
        }
        const std::lock_guard lock(mu_);
        unsent_blobs_ -= size;
        finish_if_all_sent();
      }
    }
    co_return Result<void>{};
  }
  template <typename F>
  Task<Result<void>> receive_blobs(F &on_frame) {
    if (co_await lane_begins_.recv()) co_await receive_all_blobs(on_frame);
    end();
    co_return Result<void>{};
  }
  template <typename F>
  Task<void> receive_all_blobs(F &on_frame) {
    for (;;) {
      uint64_t size = 0;
      if (!co_await lane_.read_exact(std::as_writable_bytes(std::span(&size, 1)))) co_return;
      size = unsealed_size(size);
      if (size == 0 || size > limits_.max_blobs) co_return;
      while (in_use_->bytes.load(std::memory_order_acquire) + size > limits_.max_blobs && in_use_->bytes.load(std::memory_order_acquire) > 0) {
        (void)co_await in_use_->changed.recv_until(qbuem::detail::later(std::chrono::steady_clock::now(), limits_.dead_after / 4));
        if (over_.is_closed()) co_return;
        last_heard_.store(now(), std::memory_order_relaxed); // it is us who do not listen
      }
      in_use_->bytes.fetch_add(size, std::memory_order_relaxed);
      const auto bytes = new_bytes(size, [used = in_use_, size] {
        used->bytes.fetch_sub(size, std::memory_order_release);
        (void)used->changed.try_send(0);
      });
      for (std::span<std::byte> left(bytes.get(), size); !left.empty();) {
        const auto piece = left.first(std::min(left.size(), kPiece));
        left = left.subspan(piece.size());
        if (!co_await lane_.read_exact(piece)) co_return;
        last_heard_.store(now(), std::memory_order_relaxed);
        co_await yield();
      }
      arrived_.push_back(Blob::part_of(bytes, {bytes.get(), size}));
      if (arrived_.size() > size_t{256} * kMaxBlobs || !give_complete(on_frame)) co_return;
    }
  }

  Task<Result<void>> flush() {
    while (co_await to_flush_.recv()) {
      std::vector<std::byte> now;
      for (;;) {
        now.clear();
        {
          const std::lock_guard lock(mu_);
          if (is_over_) co_return Result<void>{};
          if (unsent_.empty()) {
            flushing_ = false;
            if (now.capacity() > unsent_.capacity() && now.capacity() <= kKeepBuffer) std::swap(now, unsent_); // for the next ones
            if (ring_out_ && unsent_.capacity() > kKeepBuffer) unsent_ = std::vector<std::byte>(); // else see watch_time()
            finish_if_all_sent();
            break;
          }
          std::swap(now, unsent_);
        }
        if (!co_await write(now)) {
          end();
          co_return Result<void>{};
        }
      }
    }
    co_return Result<void>{};
  }
  Task<bool> write(const std::vector<std::byte> &bytes) {
    if (!ring_out_) {
      const auto r = co_await stream_.write_all(bytes);
      co_return r.has_value();
    }
    for (std::span<const std::byte> left = bytes; !left.empty();) {
      Frame f; // NOLINT(cppcoreguidelines-pro-type-member-init)
      std::memcpy(&f, left.data(), sizeof(Frame));
      const size_t size = sizeof(Frame) + f.size;
      const auto r = co_await ring_out_->send(left.first(size));
      if (!r) co_return false;
      ++taken_;
      left = left.subspan(size);
    }
    co_return true;
  }

  /// With shared memory nothing comes through the socket but blocks for blobs, and its end.
  Task<Result<void>> watch_socket() {
    (void)co_await async_try<EventType::Read>(stream_.fd(), [this](int fd) -> ssize_t {
      try {
        while (blobs_in_.receive_fd(fd)) {}
        (void)has_blocks_.try_send(0);
      } catch (const std::bad_alloc &) { // a block is missing now
        return 0;
      }
      if (blobs_in_.is_over()) return 0;
      errno = EAGAIN;
      return -1;
    });
    end();
    co_return Result<void>{};
  }
  /// The other side may send nothing more for days, and its pool give back much in that time.
  Task<Result<void>> let_go_of_blocks() {
    while (co_await has_blocks_.recv()) {
      while (blobs_in_.has_blocks()) {
        (void)co_await over_.recv_until(std::chrono::steady_clock::now() + std::chrono::seconds(1));
        if (over_.is_closed()) co_return Result<void>{};
        blobs_in_.let_go();
      }
    }
    co_return Result<void>{};
  }
  /// Who stands still, in a debugger for example, does not keep this side from ending.
  Task<Result<void>> watch_end() {
    if (!co_await to_end_.recv()) co_return Result<void>{};
    for (uint64_t before = taken_;; before = taken_) {
      (void)co_await over_.recv_until(qbuem::detail::later(std::chrono::steady_clock::now(), limits_.dead_after));
      if (over_.is_closed()) co_return Result<void>{};
      if (taken_ == before) break;
    }
    end();
    co_return Result<void>{};
  }
  /// A machine that has lost its power sends nothing, not even an end.
  Task<Result<void>> watch_time() {
    last_heard_.store(now(), std::memory_order_relaxed);
    const auto each = limits_.dead_after / 4;
    for (;;) {
      const int64_t before = now();
      (void)co_await over_.recv_until(qbuem::detail::later(std::chrono::steady_clock::now(), each));
      if (over_.is_closed()) co_return Result<void>{};
      // If this thread itself was busy for so long, what the other side has sent may still wait to be read.
      if (now() - before > 2 * each.count()) last_heard_.store(now(), std::memory_order_relaxed);
      {
        const std::lock_guard lock(mu_);
        if (unsent_.empty() && unsent_.capacity() > kKeepBuffer) unsent_ = std::vector<std::byte>();
      }
      if (now() - last_heard_.load(std::memory_order_relaxed) > limits_.dead_after.count()) {
        end();
        co_return Result<void>{};
      }
      if (!is_draining_) (void)send({.size = 0, .type = 0, .kind = FrameKind::Ping, .priority = 0, .call = 0, .value = 0});
    }
  }
  static int64_t now() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
  }

  ConnectionLimits limits_;
  mutable std::mutex mu_; ///< For what follows, except that only the thread of run() reads from the socket or the ring.
  TcpStream stream_;
  shm::SHMSender::Ptr ring_out_;
  shm::SHMReceiver::Ptr ring_in_;
  std::vector<std::byte> unsent_;
  const bool is_shm_ = false;
  BlobSender blobs_out_;
  TcpStream lane_{-1};
  std::deque<Blob> lane_out_;
  size_t unsent_blobs_ = 0; ///< Bytes.
  Reactor *home_ = nullptr; ///< Of run().
  bool flushing_ = false; ///< Then only flush() may write to the socket or the ring.
  bool end_when_flushed_ = false;
  bool is_over_ = false;
  AsyncChannel<char> to_flush_{2};
  AsyncChannel<char> over_{2};
  AsyncChannel<char> to_end_{2};
  AsyncChannel<char> has_blocks_{2};
  AsyncChannel<char> lane_begins_{2};
  AsyncChannel<char> lane_to_send_{2};
  AsyncChannel<char> held_{2}; ///< Something has left `waiting_`.

  // Only for the thread of run()
  struct Waiting {
    Frame frame;
    std::vector<std::byte> bytes;
    uint32_t blobs;
  };
  std::deque<Waiting> waiting_;
  size_t waiting_bytes_ = 0;
  std::deque<Blob> arrived_;
  BlobReceiver blobs_in_;
  bool is_draining_ = false;
  uint64_t taken_ = 0; ///< Frames that had to wait for room in the ring, and have it now.
  struct InUse { ///< Blobs may be there longer than the connection.
    std::atomic<size_t> bytes{0};
    AsyncChannel<char> changed{2};
  };
  const std::shared_ptr<InUse> in_use_ = std::make_shared<InUse>();
  std::atomic<int64_t> last_heard_{0};
};

} // namespace qbuem::msg::detail
