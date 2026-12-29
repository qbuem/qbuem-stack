#pragma once

/**
 * @file qbuem/server/connection_handler.hpp
 * @brief Servers for your own protocol: a codec, a handler per connection, an accept loop.
 * @defgroup qbuem_server Server Abstractions
 * @ingroup qbuem_io
 *
 * For HTTP, HTTP/2, gRPC and WebSocket use `qbuem::App`.
 * @{
 */

#include <qbuem/core/socket_calls.hpp>
#include <qbuem/codec/frame_codec.hpp>
#include <qbuem/common.hpp>
#include <qbuem/core/awaiters.hpp>
#include <qbuem/core/dispatcher.hpp>
#include <qbuem/core/task.hpp>
#include <qbuem/net/acceptor.hpp>
#include <qbuem/net/socket_addr.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <system_error>
#include <unistd.h>
#include <unordered_set>
#include <vector>

namespace qbuem {

/**
 * @brief What happens on one connection. There is one object for each.
 *
 * `on_connect()`, then `on_frame()` for each frame in order, then `on_disconnect()`. The next one
 * is called when the one before has completed. To answer, use `co_await SendAll{fd, ...}`.
 * They can be coroutines, or plain functions, which allocate nothing.
 */
template <typename Frame>
class IConnectionHandler {
public:
  virtual ~IConnectionHandler() = default;

  /// `fd` belongs to the AcceptLoop and is valid until `on_disconnect()` has completed.
  virtual Step<void> on_connect(int fd, SocketAddr remote) = 0;

  /// An error ends the connection. A frame may refer to the read buffer: it is valid until then.
  virtual Step<Result<void>> on_frame(Frame frame) = 0;

  /// No error if the other side closed the connection between two frames.
  virtual Step<void> on_disconnect(std::error_code ec) = 0;
};

/**
 * @brief A TCP server for frames.
 *
 * @code
 * auto factory = [] { return std::make_unique<MyHandler>(); };
 * AcceptLoop<codec::LengthPrefixedFrame, decltype(factory)> loop({
 *     .addr    = *SocketAddr::from_ipv4("0.0.0.0", 9000),
 *     .factory = factory,
 *     .codec   = [] { return std::make_unique<codec::LengthPrefixedCodec>(); },
 * });
 * co_await loop.run();
 * @endcode
 *
 * @tparam HandlerFactory Returns a `std::unique_ptr<IConnectionHandler<Frame>>`. Called on the
 *                        thread of the connection.
 */
template <typename Frame, typename HandlerFactory>
class AcceptLoop {
public:
  /// Finds the frames in what arrives.
  using Codec = codec::IFrameCodec<Frame>;

  /// Settings.
  struct Config {
    SocketAddr addr;                                 ///< Port 0: any free one, see `port()`.
    HandlerFactory factory; ///< Makes the handler of each connection.
    std::function<std::unique_ptr<Codec>()> codec;   ///< One for each connection.
    Dispatcher *dispatcher = nullptr;                ///< Spread connections over its threads. If null, all stay on this one.
    size_t max_frame_size = 1024 * 1024;             ///< Bytes kept of a frame that is not complete. Codecs that collect frames themselves have a limit of their own.
    int idle_timeout_ms = 60'000;                    ///< Close when nothing arrives for this long. 0: never.
    size_t max_connections = 65'536;                 ///< More are closed at once.
    int stop_timeout_ms = 5000;                      ///< After `stop()`: so long may a connection work on its frame. Then nothing can be sent or read there any more.
  };

  /// Does nothing before run().
  explicit AcceptLoop(Config cfg) : cfg_(std::move(cfg)) {}

  /**
   * @brief Serve until `stop()`.
   *
   * Afterwards each connection finishes the frame it is working on and is closed. A client that does
   * not take what is sent to it has `stop_timeout_ms` for that. This returns when all have ended, so the
   * handlers may use what outlives this call.
   */
  Task<Result<void>> run() {
    Result<void> r = co_await acceptor_.run(cfg_.addr, [this](int fd, SocketAddr remote) { start(fd, remote); });
    shut_all(SHUT_RD);
    const int64_t until = now_ms() + std::max(cfg_.stop_timeout_ms, 0);
    bool is_cut = false;
    while (open_.load(std::memory_order_acquire) > 0) {
      if (!is_cut && now_ms() >= until) {
        shut_all(SHUT_WR);
        is_cut = true;
      }
      co_await sleep(1);
    }
    co_return r;
  }

  /// From any thread.
  void stop() { acceptor_.stop(); }

  /// The port in use, 0 before run().
  [[nodiscard]] uint16_t port() const noexcept { return acceptor_.port(); }
  /// Connections that are open.
  [[nodiscard]] size_t connection_count() const noexcept { return open_.load(std::memory_order_acquire); }

private:
  void shut_all(int how) {
    std::lock_guard lock(mu_);
    for (const int fd : fds_) ::shutdown(fd, how);
  }
  static int64_t now_ms() noexcept {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch()).count();
  }

  /// Ends a connection on which nothing arrives, by making its read() return.
  struct Idle {
    int fd;
    int limit_ms;
    bool reading = false;
    bool expired = false;
    int64_t since = 0;
    int timer = -1;

    void watch(int ms) {
      auto r = Reactor::current()->register_timer(ms, [this](int) {
        timer = -1;
        const int64_t left = reading ? since + limit_ms - now_ms() : limit_ms;
        if (left > 0) return watch(static_cast<int>(left));
        end();
      });
      if (r) timer = *r;
      else end(); // without a limit it might stay for ever
    }
    void end() {
      expired = true;
      detail::shut(fd);
    }
    ~Idle() {
      if (timer != -1) Reactor::current()->unregister_timer(timer);
    }
  };

  void start(int fd, SocketAddr remote) {
    if (open_.load(std::memory_order_relaxed) >= cfg_.max_connections) {
      ::close(fd);
      return;
    }
    std::coroutine_handle<> here;
    open_.fetch_add(1, std::memory_order_relaxed);
    try {
      Task<void> task = serve(fd, remote);
      {
        std::lock_guard lock(mu_);
        fds_.insert(fd);
      }
      if (cfg_.dispatcher != nullptr) {
        cfg_.dispatcher->spawn(std::move(task));
      } else {
        here = task.handle;
        task.detach();
      }
    } catch (...) { // no memory for this one
      over(fd);
      throw;
    }
    if (here) here.resume();
  }
  void over(int fd) noexcept {
    {
      std::lock_guard lock(mu_);
      fds_.erase(fd);
    }
    ::close(fd);
    open_.fetch_sub(1, std::memory_order_acq_rel); // last: `this` may be gone after it
  }

  Task<void> serve(int fd, SocketAddr remote) {
    const int on = 1;
    ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &on, sizeof(on));
    try {
      auto handler = cfg_.factory();
      co_await handler->on_connect(fd, remote);
      std::error_code ec;
      try {
        ec = co_await read_frames(fd, *handler);
      } catch (...) {
        ec = std::make_error_code(std::errc::state_not_recoverable);
        detail::report_exception();
      }
      co_await handler->on_disconnect(ec);
    } catch (...) {
      detail::report_exception();
    }
    over(fd);
  }

  Task<std::error_code> read_frames(int fd, IConnectionHandler<Frame> &handler) {
    const std::unique_ptr<Codec> codec = cfg_.codec();
    std::vector<uint8_t> buf(4096);
    size_t begin = 0;
    size_t end = 0;
    StreamState stream;
    Idle idle{.fd = fd, .limit_ms = cfg_.idle_timeout_ms};
    if (idle.limit_ms > 0) idle.watch(idle.limit_ms);

    for (;;) {
      while (begin < end) {
        BufferView view(buf.data() + begin, end - begin);
        Frame frame{};
        const codec::DecodeStatus status = codec->decode(view, frame);
        begin = end - view.size();
        if (status == codec::DecodeStatus::Error) co_return std::make_error_code(std::errc::protocol_error);
        if (status == codec::DecodeStatus::Incomplete) break;
        if (auto r = co_await handler.on_frame(std::move(frame)); !r) co_return r.error();
        codec->reset();
      }
      const size_t left = end - begin;
      if (left >= cfg_.max_frame_size) co_return std::make_error_code(std::errc::message_size);
      if (begin > 0 && (left == 0 || end == buf.size())) {
        std::memmove(buf.data(), buf.data() + begin, left);
        begin = 0;
        end = left;
      }
      if (end == buf.size()) buf.resize(buf.size() * 2);

      idle.since = now_ms();
      idle.reading = true;
      const auto n = co_await StreamRead{fd, {buf.data() + end, buf.size() - end}, buf.size() - end, stream};
      idle.reading = false;
      if (idle.expired) co_return std::make_error_code(std::errc::timed_out);
      if (!n) co_return n.error();
      if (*n == 0) co_return left == 0 ? std::error_code{} : std::make_error_code(std::errc::connection_reset);
      end += *n;
    }
  }

  Config cfg_;
  Acceptor acceptor_;
  std::atomic<size_t> open_{0};
  std::mutex mu_;
  std::unordered_set<int> fds_;
};

} // namespace qbuem

/** @} */
