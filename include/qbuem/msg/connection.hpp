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
 */

#include <qbuem/common.hpp>
#include <qbuem/core/awaiters.hpp>
#include <qbuem/core/cancel.hpp>
#include <qbuem/core/reactor.hpp>
#include <qbuem/core/task.hpp>
#include <qbuem/net/tcp_stream.hpp>
#include <qbuem/pipeline/async_channel.hpp>
#include <qbuem/pipeline/task_group.hpp>
#include <qbuem/shm/shm_byte_channel.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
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
  uint8_t priority;
  uint32_t call;    ///< Number of a question.
  uint32_t value;   ///< Of a question: microseconds until nobody waits any more, or all ones for never.
};
static_assert(sizeof(Frame) == 16 && std::is_trivially_copyable_v<Frame>);

// Numbers of errors are not the same on all systems: a place in this list is. Only add at the end.
inline constexpr std::array kErrors{
    std::errc::io_error, std::errc::address_in_use, std::errc::already_connected, std::errc::argument_list_too_long,
    std::errc::argument_out_of_domain, std::errc::bad_address, std::errc::bad_file_descriptor, std::errc::bad_message,
    std::errc::broken_pipe, std::errc::connection_aborted, std::errc::connection_already_in_progress, std::errc::connection_refused,
    std::errc::connection_reset, std::errc::device_or_resource_busy, std::errc::directory_not_empty, std::errc::file_exists,
    std::errc::file_too_large, std::errc::function_not_supported, std::errc::host_unreachable, std::errc::illegal_byte_sequence,
    std::errc::interrupted, std::errc::invalid_argument, std::errc::invalid_seek, std::errc::is_a_directory, std::errc::message_size,
    std::errc::network_down, std::errc::network_unreachable, std::errc::no_buffer_space, std::errc::no_lock_available,
    std::errc::no_space_on_device, std::errc::no_such_device, std::errc::no_such_file_or_directory, std::errc::no_such_process,
    std::errc::not_a_directory, std::errc::not_connected, std::errc::not_enough_memory, std::errc::not_supported,
    std::errc::operation_canceled, std::errc::operation_in_progress, std::errc::operation_not_permitted,
    std::errc::owner_dead, std::errc::permission_denied, std::errc::protocol_error, std::errc::protocol_not_supported,
    std::errc::read_only_file_system, std::errc::resource_deadlock_would_occur, std::errc::resource_unavailable_try_again,
    std::errc::result_out_of_range, std::errc::state_not_recoverable, std::errc::timed_out, std::errc::too_many_files_open,
    std::errc::value_too_large};

/// An error of a category of your own arrives as `io_error`.
inline uint32_t number_of(std::error_code e) noexcept {
  for (size_t i = 0; i < kErrors.size(); ++i)
    if (e == kErrors[i]) return static_cast<uint32_t>(i);
  return 0;
}
inline std::error_code error_with(uint32_t number) noexcept { return std::make_error_code(number < kErrors.size() ? kErrors[number] : kErrors[0]); }

struct ConnectionLimits {
  size_t max_message;
  size_t max_unsent; ///< Bytes that wait for a socket or a ring that has no room.
  std::chrono::milliseconds dead_after;
};

class Connection {
public:
  Connection(TcpStream stream, const ConnectionLimits &limits) : limits_(limits), stream_(std::move(stream)) {}
  Connection(TcpStream stream, const ConnectionLimits &limits, shm::SHMSender::Ptr out, shm::SHMReceiver::Ptr in)
      : limits_(limits), stream_(std::move(stream)), ring_out_(std::move(out)), ring_in_(std::move(in)) {
    limits_.max_message = std::min(limits_.max_message, ring_out_->max_size() - sizeof(Frame));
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
    if (f.size > limits_.max_message) return error(std::errc::message_size);
    const size_t size = sizeof(Frame) + f.size;
    const std::lock_guard lock(mu_);
    if (is_over_) return error(std::errc::not_connected);
    if (ring_out_ && !flushing_) {
      if (const auto room = ring_out_->prepare(size)) {
        put(f, write, room->data());
        ring_out_->commit(size);
        return {};
      }
    }
    const size_t before = unsent_.size();
    if (before + size > limits_.max_unsent && before > 0) return error(std::errc::no_buffer_space);
    unsent_.resize(before + size);
    put(f, write, unsent_.data() + before);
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
  Result<void> send(const Frame &f) {
    return send(f, [](std::byte *) {});
  }

  /**
   * Give all frames to `on_frame(const Frame &, std::span<const std::byte>)`, until the end of the connection. If it
   * returns false that is the end.
   */
  template <typename F>
  Task<void> run(F on_frame) {
    {
      const std::lock_guard lock(mu_);
      home_ = Reactor::current();
    }
    TaskGroup others;
    others.spawn(flush());
    if (ring_in_) others.spawn(watch_socket());
    else others.spawn(watch_time());
    if (ring_in_) co_await receive_from_ring(on_frame);
    else co_await receive_from_socket(on_frame);
    end();
    (void)co_await others.join();
    const std::lock_guard lock(mu_);
    stream_ = TcpStream();
    ring_out_.reset();
    ring_in_.reset();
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
    if (flushing_) end_when_flushed_ = true;
    else finish();
  }
  [[nodiscard]] size_t max_message() const noexcept { return limits_.max_message; }

private:
  static std::unexpected<std::error_code> error(std::errc e) { return std::unexpected(std::make_error_code(e)); }
  template <typename Write>
  static void put(const Frame &f, Write &write, std::byte *to) {
    std::memcpy(to, &f, sizeof(Frame));
    write(to + sizeof(Frame));
  }
  void finish() {
    if (ring_out_) ring_out_->close();
    break_off();
  }
  void break_off() { // with the lock
    is_over_ = true;
    if (stream_.fd() >= 0) (void)::shutdown(stream_.fd(), SHUT_RDWR);
    if (ring_out_) ring_out_->stop();
    if (ring_in_) ring_in_->stop();
    to_flush_.close();
    over_.close();
  }

  template <typename F>
  Task<void> receive_from_socket(F &on_frame) {
    std::vector<std::byte> buffer(size_t{64} * 1024);
    size_t have = 0;
    for (;;) {
      const auto n = co_await stream_.read(std::span(buffer).subspan(have));
      if (!n || *n == 0) co_return;
      last_heard_.store(now(), std::memory_order_relaxed);
      have += *n;
      size_t at = 0;
      size_t needed = 0; // of the frame that has not come as a whole
      while (have - at >= sizeof(Frame)) {
        Frame f; // NOLINT(cppcoreguidelines-pro-type-member-init)
        std::memcpy(&f, buffer.data() + at, sizeof(Frame));
        if (f.size > limits_.max_message) co_return;
        needed = sizeof(Frame) + f.size;
        if (have - at < needed) break;
        if (!on_frame(f, std::span<const std::byte>(buffer).subspan(at + sizeof(Frame), f.size))) co_return;
        at += needed;
      }
      if (at > 0) std::memmove(buffer.data(), buffer.data() + at, have - at);
      have -= at;
      if (needed > buffer.size()) buffer.resize(needed);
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
    return f.size == m.size() - sizeof(Frame) && on_frame(f, m.bytes().subspan(sizeof(Frame)));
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
            if (end_when_flushed_) finish();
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
      left = left.subspan(size);
    }
    co_return true;
  }

  /// With shared memory nothing comes through the socket but its end.
  Task<Result<void>> watch_socket() {
    std::array<std::byte, 8> nothing{};
    const auto n = co_await stream_.read(nothing);
    (void)n;
    end();
    co_return Result<void>{};
  }
  /// A machine that has lost its power sends nothing, not even an end.
  Task<Result<void>> watch_time() {
    last_heard_.store(now(), std::memory_order_relaxed);
    const auto each = limits_.dead_after / 4;
    for (;;) {
      const int64_t before = now();
      (void)co_await over_.recv_until(std::chrono::steady_clock::now() + each);
      if (over_.is_closed()) co_return Result<void>{};
      // If this thread itself was busy for so long, what the other side has sent may still wait to be read.
      if (now() - before > 2 * each.count()) last_heard_.store(now(), std::memory_order_relaxed);
      if (now() - last_heard_.load(std::memory_order_relaxed) > limits_.dead_after.count()) {
        end();
        co_return Result<void>{};
      }
      (void)send({.size = 0, .type = 0, .kind = FrameKind::Ping, .priority = 0, .call = 0, .value = 0});
    }
  }
  static int64_t now() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
  }

  ConnectionLimits limits_;
  std::mutex mu_; ///< For what follows, except that only the thread of run() reads from the socket or the ring.
  TcpStream stream_;
  shm::SHMSender::Ptr ring_out_;
  shm::SHMReceiver::Ptr ring_in_;
  std::vector<std::byte> unsent_;
  Reactor *home_ = nullptr; ///< Of run().
  bool flushing_ = false; ///< Then only flush() may write to the socket or the ring.
  bool end_when_flushed_ = false;
  bool is_over_ = false;
  AsyncChannel<char> to_flush_{2};
  AsyncChannel<char> over_{2};
  std::atomic<int64_t> last_heard_{0};
};

} // namespace qbuem::msg::detail
