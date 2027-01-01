#pragma once

/**
 * @file qbuem/server/ws_server.hpp
 * @brief WebSocket server (RFC 6455).
 * @defgroup qbuem_ws_server WebSocket Server
 * @ingroup qbuem_server
 *
 * Usually reached through `App::ws()`; `WsServer::listen()` does without the App.
 *
 * - Nothing blocks the thread. What a client does not take is kept in its send queue, and a client
 *   whose queue is full is disconnected.
 * - Messages arrive whole in `on_message`. One that came in a single frame and a single read is
 *   passed on where it was read, without a copy. Sending writes from the caller's buffer and
 *   copies only what the socket does not take.
 * - A client from which nothing is heard is asked with a Ping and disconnected without an answer.
 * - Rooms, and sending to a room or to all.
 * - No extensions; in particular messages are not compressed.
 *
 * ### Threads
 * A `WsServer` with its connections belongs to one reactor thread; nothing is locked. For more
 * threads use a server on each (`App::ws()` does that), sharing the port with SO_REUSEPORT.
 * `WsConnection::send_*()` and `close()` may be called from other threads: they hand the work
 * over to the connection's own.
 *
 * @code
 * struct Player { uint32_t id; };
 *
 * qbuem::WsServer<Player> server({
 *   .on_open    = [](auto conn) { conn->context().id = next_player_id(); },
 *   .on_message = [](auto conn, qbuem::WsMessage msg) { apply_input(conn->context(), msg.bytes()); },
 *   .on_close   = [](auto conn, uint16_t code) { remove_player(conn->context()); },
 * });
 * co_await server.listen(9001);
 * @endcode
 *
 * @{
 */

#include <qbuem/core/socket_calls.hpp>
#include <qbuem/common.hpp>
#include <qbuem/core/text.hpp>
#include <qbuem/core/awaiters.hpp>
#include <qbuem/core/reactor.hpp>
#include <qbuem/core/task.hpp>
#include <qbuem/http/parser.hpp>
#include <qbuem/http/request.hpp>
#include <qbuem/net/acceptor.hpp>
#include <qbuem/net/socket_addr.hpp>
#include <qbuem/net/socket_compat.hpp>
#include <qbuem/server/websocket_handler.hpp>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <span>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

namespace qbuem {

namespace detail {
/// `v = {}` and `v.clear()` keep it.
template <typename Vector>
void give_memory_back(Vector &v) noexcept { Vector().swap(v); }
} // namespace detail

/** @brief Close status codes (RFC 6455 §7.4.1). */
enum class WsCloseCode : uint16_t {
  Normal          = 1000,
  GoingAway       = 1001,
  ProtocolError   = 1002,
  UnsupportedData = 1003,
  InvalidPayload  = 1007,
  PolicyViolation = 1008,
  MessageTooBig   = 1009,
  InternalError   = 1011,
  TryAgainLater   = 1013,
};

/** @brief `on_close` code when the client sent a Close without a code. Never sent. */
inline constexpr uint16_t kWsNoStatus = 1005;
/** @brief `on_close` code when the connection ended without a Close frame. Never sent. */
inline constexpr uint16_t kWsAbnormalClosure = 1006;

/** @brief Is this well-formed UTF-8 (no overlong forms, no surrogates)? */
[[nodiscard]] inline bool ws_is_valid_utf8(const uint8_t* s, size_t len) noexcept { return detail::valid_utf8(s, len); }

/** @brief A whole message. The bytes are valid during `on_message` only. */
struct WsMessage {
  /// Otherwise it is binary.
  bool is_text{false};
  /// The bytes.
  std::span<const std::byte> data;

  /// The same as `data`.
  [[nodiscard]] std::span<const std::byte> bytes() const noexcept { return data; }
  /// The bytes as a text.
  [[nodiscard]] std::string_view text() const noexcept {
    return {reinterpret_cast<const char*>(data.data()), data.size()};
  }
};

/// Settings of a WsServer.
struct WsServerConfig {
  /** @brief Longer messages end the connection with 1009, as soon as the length is known. */
  size_t max_message_size = 16ull * 1024 * 1024;
  /** @brief Bytes kept for a client that does not take them. Beyond this it is disconnected. */
  size_t max_send_queue = 8ull * 1024 * 1024;
  /** @brief Send a Ping when nothing was received for this long. 0: never, so a client that has
   *         vanished without closing the connection is not noticed. */
  int ping_interval_ms = 30000;
  /** @brief How long to wait for anything to arrive after a Ping. */
  int pong_timeout_ms = 10000;
  /** @brief How long to wait for the other side after sending Close. */
  int close_timeout_ms = 1000;
  /** @brief More connections than this are refused with 503. */
  size_t max_connections = 65536;
  /** @brief Check text messages, as the standard demands. */
  bool validate_utf8 = true;
  /// Send small messages at once.
  bool tcp_nodelay = true;
  /** @brief `listen()` only: time for the request that opens the connection. 0: no limit. */
  int handshake_timeout_ms = 10000;
};

template <class Ctx> class WsServer;

/**
 * @brief A connection. Obtained from the callbacks of a `WsServer`, as a shared_ptr that may be
 *        kept; after the connection has ended its functions do nothing.
 *
 * @tparam Ctx Whatever the application wants to keep with a connection.
 */
template <class Ctx = std::monostate>
class WsConnection : public std::enable_shared_from_this<WsConnection<Ctx>> {
public:
  /// So that only a WsServer can make connections.
  struct PrivateTag { explicit PrivateTag() = default; };
  /// How connections are passed on.
  using Self = std::shared_ptr<WsConnection<Ctx>>;

  /// For WsServer.
  WsConnection(PrivateTag, uint64_t id, int fd, Reactor* reactor, WsServer<Ctx>* server,
               SocketAddr remote) noexcept
      : id_(id), fd_(fd), reactor_(reactor), server_(server), remote_(remote) {}
  WsConnection(const WsConnection&)            = delete;
  WsConnection& operator=(const WsConnection&) = delete;
  ~WsConnection() { ::close(fd_); }

  /** @brief Unique within the server and never used again. */
  [[nodiscard]] uint64_t id() const noexcept { return id_; }
  /// What the application keeps with it.
  [[nodiscard]] Ctx& context() noexcept { return ctx_; }
  /// What the application keeps with it.
  [[nodiscard]] const Ctx& context() const noexcept { return ctx_; }
  /// The client.
  [[nodiscard]] SocketAddr remote() const noexcept { return remote_; }
  /** @brief Can messages be sent? */
  [[nodiscard]] bool is_open() const noexcept { return state_ == State::Open; }
  /** @brief Bytes the client has not taken yet. */
  [[nodiscard]] size_t send_queue_size() const noexcept { return out_.size() - sent_; }

  /**
   * @brief Send a message.
   * @returns False if the connection has ended, or does so now because the send queue is full.
   *          From another thread always true: the message is copied and sent later.
   */
  bool send_text(std::string_view text) {
    return send(WsFrame::Opcode::Text, std::as_bytes(std::span{text.data(), text.size()}));
  }
  /// The same for bytes.
  bool send_binary(std::span<const std::byte> data) { return send(WsFrame::Opcode::Binary, data); }

  /** @brief Send what is queued, then Close, and end the connection. */
  void close(WsCloseCode code = WsCloseCode::Normal, std::string_view reason = {}) {
    if (Reactor::current() != reactor_) {
      reactor_->post([self = this->shared_from_this(), code, r = std::string(reason)] { self->close(code, r); });
      return;
    }
    const Self self = this->shared_from_this();
    begin_close(std::to_underlying(code), reason, false);
  }

private:
  friend class WsServer<Ctx>;

  enum class State : uint8_t {
    Open,
    Closing, ///< Close is sent or in the queue; what arrives is thrown away
    Closed
  };

  static constexpr size_t kKeepBuffer = 64 * 1024;

  /// If there is no memory a frame may be missing, or only half of it sent: there is no way to go on with that.
  template <typename F>
  void safely(F &&f) noexcept {
    const Self self = this->shared_from_this();
    try {
      std::forward<F>(f)();
    } catch (...) {
      if (state_ == State::Open) server_->dispatch_error(self, detail::error_of(std::current_exception()));
      finish(state_ == State::Open ? kWsAbnormalClosure : close_code_);
    }
  }

  void start(std::string_view handshake) {
    append(std::as_bytes(std::span{handshake.data(), handshake.size()}));
    flush();
    if (state_ == State::Closed) return;
    if (!reactor_->wait_event(fd_, EventType::Read, [self = this->shared_from_this()](int) {
          const Self keep = self; // ending the connection destroys this callback
          if (!keep->goes_on_) keep->safely([&] { keep->on_readable(); });
        }, read_ticket_))
      return finish(kWsAbnormalClosure);
    wait_for_traffic(server_->config().ping_interval_ms, false);
  }

  // ── Receiving ─────────────────────────────────────────────────────────────

  void on_readable() {
    static thread_local std::array<uint8_t, 64 * 1024> scratch;
    // Other connections get their turn after this many reads, or 100 us.
    const detail::Stopwatch turn;
    if (std::exchange(has_frames_, false)) receive({});
    for (int i = 0; i < 16 && !has_frames_ && (i == 0 || !turn.is_over()); ++i) {
      if (state_ == State::Closed) return;
      const bool watched = reactor_->is_watching(fd_, EventType::Read, read_ticket_); // not any more if the end has come
      const ssize_t n = detail::recv_now(fd_, scratch.data(), scratch.size());
      if (n < 0 && errno == EINTR) continue;
      if (n < 0 && detail::would_block(errno)) return;
      if (n <= 0) {
        if (state_ == State::Open) {
          if (n < 0) server_->dispatch_error(this->shared_from_this(), last_error());
          return finish(kWsAbnormalClosure);
        }
        return finish(close_code_);
      }
      heard_ = true;
      receive({scratch.data(), static_cast<size_t>(n)});
      if (watched && static_cast<size_t>(n) < scratch.size() && !has_frames_) return; // it is empty, and what comes will be reported
    }
    if (state_ != State::Closed) go_on();
  }
  void go_on() {
    reactor_->post([self = this->shared_from_this()] {
      self->goes_on_ = false;
      self->safely([&] { self->on_readable(); });
    });
    goes_on_ = true;
  }
  /// What came together with the request. No event of the socket will tell of it.
  void receive_early(std::span<uint8_t> bytes) {
    receive(bytes);
    if (has_frames_ && state_ != State::Closed) go_on();
  }

  /// Bytes may be changed: payloads are unmasked in place.
  void receive(std::span<uint8_t> bytes) {
    if (state_ != State::Open) return;
    if (in_.empty()) {
      const size_t used = frames(bytes);
      if (state_ == State::Open) in_.assign(bytes.begin() + static_cast<std::ptrdiff_t>(used), bytes.end());
      return;
    }
    // Not insert(): GCC 14 warns about it (-Wstringop-overflow), also in the user's code.
    // Out of finish()'s reach: the application may end the connection while it reads the message.
    std::vector<uint8_t> all = std::exchange(in_, {});
    const size_t before = all.size();
    all.resize(before + bytes.size());
    if (!bytes.empty()) std::memcpy(all.data() + before, bytes.data(), bytes.size());
    const size_t used = frames(all);
    if (state_ != State::Open || (used == all.size() && all.capacity() > kKeepBuffer)) return;
    all.erase(all.begin(), all.begin() + static_cast<std::ptrdiff_t>(used));
    in_ = std::move(all);
  }

  /// @returns How many bytes the complete frames have.
  size_t frames(std::span<uint8_t> bytes) {
    size_t used = 0;
    const detail::Stopwatch turn;
    while (state_ == State::Open) {
      if (used != 0 && used != bytes.size() && turn.is_over()) {
        has_frames_ = true;
        break;
      }
      const std::span<uint8_t> rest = bytes.subspan(used);
      WebSocketHandler::Header h;
      const int r = WebSocketHandler::parse_header(rest, h);
      if (r == 0) break;
      const bool control = (std::to_underlying(h.opcode) & 0x8U) != 0;
      if (r < 0 || h.rsv != 0 || !h.masked || !is_known(h.opcode) || (control && (!h.fin || h.payload > 125)) ||
          (!control && (h.opcode == WsFrame::Opcode::Continuation) != in_message_)) {
        fail(WsCloseCode::ProtocolError);
        break;
      }
      if (!control && h.payload > server_->config().max_message_size - message_.size()) {
        fail(WsCloseCode::MessageTooBig);
        break;
      }
      if (rest.size() - h.size < h.payload) break;
      const std::span<uint8_t> payload = rest.subspan(h.size, static_cast<size_t>(h.payload));
      WebSocketHandler::xor_mask(payload.data(), payload.data(), payload.size(), h.key);
      used += h.size + payload.size();
      if (control) on_control(h.opcode, payload);
      else on_data(h, payload);
    }
    return used;
  }

  static bool is_known(WsFrame::Opcode op) noexcept {
    const unsigned v = std::to_underlying(op);
    return v <= 2 || (v >= 8 && v <= 10);
  }

  void on_control(WsFrame::Opcode op, std::span<const uint8_t> payload) {
    if (op == WsFrame::Opcode::Ping) {
      (void)send_frame(WsFrame::Opcode::Pong, std::as_bytes(payload));
    } else if (op == WsFrame::Opcode::Close) {
      uint16_t code = kWsNoStatus;
      if (!payload.empty()) {
        code = payload.size() < 2 ? uint16_t{0} : static_cast<uint16_t>(payload[0] << 8 | payload[1]);
        const bool allowed = (code >= 1000 && code <= 1014 && code != 1004 && code != 1005 && code != 1006) ||
                             (code >= 3000 && code <= 4999);
        if (!allowed) return fail(WsCloseCode::ProtocolError);
        if (!ws_is_valid_utf8(payload.data() + 2, payload.size() - 2)) return fail(WsCloseCode::InvalidPayload);
      }
      begin_close(code, {}, true);
    }
  }

  void on_data(const WebSocketHandler::Header& h, std::span<const uint8_t> payload) {
    if (!in_message_) is_text_ = h.opcode == WsFrame::Opcode::Text;
    if (h.fin && !in_message_) return deliver(payload);
    in_message_ = !h.fin;
    message_.insert(message_.end(), payload.begin(), payload.end());
    if (!h.fin) return;
    const std::vector<uint8_t> whole = std::exchange(message_, {});
    deliver(whole);
    if (message_.capacity() == 0 && whole.capacity() <= kKeepBuffer) message_.reserve(whole.capacity());
  }

  void deliver(std::span<const uint8_t> data) {
    if (is_text_ && server_->config().validate_utf8 && !ws_is_valid_utf8(data.data(), data.size()))
      return fail(WsCloseCode::InvalidPayload);
    server_->dispatch_message(this->shared_from_this(), WsMessage{is_text_, std::as_bytes(data)});
  }

  // ── Sending ───────────────────────────────────────────────────────────────

  bool send(WsFrame::Opcode op, std::span<const std::byte> payload) {
    if (Reactor::current() == reactor_) {
      if (state_ != State::Open) return false;
      const Self self = this->shared_from_this();
      return send_frame(op, payload);
    }
    reactor_->post([self = this->shared_from_this(), op, data = std::vector<std::byte>(payload.begin(), payload.end())] {
      if (self->state_ == State::Open) (void)self->send_frame(op, data);
    });
    return true;
  }

  bool send_frame(WsFrame::Opcode op, std::span<const std::byte> payload) {
    std::array<uint8_t, WebSocketHandler::kMaxHeaderBytes> bytes{};
    const size_t n = WebSocketHandler::encode_header(bytes.data(), op, payload.size());
    return send_parts(std::as_bytes(std::span(bytes).first(n)), payload);
  }

  bool send_parts(std::span<const std::byte> header, std::span<const std::byte> payload) {
    const size_t size = header.size() + payload.size();
    if (send_queue_size() + size > server_->config().max_send_queue) {
      server_->dispatch_error(this->shared_from_this(), std::make_error_code(std::errc::no_buffer_space));
      finish(std::to_underlying(WsCloseCode::TryAgainLater));
      return false;
    }
    size_t done = 0;
    if (send_queue_size() == 0) {
      ssize_t n = 0;
      std::array<std::byte, 1024> small; // NOLINT(cppcoreguidelines-pro-type-member-init)
      if (size <= small.size()) { // the copy costs less than what the system does for two parts
        std::memcpy(small.data(), header.data(), header.size());
        if (!payload.empty()) std::memcpy(small.data() + header.size(), payload.data(), payload.size());
        do n = detail::send_now(fd_, small.data(), size, detail::kNoSignal);
        while (n < 0 && errno == EINTR);
      } else {
        std::array<iovec, 2> parts{{{const_cast<std::byte*>(header.data()), header.size()},
                                    {const_cast<std::byte*>(payload.data()), payload.size()}}};
        msghdr m{};
        m.msg_iov = parts.data();
        m.msg_iovlen = 2;
        do n = ::sendmsg(fd_, &m, MSG_DONTWAIT | detail::kNoSignal);
        while (n < 0 && errno == EINTR);
      }
      if (n < 0 && !detail::would_block(errno)) {
        broken();
        return false;
      }
      done = n < 0 ? 0 : static_cast<size_t>(n);
      if (done == size) return true;
    }
    safely([&] {
      if (done < header.size()) append(header.subspan(done));
      append(payload.subspan(done > header.size() ? done - header.size() : 0));
      if (!waiting_to_write_) flush();
    });
    return state_ != State::Closed;
  }

  void append(std::span<const std::byte> bytes) {
    if (sent_ > out_.size() / 2) {
      out_.erase(out_.begin(), out_.begin() + static_cast<std::ptrdiff_t>(sent_));
      sent_ = 0;
    }
    out_.insert(out_.end(), bytes.begin(), bytes.end());
  }

  /// Write what the socket takes, and the rest when it takes more.
  void flush() {
    const detail::Stopwatch turn;
    while (sent_ < out_.size()) {
      if (turn.is_over()) { // others first
        if (writes_on_) return;
        reactor_->post([self = this->shared_from_this()] {
          self->writes_on_ = false;
          if (self->state_ != State::Closed) self->safely([&] { self->flush(); });
        });
        writes_on_ = true;
        return;
      }
      const ssize_t n = detail::send_now(fd_, out_.data() + sent_, std::min(out_.size() - sent_, detail::kMaxAtOnce), detail::kNoSignal);
      if (n >= 0) {
        sent_ += static_cast<size_t>(n);
      } else if (detail::would_block(errno)) {
        if (waiting_to_write_) return;
        waiting_to_write_ = true;
        if (!reactor_->register_event(fd_, EventType::Write, [self = this->shared_from_this()](int) {
              const Self keep = self;
              keep->safely([&] { keep->flush(); });
            }))
          finish(kWsAbnormalClosure);
        return;
      } else if (errno != EINTR) {
        return broken();
      }
    }
    out_.clear();
    sent_ = 0;
    if (out_.capacity() > kKeepBuffer) detail::give_memory_back(out_);
    if (waiting_to_write_) {
      waiting_to_write_ = false;
      (void)reactor_->unregister_event(fd_, EventType::Write);
    }
    if (state_ == State::Closing) close_sent();
  }

  void broken() {
    if (state_ == State::Open) server_->dispatch_error(this->shared_from_this(), last_error());
    finish(state_ == State::Open ? kWsAbnormalClosure : close_code_);
  }

  // ── Alive? ────────────────────────────────────────────────────────────────

  void wait_for_traffic(int ms, bool asked) {
    if (ms <= 0 || state_ == State::Closed) return;
    heard_ = false;
    auto r = reactor_->register_timer(ms, [self = this->shared_from_this(), asked](int) {
      const Self keep = self;
      keep->timer_ = -1;
      keep->on_timer(asked);
    });
    if (r) timer_ = *r;
    else finish(state_ == State::Open ? kWsAbnormalClosure : close_code_); // it would have no limit
  }

  void on_timer(bool asked) {
    if (state_ == State::Closing) return finish(close_code_);
    const WsServerConfig& cfg = server_->config();
    if (heard_) return wait_for_traffic(cfg.ping_interval_ms, false);
    if (asked) {
      server_->dispatch_error(this->shared_from_this(), std::make_error_code(std::errc::timed_out));
      return finish(kWsAbnormalClosure);
    }
    if (send_frame(WsFrame::Opcode::Ping, {})) wait_for_traffic(std::max(cfg.pong_timeout_ms, 1), true);
  }

  void stop_timer() {
    if (timer_ != -1) reactor_->unregister_timer(std::exchange(timer_, -1));
  }

  // ── The end ───────────────────────────────────────────────────────────────

  void fail(WsCloseCode code) { begin_close(std::to_underlying(code), {}, false); }

  void begin_close(uint16_t code, std::string_view reason, bool answer) {
    if (state_ != State::Open) return;
    state_ = State::Closing;
    close_code_ = code;
    peer_closed_ = answer;
    std::array<std::byte, 125> payload{};
    size_t size = 0;
    if (code != kWsNoStatus && code != kWsAbnormalClosure) {
      payload[0] = static_cast<std::byte>(code >> 8);
      payload[1] = static_cast<std::byte>(code & 0xFF);
      size_t n = std::min<size_t>(reason.size(), payload.size() - 2);
      while (n > 0 && !ws_is_valid_utf8(reinterpret_cast<const uint8_t*>(reason.data()), n)) --n;
      if (n > 0) std::memcpy(payload.data() + 2, reason.data(), n);
      size = 2 + n;
    }
    stop_timer();
    wait_for_traffic(std::max(server_->config().close_timeout_ms, 1), false);
    if (state_ == State::Closed) return;
    if (send_frame(WsFrame::Opcode::Close, std::span(payload).first(size)) && send_queue_size() == 0) close_sent();
  }

  /// The one that sent Close first waits for the other. Closing the socket while there is
  /// something unread in it could destroy what was sent.
  void close_sent() {
    if (state_ != State::Closing) return;
    if (peer_closed_) return finish(close_code_);
    ::shutdown(fd_, SHUT_WR);
  }

  void finish(uint16_t code) {
    if (state_ == State::Closed) return;
    const Self self = this->shared_from_this();
    state_ = State::Closed;
    // Not only unregister_event(): whoever has the last handle closes the socket, perhaps in another thread, and the
    // reactor must not touch its number any more.
    reactor_->forget(fd_);
    waiting_to_write_ = false;
    stop_timer();
    detail::shut(fd_); // the application may keep this object, and with it the socket
    detail::give_memory_back(in_);
    detail::give_memory_back(message_);
    detail::give_memory_back(out_);
    sent_ = 0;
    server_->on_finished(self, code);
  }

  static std::error_code last_error() noexcept { return {errno, std::system_category()}; }

  uint64_t       id_;
  int            fd_;
  State          state_            = State::Open;
  bool           peer_closed_      = false;
  bool           waiting_to_write_ = false;
  bool has_frames_ = false;      // in in_, whole ones: 100 us were over
  bool goes_on_ = false;         // on_readable() will be called
  bool writes_on_ = false;       // flush() will be called
  uint64_t       read_ticket_ = 0;
  bool           heard_            = false; // since the timer was set
  bool           in_message_       = false; // more fragments to come
  bool           is_text_          = false;
  uint16_t       close_code_       = 0;
  int            timer_            = -1;
  Reactor*       reactor_;
  WsServer<Ctx>* server_;
  std::vector<uint8_t>   in_;       // the beginning of a frame
  std::vector<uint8_t>   message_;  // the fragments so far
  std::vector<std::byte> out_;      // to be sent, from sent_
  size_t                 sent_ = 0;
  std::vector<std::string> rooms_;
  SocketAddr     remote_;
  [[no_unique_address]] Ctx ctx_{};
};

/**
 * @brief Callbacks, all run on the server's thread. Each is optional.
 *
 * One that throws ends its connection with code 1011, and no other. The exception is reported, see
 * `set_unhandled_exception_handler()`.
 */
template <class Ctx = std::monostate>
struct WsHandlers {
  /// A connection.
  using Conn = std::shared_ptr<WsConnection<Ctx>>;
  /// A connection has been opened.
  std::function<void(Conn)> on_open{};
  /// A message has arrived.
  std::function<void(Conn, WsMessage)> on_message{};
  /** @brief Last callback of a connection. The code comes from the client, from `close()`, or is
   *         `kWsAbnormalClosure`. */
  std::function<void(Conn, uint16_t)> on_close{};
  /** @brief A socket error, a full send queue or no answer. `on_close` follows. */
  std::function<void(Conn, std::error_code)> on_error{};
  /**
   * @brief Decide about a connection. False refuses it with 403.
   *
   * A browser sends the cookies of your site with a WebSocket request of *any* site: if you rely
   * on cookies, compare the `Origin` header here. To choose one of the protocols in the request
   * header `Sec-WebSocket-Protocol`, assign it to `protocol`.
   */
  std::function<bool(const Request& req, std::string& protocol)> on_request{};
};

/// Accepts WebSocket connections and calls the handlers for them. All in one thread, except where a function says otherwise.
template <class Ctx = std::monostate>
class WsServer {
public:
  /// A connection.
  using Conn = std::shared_ptr<WsConnection<Ctx>>;

  /// Does nothing before listen() or the first connection that it is given.
  explicit WsServer(WsHandlers<Ctx> handlers, WsServerConfig cfg = {})
      : handlers_(std::move(handlers)), cfg_(cfg) {}
  WsServer(const WsServer&)            = delete;
  WsServer& operator=(const WsServer&) = delete;

  /** @brief Ends all connections. On the thread of the reactor, or when that has ended. */
  ~WsServer() {
    while (!conns_.empty()) { // each takes itself out
      const Conn c = conns_.begin()->second;
      c->finish(std::to_underlying(WsCloseCode::GoingAway));
    }
  }

  /// The settings.
  [[nodiscard]] const WsServerConfig& config() const noexcept { return cfg_; }
  /// Connections that are open.
  [[nodiscard]] size_t connection_count() const noexcept { return conns_.size(); }
  /** @brief The connection, or null if it has ended. */
  [[nodiscard]] Conn find(uint64_t id) const {
    const auto it = conns_.find(id);
    return it == conns_.end() ? nullptr : it->second;
  }

  /**
   * @brief Turn a request into a WebSocket connection, on this thread.
   *
   * @param fd    The socket. It belongs to the server from now on, also after an error.
   * @param req   The request. If it is not one for a WebSocket it is refused.
   * @param early Bytes that have already been read behind the request.
   */
  [[nodiscard]] Result<void> serve_connection(int fd, const Request& req, SocketAddr remote = {},
                                              std::string_view early = {}) {
    const auto refuse = [fd](std::string_view response, std::errc e) -> Result<void> {
      if (!response.empty()) (void)::send(fd, response.data(), response.size(), MSG_DONTWAIT | detail::kNoSignal);
      ::close(fd);
      return unexpected(std::make_error_code(e));
    };
    Reactor* r = Reactor::current();
    if (r == nullptr) return refuse({}, std::errc::operation_not_permitted);
    const std::string_view key = req.header("Sec-WebSocket-Key");
    if (req.method() != Method::Get || !header_has_token(req.header("Upgrade"), "websocket") ||
        !header_has_token(req.header("Connection"), "upgrade") || key.size() != 24 || !key.ends_with("=="))
      return refuse("HTTP/1.1 400 Bad Request\r\nConnection: close\r\nContent-Length: 0\r\n\r\n",
                    std::errc::invalid_argument);
    if (req.header("Sec-WebSocket-Version") != "13")
      return refuse("HTTP/1.1 426 Upgrade Required\r\nSec-WebSocket-Version: 13\r\nUpgrade: websocket\r\n"
                    "Connection: Upgrade, close\r\nContent-Length: 0\r\n\r\n",
                    std::errc::protocol_not_supported);
    if (conns_.size() >= cfg_.max_connections)
      return refuse("HTTP/1.1 503 Service Unavailable\r\nConnection: close\r\nContent-Length: 0\r\n\r\n",
                    std::errc::too_many_files_open);
    std::string protocol;
    bool wanted = true;
    if (handlers_.on_request && !detail::guarded([&] { wanted = handlers_.on_request(req, protocol); }))
      return refuse("HTTP/1.1 500 Internal Server Error\r\nConnection: close\r\nContent-Length: 0\r\n\r\n",
                    std::errc::state_not_recoverable);
    if (!wanted)
      return refuse("HTTP/1.1 403 Forbidden\r\nConnection: close\r\nContent-Length: 0\r\n\r\n",
                    std::errc::permission_denied);

    if (net::set_nonblock_cloexec(fd) != 0) return refuse({}, std::errc::bad_file_descriptor);
    net::no_sigpipe(fd);
    if (cfg_.tcp_nodelay) {
      const int on = 1;
      ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &on, sizeof(on));
    }
    std::string response;
    Conn conn;
    try {
      response = "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                 "Sec-WebSocket-Accept: ";
      response += WebSocketHandler::compute_accept_key(key);
      if (!protocol.empty() && header_has_token(req.header("Sec-WebSocket-Protocol"), protocol))
        response.append("\r\nSec-WebSocket-Protocol: ").append(protocol);
      response += "\r\n\r\n";
      conns_.reserve(conns_.size() + 1);
      conn = std::make_shared<WsConnection<Ctx>>(typename WsConnection<Ctx>::PrivateTag{}, next_id_++, fd, r, this, remote);
    } catch (...) { // no memory, or the constructor of `Ctx` has thrown
      return refuse("HTTP/1.1 503 Service Unavailable\r\nConnection: close\r\nContent-Length: 0\r\n\r\n",
                    std::errc::not_enough_memory);
    }
    try {
      conns_.emplace(conn->id(), conn);
    } catch (const std::bad_alloc&) { // `conn` closes the socket
      return unexpected(std::make_error_code(std::errc::not_enough_memory));
    }
    if (handlers_.on_open) opening_ = conn->id();
    conn->safely([&] { conn->start(response); });
    opening_ = 0;
    if (conn->state_ == WsConnection<Ctx>::State::Closed) return unexpected(std::make_error_code(std::errc::connection_reset));
    if (handlers_.on_open && !detail::guarded([&] { handlers_.on_open(conn); })) conn->fail(WsCloseCode::InternalError);
    if (!early.empty())
      conn->safely([&] {
        std::vector<uint8_t> bytes(early.begin(), early.end());
        conn->receive_early(bytes);
      });
    return {};
  }

  /**
   * @brief Accept connections on this thread until `stop()`. Port 0: any free one, see `port()`.
   */
  [[nodiscard]] Task<Result<void>> listen(uint16_t port) {
    SocketAddr any;
    any.port_ = port;
    co_return co_await acceptor_.run(any, [this](int fd, SocketAddr remote) {
      std::coroutine_handle<> h;
      try {
        Task<void> t = handshake(this, fd, remote, cfg_.handshake_timeout_ms, std::weak_ptr(alive_));
        h = t.handle;
        t.detach();
      } catch (...) {
        ::close(fd);
        throw;
      }
      h.resume();
    });
  }

  /**
   * @brief End `listen()`. Existing connections stay open, see `close_all()`.
   *
   * From any thread. Called before `listen()`, it makes that return at once.
   */
  void stop() { acceptor_.stop(); }

  /// The port of listen(), 0 before that.
  [[nodiscard]] uint16_t port() const noexcept { return acceptor_.port(); }

  // ── Sending to many ───────────────────────────────────────────────────────

  /// A text to all connections.
  void broadcast_text(std::string_view msg) {
    send_to(everyone(), WsFrame::Opcode::Text, std::as_bytes(std::span{msg.data(), msg.size()}));
  }
  /// Bytes to all connections.
  void broadcast_binary(std::span<const std::byte> data) { send_to(everyone(), WsFrame::Opcode::Binary, data); }

  /// Add a connection to a room, which begins to exist with the first. Nothing happens if there is no such connection.
  void join_room(uint64_t conn_id, std::string_view room) {
    const Conn c = find(conn_id);
    if (!c) return;
    auto it = rooms_.find(room);
    if (it == rooms_.end()) it = rooms_.emplace(std::string(room), std::unordered_set<uint64_t>{}).first;
    try {
      if (!it->second.insert(conn_id).second) return;
      c->rooms_.emplace_back(room);
    } catch (...) { // it is in both lists, or in none
      remove_from(room, conn_id);
      throw;
    }
  }

  /// Remove a connection from a room.
  void leave_room(uint64_t conn_id, std::string_view room) {
    remove_from(room, conn_id);
    if (const Conn c = find(conn_id)) std::erase(c->rooms_, room);
  }

  /// A text to all in a room.
  void broadcast_room_text(std::string_view room, std::string_view msg) {
    send_to(members(room), WsFrame::Opcode::Text, std::as_bytes(std::span{msg.data(), msg.size()}));
  }
  /// Bytes to all in a room.
  void broadcast_room_binary(std::string_view room, std::span<const std::byte> data) {
    send_to(members(room), WsFrame::Opcode::Binary, data);
  }

  /// How many are in a room.
  [[nodiscard]] size_t room_size(std::string_view room) const {
    const auto it = rooms_.find(room);
    return it == rooms_.end() ? 0 : it->second.size();
  }

  /// `WsConnection::close()` for all.
  void close_all(WsCloseCode code = WsCloseCode::GoingAway) {
    try {
      for (const Conn& c : everyone()) c->close(code);
    } catch (const std::bad_alloc&) { // no list then: one after the other, looking from the beginning each time
      for (Conn next = first_open(); next; next = first_open()) (void)detail::guarded([&] { next->close(code); });
    }
  }

private:
  friend class WsConnection<Ctx>;

  Conn first_open() const noexcept {
    for (const auto& [id, c] : conns_)
      if (c->is_open()) return c;
    return nullptr;
  }
  // Callbacks may add and remove connections, so none of these lists is walked while they run.
  std::vector<Conn> everyone() const {
    std::vector<Conn> v;
    v.reserve(conns_.size());
    for (const auto& [id, c] : conns_) v.push_back(c);
    return v;
  }
  std::vector<Conn> members(std::string_view room) const {
    std::vector<Conn> v;
    if (const auto it = rooms_.find(room); it != rooms_.end()) {
      v.reserve(it->second.size());
      for (const uint64_t id : it->second)
        if (Conn c = find(id)) v.push_back(std::move(c));
    }
    return v;
  }

  static void send_to(const std::vector<Conn>& conns, WsFrame::Opcode op, std::span<const std::byte> payload) {
    std::array<uint8_t, WebSocketHandler::kMaxHeaderBytes> bytes{};
    const auto header =
        std::as_bytes(std::span(bytes).first(WebSocketHandler::encode_header(bytes.data(), op, payload.size())));
    for (const Conn& c : conns)
      if (c->is_open()) (void)c->send_parts(header, payload);
  }

  void remove_from(std::string_view room, uint64_t id) {
    const auto it = rooms_.find(room);
    if (it == rooms_.end()) return;
    it->second.erase(id);
    if (it->second.empty()) rooms_.erase(it);
  }

  void dispatch_message(const Conn& c, const WsMessage& m) {
    if (handlers_.on_message && !detail::guarded([&] { handlers_.on_message(c, m); })) c->fail(WsCloseCode::InternalError);
  }
  void dispatch_error(const Conn& c, std::error_code ec) {
    if (handlers_.on_error && opening_ != c->id()) (void)detail::guarded([&] { handlers_.on_error(c, ec); });
  }
  void on_finished(const Conn& c, uint16_t code) {
    conns_.erase(c->id());
    for (const std::string& room : c->rooms_) remove_from(room, c->id());
    c->rooms_.clear();
    if (handlers_.on_close && opening_ != c->id()) (void)detail::guarded([&] { handlers_.on_close(c, code); });
  }

  /// Reads the request of a connection from listen(). `server` may end before it does.
  static Task<void> handshake(WsServer* server, int fd, SocketAddr remote, int timeout_ms, std::weak_ptr<int> alive) {
    struct Socket {
      int fd;
      int timer = -1;
      ~Socket() {
        no_limit();
        if (fd >= 0) ::close(fd);
      }
      void no_limit() {
        if (timer != -1) Reactor::current()->unregister_timer(std::exchange(timer, -1));
      }
    } socket{fd};
    if (timeout_ms > 0) {
      auto r = Reactor::current()->register_timer(timeout_ms, [&socket](int) {
        socket.timer = -1;
        detail::shut(socket.fd); // ends the read
      });
      if (!r) co_return; // it might stay for ever
      socket.timer = *r;
    }
    try {
    std::string in;
    HttpParser parser;
    Request req;
    size_t size = 0;
    for (std::array<char, 4096> buf; size == 0;) {
      const IoResult n = co_await async_recv(fd, buf.data(), buf.size());
      if (n.value <= 0) break;
      in.append(buf.data(), static_cast<size_t>(n.value));
      const auto r = parser.parse(in, req);
      if (!r) break;
      size = *r;
    }
    socket.no_limit();
    if (size == 0 || alive.expired()) {
      if (parser.error_status() != 0) {
        static constexpr std::string_view kBad = "HTTP/1.1 400 Bad Request\r\nConnection: close\r\nContent-Length: 0\r\n\r\n";
        (void)::send(fd, kBad.data(), kBad.size(), MSG_DONTWAIT | detail::kNoSignal);
      }
      co_return;
    }
    (void)server->serve_connection(std::exchange(socket.fd, -1), req, remote, std::string_view(in).substr(size));
    } catch (...) {
      detail::report_exception();
    }
  }

  struct Hash {
    using is_transparent = void;
    size_t operator()(std::string_view s) const noexcept { return std::hash<std::string_view>{}(s); }
  };

  WsHandlers<Ctx> handlers_;
  WsServerConfig  cfg_;
  uint64_t        next_id_ = 1;
  uint64_t        opening_ = 0; // no callbacks before on_open
  std::unordered_map<uint64_t, Conn> conns_;
  std::unordered_map<std::string, std::unordered_set<uint64_t>, Hash, std::equal_to<>> rooms_;
  std::shared_ptr<int> alive_ = std::make_shared<int>();
  Acceptor        acceptor_; // last: its end resumes listen()
};

} // namespace qbuem

/** @} */
