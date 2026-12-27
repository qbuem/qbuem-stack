#pragma once

/**
 * @file qbuem/net/rudp_socket.hpp
 * @brief RudpSocket and RudpListener — messages over UDP that arrive, once each.
 * @defgroup qbuem_rudp Reliable UDP
 * @ingroup qbuem_net
 *
 * @code
 * // Server
 * auto listener = RudpListener::bind(*SocketAddr::from_ipv4("0.0.0.0", 7000));
 * while (auto socket = co_await listener->accept()) serve(std::move(*socket));
 *
 * // Client
 * auto socket = co_await RudpSocket::connect(*SocketAddr::from_ipv4("192.0.2.1", 7000));
 * if (!socket) co_return socket.error();
 * co_await socket->send(std::as_bytes(std::span{text}));
 * auto message = co_await socket->recv();       // Result<std::optional<std::vector<std::byte>>>
 * co_await socket->close();                     // returns when everything has arrived
 * @endcode
 *
 * When to use it: for messages that should not wait for each other (`RudpConfig::ordered = false`),
 * or that must not be held up by TCP's timers when a datagram is lost.
 * When not: for bulk data, TCP is faster, because the kernel does its work. Nothing is encrypted:
 * who can read the traffic can also change it. The numbers of a connection only keep out those
 * who cannot. The protocol is our own: both ends have to use this library.
 *
 * Use an object on the thread of the reactor where it was made.
 * @{
 */

#include <qbuem/common.hpp>
#include <qbuem/core/awaiters.hpp>
#include <qbuem/core/reactor.hpp>
#include <qbuem/core/ring_queue.hpp>
#include <qbuem/core/task.hpp>
#include <qbuem/crypto/random.hpp>
#include <qbuem/crypto/siphash.hpp>
#include <qbuem/net/rudp.hpp>
#include <qbuem/net/socket_addr.hpp>
#include <qbuem/net/socket_compat.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <cerrno>
#include <chrono>
#include <coroutine>
#include <cstdint>
#include <cstring>
#include <deque>
#include <memory>
#include <optional>
#include <span>
#include <sys/socket.h>
#include <unistd.h>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace qbuem {

namespace rudp {

struct Connection;

/// A coroutine that waits for something. It is in one list at a time, and that needs no memory.
struct Waiter {
  std::coroutine_handle<> handle;  ///< Itself.
  Connection *connection = nullptr; ///< On which it waits.
  bool (*is_over)(Connection &) = nullptr; ///< Null: once it is to be resumed, it is.
  Waiter *next = nullptr;          ///< In the list.
  Waiter *before = nullptr;        ///< In the list.
  class WaitList *list = nullptr;  ///< Where it is, or null.
};
/// Those that wait, the longest first.
class WaitList {
public:
  WaitList() = default;
  WaitList(const WaitList &) = delete;
  WaitList &operator=(const WaitList &) = delete;
  /// Who has waited longest, or null.
  [[nodiscard]] Waiter *front() const noexcept { return first_; }
  /// It is in no list now.
  void push_back(Waiter &w) noexcept {
    w.list = this;
    w.next = nullptr;
    w.before = last_;
    (last_ != nullptr ? last_->next : first_) = &w;
    last_ = &w;
  }
  /// From wherever it is. Does nothing if that is nowhere.
  static void remove(Waiter &w) noexcept {
    WaitList *const l = std::exchange(w.list, nullptr);
    if (l == nullptr) return;
    (w.before != nullptr ? w.before->next : l->first_) = w.next;
    (w.next != nullptr ? w.next->before : l->last_) = w.before;
  }

private:
  Waiter *first_ = nullptr;
  Waiter *last_ = nullptr;
};

/// A connection and what its Endpoint needs to know about it.
struct Connection : std::enable_shared_from_this<Connection> {
  /// @param opened_here By this side.
  /// @param a The other side.
  Connection(const RudpConfig &config, uint32_t local, uint32_t peer, bool opened_here, const sockaddr_storage &a,
             socklen_t size)
      : link(config, local, peer, opened_here, Clock::now()), address(a), address_size(size) {}
  /// The protocol.
  Link link;
  /// The other side.
  sockaddr_storage address;
  /// Bytes of `address`.
  socklen_t address_size;
  /// Coroutines that wait for something.
  WaitList waiters;
  /// In the reactor, -1 for none.
  int timer = -1;
  /// When `timer` will go off.
  Clock::time_point timer_at;
  /// Ended with an error by this side.
  bool aborted = false;
  bool detached = false; ///< Nobody has the socket any more. What was sent is still delivered.
  bool touched = false; ///< Something has arrived for it in this turn.
};

/// Do they mean the same host and port?
inline bool same_address(const sockaddr_storage &a, const sockaddr_storage &b) noexcept {
  if (a.ss_family != b.ss_family) return false;
  if (a.ss_family == AF_INET) {
    const auto &x = reinterpret_cast<const sockaddr_in &>(a);
    const auto &y = reinterpret_cast<const sockaddr_in &>(b);
    return x.sin_port == y.sin_port && x.sin_addr.s_addr == y.sin_addr.s_addr;
  }
  const auto &x = reinterpret_cast<const sockaddr_in6 &>(a);
  const auto &y = reinterpret_cast<const sockaddr_in6 &>(b);
  return x.sin6_port == y.sin6_port && x.sin6_scope_id == y.sin6_scope_id &&
         std::memcmp(&x.sin6_addr, &y.sin6_addr, sizeof(in6_addr)) == 0;
}

/// A UDP socket and its connections. Lives as long as one of them, or the listener.
class Endpoint : public std::enable_shared_from_this<Endpoint> {
public:
  /// Shared by its connections and the listener.
  using Ptr = std::shared_ptr<Endpoint>;
  /// Shared by the socket and its Endpoint.
  using ConnectionPtr = std::shared_ptr<Connection>;

  /// Make a UDP socket.
  /// @param remote The only one to talk to, null for a listener.
  static Result<Ptr> open(const SocketAddr &local, const SocketAddr *remote, const RudpConfig &config, size_t backlog,
                          bool reuse_port = false) {
    Reactor *reactor = Reactor::current();
    if (reactor == nullptr) return std::unexpected(std::make_error_code(std::errc::operation_not_permitted));
    if (local.family() == SocketAddr::Family::Unix || (remote != nullptr && remote->family() != local.family()))
      return std::unexpected(std::make_error_code(std::errc::address_family_not_supported));
    auto e = std::make_shared<Endpoint>();
    const auto failed = [] { return std::unexpected(std::error_code(errno, std::system_category())); };
    e->fd_ = net::make_socket(local.family() == SocketAddr::Family::IPv6 ? AF_INET6 : AF_INET, SOCK_DGRAM, 0);
    if (e->fd_ < 0) return failed();
    for (const int option : {SO_RCVBUF, SO_SNDBUF}) { // as much as the system allows of it
      const int size = 1 << 20;
      ::setsockopt(e->fd_, SOL_SOCKET, option, &size, sizeof(size));
    }
    const int on = 1;
    if (reuse_port && ::setsockopt(e->fd_, SOL_SOCKET, SO_REUSEPORT, &on, sizeof(on)) != 0) return failed();
    sockaddr_storage a{};
    socklen_t size = 0;
    if (auto r = local.to_sockaddr(a, size); !r) return std::unexpected(r.error());
    if (::bind(e->fd_, reinterpret_cast<const sockaddr *>(&a), size) != 0) return failed();
    if (remote != nullptr) { // the kernel drops what others send, and tells if nobody listens there
      if (auto r = remote->to_sockaddr(a, size); !r) return std::unexpected(r.error());
      if (::connect(e->fd_, reinterpret_cast<const sockaddr *>(&a), size) != 0) return failed();
      e->is_client_ = true;
    }
    std::array<uint64_t, 2> key{};
    if (auto r = crypto::random_fill(std::span(reinterpret_cast<uint8_t *>(key.data()), sizeof(key))); !r)
      return std::unexpected(r.error());
    e->key_ = key;
    e->config_ = config;
    e->backlog_ = backlog;
    e->listening_ = remote == nullptr;
    e->reactor_ = reactor;
    e->scratch_.resize(rudp::Link(config, 0, 0, false, Clock::now()).max_datagram()); // now, so that later nothing can fail for it
    e->unsent_.reserve(e->scratch_.size());
    if (auto r = reactor->register_event(e->fd_, EventType::Read, [e](int) { e->on_readable(); }); !r)
      return std::unexpected(r.error());
    return e;
  }

  Endpoint() = default;
  Endpoint(const Endpoint &) = delete;
  Endpoint &operator=(const Endpoint &) = delete;
  ~Endpoint() {
    if (fd_ >= 0) ::close(fd_);
  }

  // ── Client: opening ──────────────────────────────────────────────────────

  /// To be awaited: opens the connection of a client.
  struct Opening {
    /// Where.
    Endpoint *endpoint;
    /// Who waits.
    Waiter me{};
    /// Number of the connection here.
    uint32_t id = 0;
    /// In the reactor, -1 for none.
    int timer = -1;
    /// Until the next try. Doubled each time.
    std::chrono::milliseconds interval{200};
    /// Then it gives up.
    Clock::time_point until;
    /// What it will give.
    Result<ConnectionPtr> result = std::unexpected(std::make_error_code(std::errc::operation_canceled));

    [[nodiscard]] bool await_ready() const noexcept { return false; }
    void await_suspend(std::coroutine_handle<> h) {
      me.handle = h;
      endpoint->opening_ = this;
      until = detail::later(Clock::now(), endpoint->config_.connect_timeout);
      id = static_cast<uint32_t>(endpoint->key_[0]);
      knock();
    }
    Result<ConnectionPtr> await_resume() noexcept { return std::move(result); }
    ~Opening() {
      WaitList::remove(me);
      if (endpoint->opening_ != this) return;
      endpoint->opening_ = nullptr;
      stop_timer();
    }
    /// No more tries.
    void stop_timer() {
      if (timer >= 0) (void)endpoint->reactor_->unregister_timer(std::exchange(timer, -1));
    }
    /// Ask the server, and try again later.
    void knock() {
      const std::chrono::nanoseconds left = until - Clock::now();
      if (left.count() > 0) {
        Header h;
        h.flags = Syn;
        h.from = id;
        endpoint->say(h, nullptr, 0);
      }
      const auto wait = std::clamp<std::chrono::nanoseconds>(left, std::chrono::nanoseconds(0), interval);
      interval *= 2;
      auto t = endpoint->reactor_->register_timer(wait, [this](int) {
        timer = -1;
        if (Clock::now() < until) knock();
        else finish(std::unexpected(std::make_error_code(std::errc::timed_out)));
      });
      if (t) timer = *t;
      else { // without one it might wait for ever
        endpoint->opening_ = nullptr;
        result = std::unexpected(t.error());
        endpoint->resume_.push_back(me);
        endpoint->go_on_later();
      }
    }
    /// Resume who waits. It may destroy this.
    void finish(Result<ConnectionPtr> r) {
      endpoint->opening_ = nullptr;
      stop_timer();
      result = std::move(r);
      me.handle.resume(); // last
    }
  };

  // ── Server: accepting ────────────────────────────────────────────────────

  /// To be awaited: until a connection has come, or listening has ended.
  struct Accept {
    /// Where.
    Endpoint *endpoint;
    /// Who waits. Without a handle: nobody yet.
    Waiter me{};
    [[nodiscard]] bool await_ready() const noexcept { return !endpoint->accepted_.empty() || !endpoint->listening_; }
    void await_suspend(std::coroutine_handle<> h) noexcept {
      me.handle = h;
      endpoint->accepting_.push_back(me);
    }
    void await_resume() const noexcept {}
    ~Accept() { WaitList::remove(me); }
  };
  /// The next connection, or null: wait for `Accept`.
  ConnectionPtr take_accepted() {
    if (accepted_.empty()) return nullptr;
    auto c = std::move(accepted_.front());
    accepted_.pop_front();
    return c;
  }
  /// Does it take new connections?
  [[nodiscard]] bool is_listening() const noexcept { return listening_; }
  /// No new connections. Those that nobody has accepted are ended.
  void stop_listening() {
    const auto self = shared_from_this();
    if (!std::exchange(listening_, false)) return;
    while (const auto c = take_accepted()) abort(*c);
    while (Waiter *const a = accepting_.front()) to_resume(*a);
    finish();
  }

  // ── Connections ──────────────────────────────────────────────────────────

  /**
   * What the calls of a socket return, to be awaited: the result if it was there at once, else the
   * wait for it. Can be moved before it is awaited. No allocation, unless it becomes a `Task`.
   *
   * `Op::is_over(connection)` tells whether `op(endpoint, connection)` can give the result.
   */
  template <typename T, typename Op>
  class [[nodiscard]] Call : Waiter {
  public:
    /// @param op Gives the result, see above.
    Call(Endpoint &e, Connection &c, Op op) : Waiter{{}, &c, Op::is_over}, endpoint_(&e), op_(op) { try_now(); }
    /// The result is known.
    explicit Call(T result) : Waiter{}, result_(std::move(result)) {}
    Call(Call &&) noexcept = default;
    Call &operator=(Call &&) = delete;
    Call(const Call &) = delete;
    Call &operator=(const Call &) = delete;
    ~Call() {
      if (handle) WaitList::remove(*this); // otherwise it has not waited
    }

    [[nodiscard]] bool await_ready() {
      if (!result_) try_now();
      return result_.has_value();
    }
    void await_suspend(std::coroutine_handle<> h) {
      keep_endpoint_ = endpoint_->shared_from_this();
      keep_connection_ = connection->shared_from_this();
      connection->waiters.push_back(*this);
      handle = h;
    }
    T await_resume() {
      if (!result_) result_.emplace(op_(*endpoint_, *connection));
      return std::move(*result_);
    }
    /// For code that wants a `Task`.
    operator Task<T>() && { // NOLINT(google-explicit-constructor)
      return [](Call c) -> Task<T> { co_return co_await c; }(std::move(*this));
    }

  private:
    void try_now() {
      if (is_over(*connection)) result_.emplace(op_(*endpoint_, *connection));
    }
    Endpoint *endpoint_ = nullptr;
    Op op_{};
    std::optional<T> result_;
    Ptr keep_endpoint_; // while it waits
    ConnectionPtr keep_connection_;
  };

  /// Send what the connection has to send, and wake up who waits for it.
  void update(Connection &c) {
    const auto self = shared_from_this();
    pump(c);
    finish();
  }
  /// End a connection at once. The other side is told.
  void abort(Connection &c) {
    if (!c.link.error() && !is_gone(c)) {
      Header h;
      h.flags = Rst;
      h.to = c.link.peer_id();
      h.from = c.link.local_id();
      say(h, &c.address, c.address_size);
    }
    c.aborted = true;
    pump(c);
  }
  /// Nobody has the socket any more: deliver what was sent, and say goodbye.
  void drop_socket(Connection &c) {
    c.detached = true;
    c.link.close();
    update(c);
  }
  /// Where it is bound to.
  [[nodiscard]] Result<SocketAddr> local_address() const noexcept {
    sockaddr_storage a{};
    socklen_t size = sizeof(a);
    if (::getsockname(fd_, reinterpret_cast<sockaddr *>(&a), &size) != 0)
      return std::unexpected(std::error_code(errno, std::system_category()));
    return SocketAddr::from_sockaddr(a);
  }

private:
  static constexpr int kDatagramsPerTurn = 128;
  static constexpr auto kEpoch = std::chrono::seconds(10);

  [[nodiscard]] bool is_gone(const Connection &c) const noexcept { return !connections_.contains(c.link.local_id()); }

  // The number of a connection that a client at this address opens now, or did `ago` epochs before.
  [[nodiscard]] uint32_t number_for(const sockaddr_storage &a, uint32_t client, unsigned ago) const noexcept {
    std::array<std::byte, 40> text{};
    const uint64_t epoch = static_cast<uint64_t>(Clock::now().time_since_epoch() / kEpoch) - ago;
    std::memcpy(text.data(), &epoch, 8);
    std::memcpy(text.data() + 8, &client, 4);
    if (a.ss_family == AF_INET) {
      const auto &v4 = reinterpret_cast<const sockaddr_in &>(a);
      std::memcpy(text.data() + 12, &v4.sin_port, 2);
      std::memcpy(text.data() + 16, &v4.sin_addr, 4);
    } else {
      const auto &v6 = reinterpret_cast<const sockaddr_in6 &>(a);
      std::memcpy(text.data() + 12, &v6.sin6_port, 2);
      std::memcpy(text.data() + 16, &v6.sin6_addr, 16);
      std::memcpy(text.data() + 32, &v6.sin6_scope_id, 4);
    }
    return static_cast<uint32_t>(crypto::siphash(key_, std::span<const std::byte>(text)));
  }

  void on_readable() {
    const auto self = shared_from_this();
    std::array<std::byte, 65'536> buffer; // NOLINT(cppcoreguidelines-pro-type-member-init): written by recvfrom
    std::error_code refused;
    bool is_more = true;
    for (int n = 0; n < kDatagramsPerTurn && fd_ >= 0; ++n) {
      if (accepted_.size() >= backlog_ && resume_.front() != nullptr) break; // accept() can make room
      sockaddr_storage from{};
      socklen_t size = sizeof(from);
      const ssize_t got = ::recvfrom(fd_, buffer.data(), buffer.size(), MSG_DONTWAIT, reinterpret_cast<sockaddr *>(&from), &size);
      if (got >= 0) {
        try {
          take({buffer.data(), static_cast<size_t>(got)}, from, size);
        } catch (const std::bad_alloc &) {} // NOLINT(bugprone-empty-catch): as if it had been lost on the way, so it comes again
        continue;
      }
      if (detail::would_block(errno)) {
        is_more = false;
        break;
      }
      if (errno != EINTR) refused = {errno, std::system_category()}; // reported once, the next call goes on
    }
    if (is_more) go_on_later(); // let the others have a turn
    if (opening_ != nullptr && refused) return opening_->finish(std::unexpected(refused));
    // First those who wait for a message: if they answer at once, the confirmation goes with that.
    turn_.swap(touched_);
    for (const auto &c : turn_) {
      c->touched = false;
      wake(*c);
    }
    finish();
    for (const auto &c : turn_) pump(*c);
    turn_.clear();
    finish();
  }

  void take(Bytes datagram, const sockaddr_storage &from, socklen_t size) {
    Header h;
    const size_t head = h.decode(datagram);
    if (head == 0) return;
    if (opening_ != nullptr) {
      if ((h.flags & (Syn | Ack)) != (Syn | Ack) || h.to != opening_->id) {
        if ((h.flags & Rst) != 0 && h.to == opening_->id)
          opening_->finish(std::unexpected(std::make_error_code(std::errc::connection_refused)));
        return;
      }
      auto c = std::make_shared<Connection>(config_, h.to, h.from, true, sockaddr_storage{}, 0);
      make_room();
      connections_.emplace(h.to, c);
      touch(c);
      opening_->result = c;
      resume_.push_back(opening_->me);
      opening_->stop_timer();
      opening_ = nullptr;
      return;
    }
    if ((h.flags & Syn) != 0 && h.to == 0) {
      if (!listening_ || connections_.size() >= config_.max_connections) return; // so that connect() does not say it is open
      Header answer;
      answer.flags = Syn | Ack;
      answer.to = h.from;
      answer.from = number_for(from, h.from, 0);
      if (answer.from != 0) say(answer, &from, size);
      return;
    }
    auto it = connections_.find(h.to);
    if (it == connections_.end()) {
      if ((h.flags & Rst) != 0) return;
      const bool is_new = (h.flags & Syn) != 0 && listening_ && !closed_now_.contains(h.to) && !closed_before_.contains(h.to) &&
                          (h.to == number_for(from, h.from, 0) || h.to == number_for(from, h.from, 1));
      if (!is_new) {
        Header answer;
        answer.flags = Rst;
        answer.to = h.from;
        answer.from = h.to;
        return say(answer, is_client_ ? nullptr : &from, size);
      }
      if (accepted_.size() >= backlog_ || connections_.size() >= config_.max_connections) return; // the client asks again
      auto c = std::make_shared<Connection>(config_, h.to, h.from, false, from, size);
      make_room();
      it = connections_.emplace(h.to, c).first;
      try {
        accepted_.push_back(std::move(c));
      } catch (...) {
        connections_.erase(it);
        throw;
      }
      if (Waiter *const a = accepting_.front()) to_resume(*a);
    }
    const auto &c = it->second;
    if (!is_client_ && !same_address(from, c->address)) return;
    c->link.receive(h, datagram.subspan(head), Clock::now());
    touch(c);
  }
  void touch(const ConnectionPtr &c) {
    if (!std::exchange(c->touched, true)) touched_.push_back(c); // there is room for all, see make_room()
  }
  /// For one more in the lists into which each connection can come. Later it could not be told that something has arrived.
  void make_room() {
    for (auto *list : {&touched_, &turn_})
      if (list->capacity() <= connections_.size()) list->reserve(2 * connections_.size() + 4);
  }
  void to_resume(Waiter &w) noexcept {
    WaitList::remove(w);
    resume_.push_back(w);
  }
  /// From the reactor, once more.
  void go_on_later() {
    if (fd_ >= 0 && !std::exchange(goes_on_, true)) reactor_->run_next_turn(&go_on_);
  }

  /// @returns false if it has to wait; the datagram is kept.
  bool transmit(const std::byte *data, size_t n, const sockaddr_storage *to, socklen_t size) {
    if (is_client_) to = nullptr;
    ssize_t r = 0;
    do {
      r = ::sendto(fd_, data, n, MSG_DONTWAIT | detail::kNoSignal, reinterpret_cast<const sockaddr *>(to), to == nullptr ? 0 : size);
    } while (r < 0 && errno == EINTR);
    return r >= 0 || !detail::would_block(errno); // other errors: as if it had been lost on the way
  }
  void say(const Header &h, const sockaddr_storage *to, socklen_t size) {
    std::array<std::byte, kMaxHeader> text; // NOLINT(cppcoreguidelines-pro-type-member-init)
    (void)transmit(text.data(), h.encode(text.data()), to, size);
  }

  void pump(Connection &c) {
    if (is_gone(c)) return wake(c);
    const auto now = Clock::now();
    if (!c.aborted) {
      c.link.on_time(now);
      if (c.detached) while (c.link.front() != nullptr) c.link.pop();
      if (scratch_.size() < c.link.max_datagram()) scratch_.resize(c.link.max_datagram());
      while (!is_blocked_) {
        const size_t n = c.link.next_datagram(scratch_.data(), now);
        if (n == 0) break;
        if (!transmit(scratch_.data(), n, &c.address, c.address_size)) wait_until_writable({scratch_.data(), n}, c);
      }
    }
    wake(c);
    if (c.aborted || c.link.error() || (c.detached && c.link.is_flushed())) return forget(c);
    const auto at = c.link.deadline();
    if (c.timer >= 0 && c.timer_at <= at) return; // it looks again when it fires
    stop_timer(c);
    const std::chrono::nanoseconds wait = std::max(at - now, Clock::duration{});
    auto t = reactor_->register_timer(wait, [weak = weak_from_this(), id = c.link.local_id()](int) {
      const auto self = weak.lock();
      if (!self) return;
      const auto it = self->connections_.find(id);
      if (it == self->connections_.end()) return;
      const auto connection = it->second;
      connection->timer = -1;
      self->update(*connection);
    });
    if (!t) { // it would never look again: neither send anything twice, nor notice that the other side is gone
      no_timer_ = true;
      return go_on_later();
    }
    c.timer = *t;
    c.timer_at = at;
  }
  void stop_timer(Connection &c) {
    if (c.timer >= 0) (void)reactor_->unregister_timer(std::exchange(c.timer, -1));
  }
  void wake(Connection &c) {
    for (Waiter *w = c.waiters.front(); w != nullptr;) {
      Waiter *const next = w->next;
      if (w->is_over(c)) to_resume(*w);
      w = next;
    }
  }
  void forget(Connection &c) {
    stop_timer(c);
    const uint32_t id = c.link.local_id();
    if (!is_client_) { // so that a datagram that comes late does not open it again
      const auto epoch = Clock::now().time_since_epoch() / kEpoch;
      if (epoch != epoch_) {
        closed_before_.clear();
        if (epoch == epoch_ + 1) closed_before_.swap(closed_now_);
        closed_now_.clear();
        epoch_ = epoch;
      }
      try {
        closed_now_.insert(id);
      } catch (const std::bad_alloc &) {} // NOLINT(bugprone-empty-catch): then a late one may open it again, until it times out
    }
    connections_.erase(id);
  }

  void wait_until_writable(Bytes datagram, const Connection &c) {
    unsent_.assign(datagram.begin(), datagram.end());
    unsent_to_ = c.address;
    unsent_to_size_ = c.address_size;
    is_blocked_ = reactor_->register_event(fd_, EventType::Write, [this](int) {
      if (!transmit(unsent_.data(), unsent_.size(), &unsent_to_, unsent_to_size_)) return;
      const auto self = shared_from_this();
      is_blocked_ = false;
      (void)reactor_->unregister_event(fd_, EventType::Write);
      pump_all();
      self->finish();
    }).has_value();
  }
  void pump_all() {
    for (const auto &[id, connection] : connections_) turn_.push_back(connection); // pump() may remove some
    for (const auto &connection : turn_) pump(*connection);
    turn_.clear();
  }

  /// Resume the coroutines whose time has come. The last thing to do: they may do anything.
  void finish() {
    if (!listening_ && connections_.empty() && opening_ == nullptr && fd_ >= 0) close();
    if (is_resuming_) return;
    is_resuming_ = true;
    while (Waiter *const w = resume_.front()) {
      WaitList::remove(*w);
      if (w->is_over != nullptr && !w->is_over(*w->connection)) w->connection->waiters.push_back(*w); // another one was faster
      else w->handle.resume();
    }
    is_resuming_ = false;
  }

public:
  /// Nobody needs it any more.
  void close() {
    const int fd = std::exchange(fd_, -1);
    if (fd < 0) return;
    const auto self = shared_from_this();
    if (std::exchange(goes_on_, false)) reactor_->cancel_soon(&go_on_);
    if (std::exchange(is_blocked_, false)) (void)reactor_->unregister_event(fd, EventType::Write);
    (void)reactor_->unregister_event(fd, EventType::Read);
    ::close(fd);
  }

private:
  int fd_ = -1;
  Reactor *reactor_ = nullptr;
  RudpConfig config_;
  std::array<uint64_t, 2> key_{};
  bool is_client_ = false;
  std::unordered_map<uint32_t, ConnectionPtr> connections_;
  std::vector<ConnectionPtr> touched_;
  std::vector<ConnectionPtr> turn_; ///< Those of this turn. Empty in between.
  struct GoOn : Reactor::Soon {
    explicit GoOn(Endpoint *e) noexcept : endpoint(e) {
      this->run_ = [](Reactor::Soon *s) {
        const auto me = static_cast<GoOn *>(s)->endpoint->shared_from_this();
        me->goes_on_ = false;
        if (std::exchange(me->no_timer_, false)) me->pump_all();
        me->on_readable();
      };
    }
    Endpoint *endpoint;
  } go_on_{this};
  bool goes_on_ = false;
  bool no_timer_ = false; ///< One of them has none.
  std::vector<std::byte> scratch_;
  WaitList resume_; ///< Whose time has come.
  bool is_resuming_ = false;

  Opening *opening_ = nullptr;

  bool listening_ = false;
  size_t backlog_ = 0;
  std::deque<ConnectionPtr> accepted_;
  WaitList accepting_;
  std::unordered_set<uint32_t> closed_now_;
  std::unordered_set<uint32_t> closed_before_;
  Clock::rep epoch_ = 0;

  bool is_blocked_ = false;
  std::vector<std::byte> unsent_;
  sockaddr_storage unsent_to_{};
  socklen_t unsent_to_size_ = 0;
};

} // namespace rudp

/**
 * @brief A connection over UDP. See the top of this file.
 *
 * One that is destroyed says goodbye like `close()`, and what was sent is still delivered in the
 * background as long as the reactor runs. Do not destroy or move it while a call on it is waiting.
 */
class RudpSocket {
public:
  /// The bytes of a message.
  using Message = std::vector<std::byte>;

  /**
   * @brief Connect to a `RudpListener`.
   * @param local Where to send from. By default the system chooses.
   * @returns `timed_out` if there was no answer within `connect_timeout`, `connection_refused` if
   *          the system there says that nobody listens.
   */
  [[nodiscard]] static Task<Result<RudpSocket>> connect(SocketAddr remote, RudpConfig config = {},
                                                        std::optional<SocketAddr> local = std::nullopt) {
    if (!local) {
      const auto any = remote.family() == SocketAddr::Family::IPv6 ? SocketAddr::from_ipv6("::", 0) : SocketAddr::from_ipv4("0.0.0.0", 0);
      local = *any;
    }
    auto e = rudp::Endpoint::open(*local, &remote, config, 0);
    if (!e) co_return std::unexpected(e.error());
    struct Closer { // also if this coroutine is destroyed while it waits
      rudp::Endpoint::Ptr endpoint;
      ~Closer() {
        if (endpoint) endpoint->close();
      }
    } closer{*e};
    auto c = co_await rudp::Endpoint::Opening{.endpoint = e->get(), .until = {}};
    if (!c) co_return std::unexpected(c.error());
    closer.endpoint.reset();
    co_return RudpSocket(std::move(*e), std::move(*c), remote);
  }

  RudpSocket(RudpSocket &&) noexcept = default;
  RudpSocket &operator=(RudpSocket &&other) noexcept {
    if (this != &other) {
      let_go();
      endpoint_ = std::move(other.endpoint_);
      connection_ = std::move(other.connection_);
      remote_ = other.remote_;
    }
    return *this;
  }
  RudpSocket(const RudpSocket &) = delete;
  RudpSocket &operator=(const RudpSocket &) = delete;
  ~RudpSocket() { let_go(); }

  /**
   * @brief Send a message. Returns when it is in the send buffer; waits while that is full.
   *
   * `message` is copied. What the other side has not read is not lost: it slows this side down.
   */
  auto send(std::span<const std::byte> message) {
    using Sent = rudp::Endpoint::Call<Result<void>, Send>;
    if (message.size() > max_message()) return Sent(std::unexpected(std::make_error_code(std::errc::message_size)));
    return Sent(*endpoint_, *connection_, Send{message});
  }

  /**
   * @brief Receive a message.
   * @returns nothing if the other side has closed the connection, after all it has sent.
   */
  auto recv() { return rudp::Endpoint::Call<Result<std::optional<Message>>, Receive>(*endpoint_, *connection_, {}); }

  /**
   * @brief Receive a message into @p message, whose memory is then used for messages to come.
   *
   * Nothing is copied, and in a loop with the same `message` no memory is taken for small ones.
   * @returns false if the other side has closed the connection, after all it has sent.
   */
  auto recv(Message &message) { return rudp::Endpoint::Call<Result<bool>, ReceiveInto>(*endpoint_, *connection_, {&message}); }

  /** @brief Wait until everything that was sent has arrived. */
  auto flush() { return rudp::Endpoint::Call<Result<void>, Flush>(*endpoint_, *connection_, {}); }

  /** @brief Send nothing more, and wait until everything has arrived. `recv()` still works. */
  auto close() {
    connection_->link.close();
    endpoint_->update(*connection_);
    return flush();
  }

  /** @brief End the connection at once, on both sides. Calls that wait return `operation_canceled`. */
  void abort() {
    const auto [e, c] = std::pair(endpoint_, connection_);
    e->abort(*c);
    e->update(*c);
  }

  /// The other side.
  [[nodiscard]] const SocketAddr &remote() const noexcept { return remote_; }
  /** @brief Time for a datagram to the other side and back, smoothed. 0 if not known yet. */
  [[nodiscard]] std::chrono::microseconds round_trip() const noexcept { return connection_->link.round_trip(); }
  /** @brief Datagrams that had to be sent again. */
  [[nodiscard]] uint64_t retransmits() const noexcept { return connection_->link.retransmits(); }
  /// Bytes of the longest message that can be sent.
  [[nodiscard]] size_t max_message() const noexcept { return connection_->link.max_message(); }

private:
  friend class RudpListener;
  RudpSocket(rudp::Endpoint::Ptr e, rudp::Endpoint::ConnectionPtr c, SocketAddr remote)
      : endpoint_(std::move(e)), connection_(std::move(c)), remote_(remote) {}

  static bool over(const rudp::Connection &c) noexcept { return c.aborted || c.link.error(); }
  static std::error_code reason(const rudp::Connection &c) noexcept {
    return c.aborted ? std::make_error_code(std::errc::operation_canceled) : c.link.error();
  }
  static Result<void> send_now(rudp::Endpoint &e, rudp::Connection &c, std::span<const std::byte> message) {
    if (over(c)) return std::unexpected(reason(c));
    if (c.link.is_closing()) return std::unexpected(std::make_error_code(std::errc::broken_pipe));
    c.link.send(message);
    e.update(c);
    return {};
  }
  static Result<std::optional<Message>> receive_now(rudp::Endpoint &e, rudp::Connection &c) {
    Message m;
    const auto r = receive_into(e, c, m);
    if (!r) return std::unexpected(r.error());
    return *r ? std::optional<Message>(std::move(m)) : std::nullopt;
  }
  static Result<bool> receive_into(rudp::Endpoint &e, rudp::Connection &c, Message &m) {
    if (c.link.front() == nullptr) {
      if (c.link.peer_closed() && !c.aborted) return false;
      return std::unexpected(reason(c));
    }
    c.link.take_front(m);
    if (c.link.has_news()) e.update(c); // there is room again
    return true;
  }
  static Result<void> flushed(const rudp::Connection &c) {
    if (over(c)) return std::unexpected(reason(c));
    return {};
  }

  // For Endpoint::Call.
  struct Send {
    std::span<const std::byte> message;
    static bool is_over(rudp::Connection &c) { return over(c) || c.link.can_send(); }
    Result<void> operator()(rudp::Endpoint &e, rudp::Connection &c) const { return send_now(e, c, message); }
  };
  struct Receive {
    static bool is_over(rudp::Connection &c) { return c.link.front() != nullptr || c.link.peer_closed() || over(c); }
    Result<std::optional<Message>> operator()(rudp::Endpoint &e, rudp::Connection &c) const { return receive_now(e, c); }
  };
  struct ReceiveInto {
    Message *message = nullptr;
    static bool is_over(rudp::Connection &c) { return Receive::is_over(c); }
    Result<bool> operator()(rudp::Endpoint &e, rudp::Connection &c) const { return receive_into(e, c, *message); }
  };
  struct Flush {
    static bool is_over(rudp::Connection &c) { return over(c) || c.link.is_flushed(); }
    Result<void> operator()(rudp::Endpoint &, rudp::Connection &c) const { return flushed(c); }
  };

  void let_go() {
    if (!connection_) return;
    endpoint_->drop_socket(*connection_);
    connection_.reset();
    endpoint_.reset();
  }

  rudp::Endpoint::Ptr endpoint_;
  rudp::Endpoint::ConnectionPtr connection_;
  SocketAddr remote_;
};

/** @brief Accepts connections on a UDP port. See the top of this file. */
class RudpListener {
public:
  /**
   * @param backlog Connections that may wait for `accept()`. More are let in as soon as there is room.
   * @param reuse_port Several listeners, one per thread, share the port. Linux spreads the clients
   *        over them; macOS gives them all to one.
   */
  [[nodiscard]] static Result<RudpListener> bind(const SocketAddr &local, const RudpConfig &config = {}, size_t backlog = 128,
                                                 bool reuse_port = false) {
    auto e = rudp::Endpoint::open(local, nullptr, config, std::max<size_t>(backlog, 1), reuse_port);
    if (!e) return std::unexpected(e.error());
    return RudpListener(std::move(*e));
  }
  RudpListener(RudpListener &&) noexcept = default;
  RudpListener &operator=(RudpListener &&other) noexcept {
    if (this != &other) {
      close();
      endpoint_ = std::move(other.endpoint_);
    }
    return *this;
  }
  RudpListener(const RudpListener &) = delete;
  RudpListener &operator=(const RudpListener &) = delete;
  ~RudpListener() { close(); }

  /** @brief The next connection. `operation_canceled` after `close()`. */
  [[nodiscard]] Task<Result<RudpSocket>> accept() {
    const auto e = endpoint_;
    while (true) {
      if (auto c = e->take_accepted()) {
        const auto remote = SocketAddr::from_sockaddr(c->address);
        co_return RudpSocket(e, std::move(c), remote);
      }
      if (!e->is_listening()) co_return std::unexpected(std::make_error_code(std::errc::operation_canceled));
      co_await rudp::Endpoint::Accept{.endpoint = e.get()};
    }
  }
  /** @brief Accept no more. Connections that were accepted go on. */
  void close() {
    if (endpoint_) endpoint_->stop_listening();
  }
  /** @brief The address with the port that the system chose, if it was bound to port 0. */
  [[nodiscard]] Result<SocketAddr> local_address() const noexcept { return endpoint_->local_address(); }

private:
  explicit RudpListener(rudp::Endpoint::Ptr e) : endpoint_(std::move(e)) {}
  rudp::Endpoint::Ptr endpoint_;
};

} // namespace qbuem

/** @} */
