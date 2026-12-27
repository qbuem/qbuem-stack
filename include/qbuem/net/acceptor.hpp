#pragma once

/**
 * @file qbuem/net/acceptor.hpp
 * @brief Accepting connections until told to stop.
 * @ingroup qbuem_io
 */

#include <qbuem/common.hpp>
#include <qbuem/core/awaiters.hpp>
#include <qbuem/core/reactor.hpp>
#include <qbuem/core/task.hpp>
#include <qbuem/net/socket_addr.hpp>
#include <qbuem/net/socket_compat.hpp>
#include <qbuem/net/tcp_listener.hpp>

#include <atomic>
#include <cerrno>
#include <coroutine>
#include <cstdint>
#include <functional>
#include <memory>
#include <sys/socket.h>
#include <unistd.h>
#include <utility>

namespace qbuem {

/**
 * @brief Listens on an address and hands over each connection.
 *
 * Running out of file descriptors does not end it: it tries again after 100 ms.
 */
class Acceptor {
public:
  Acceptor() = default;
  Acceptor(const Acceptor &) = delete;
  Acceptor &operator=(const Acceptor &) = delete;

  /// If the event loop ended before `run()` did, `run()` ends now.
  ~Acceptor() {
    if (auto h = std::exchange(waiting_->who, nullptr)) h.resume();
  }

  /**
   * @brief Accept until `stop()`.
   *
   * @param addr      Port 0 lets the system choose, see `port()`.
   * @param on_accept Gets each connection, a non-blocking socket, and has to close it, also if it throws. That is
   *                  reported, see set_unhandled_exception_handler(), and accepting goes on.
   */
  Task<Result<void>> run(SocketAddr addr, std::function<void(int fd, SocketAddr remote)> on_accept) {
    Reactor *reactor = Reactor::current();
    if (reactor == nullptr) co_return std::unexpected(std::make_error_code(std::errc::operation_not_permitted));
    auto listener = TcpListener::bind(addr);
    if (!listener) co_return std::unexpected(listener.error());

    sockaddr_storage bound{};
    socklen_t size = sizeof(bound);
    if (::getsockname(listener->fd(), reinterpret_cast<sockaddr *>(&bound), &size) == 0)
      port_.store(SocketAddr::from_sockaddr(bound).port(), std::memory_order_release);

    on_accept_ = std::move(on_accept);
    fd_ = listener->fd();
    struct End { // also if this coroutine is destroyed while it waits
      Acceptor *me;
      Reactor *reactor;
      ~End() {
        me->state_.store(nullptr, std::memory_order_release);
        if (std::exchange(me->again_.is_told, false)) reactor->cancel_soon(&me->again_);
        me->looks_again_ = false;
        ++me->round_; // a timer that is still set belongs to the one before
        if (me->fd_ >= 0) (void)reactor->unregister_event(std::exchange(me->fd_, -1), EventType::Read);
      }
    } end{this, reactor};
    if (auto r = reactor->register_event(fd_, EventType::Read, [this](int) { accept_all(); }); !r) {
      fd_ = -1;
      co_return std::unexpected(r.error());
    }
    if (void *none = nullptr; state_.compare_exchange_strong(none, reactor, std::memory_order_acq_rel))
      co_await Stopped{&waiting_->who};
    co_return Result<void>{};
  }

  /// End `run()`. From any thread. If `run()` has not begun yet it will return at once.
  void stop() {
    // What is posted may run after this object has gone, so it does not refer to it.
    if (void *was = state_.exchange(this, std::memory_order_acq_rel); was != nullptr && was != this)
      try {
        static_cast<Reactor *>(was)->post([waiting = waiting_] { waiting->go_on(); });
      } catch (const std::bad_alloc &) { // it has to stop all the same
        waiting_->keep = waiting_;
        static_cast<Reactor *>(was)->run_soon_from_any(waiting_.get());
      }
  }

  /// The port in use, 0 before `run()`.
  [[nodiscard]] uint16_t port() const noexcept { return port_.load(std::memory_order_acquire); }

private:
  /// The coroutine that waits for stop().
  struct Waiting : Reactor::Soon {
    Waiting() noexcept {
      this->run_ = [](Reactor::Soon *s) {
        const auto me = std::move(static_cast<Waiting *>(s)->keep);
        me->go_on();
      };
    }
    void go_on() {
      if (auto h = std::exchange(who, nullptr)) h.resume();
    }
    std::coroutine_handle<> who;
    std::shared_ptr<Waiting> keep; ///< As long as it is in the list of the reactor.
  };
  struct Again : Reactor::Soon {
    explicit Again(Acceptor *a) noexcept : acceptor(a) {
      this->run_ = [](Reactor::Soon *s) {
        Acceptor *const a = static_cast<Again *>(s)->acceptor;
        a->again_.is_told = false;
        a->looks_again_ = false;
        a->accept_all();
      };
    }
    Acceptor *acceptor;
    bool is_told = false; ///< It is in the list of the reactor.
  };
  struct Stopped {
    std::coroutine_handle<> *waiting;
    [[nodiscard]] bool await_ready() const noexcept { return false; }
    void await_suspend(std::coroutine_handle<> h) const noexcept { *waiting = h; }
    void await_resume() const noexcept {}
    ~Stopped() { *waiting = nullptr; }
  };

  void accept_all() {
    while (fd_ >= 0) {
      sockaddr_storage peer{};
      socklen_t size = sizeof(peer);
      const int client = net::accept_nonblock_cloexec(fd_, reinterpret_cast<sockaddr *>(&peer), &size);
      if (client >= 0) {
        net::no_sigpipe(client);
        (void)detail::guarded([&] { on_accept_(client, SocketAddr::from_sockaddr(peer)); }); // the others are not to blame
        continue;
      }
      if (errno == EINTR || errno == ECONNABORTED || errno == EPROTO) continue;
      // Out of descriptors. Those that wait are not reported again. More that come do not need a timer each.
      if (detail::would_block(errno) || std::exchange(looks_again_, true)) return;
      Reactor *const reactor = Reactor::current();
      if (!reactor->register_timer(100, [this, round = round_, alive = std::weak_ptr(waiting_)](int) {
            if (alive.expired() || round != round_) return;
            looks_again_ = false;
            accept_all();
          })) { // no memory for a timer: nobody would tell us about these clients again
        again_.is_told = true;
        reactor->run_next_turn(&again_);
      }
      return;
    }
  }

  std::function<void(int, SocketAddr)> on_accept_;
  int fd_ = -1;
  bool looks_again_ = false; ///< A timer or `again_` will.
  uint64_t round_ = 0;       ///< How often run() has ended.
  Again again_{this};
  std::shared_ptr<Waiting> waiting_ = std::make_shared<Waiting>();
  // The reactor (a Reactor *) that run() waits on; `this` after stop(); null otherwise. In one, so that a
  // stop() is for one run() and leaves nothing for the next.
  std::atomic<void *> state_{nullptr};
  std::atomic<uint16_t> port_{0};
};

} // namespace qbuem
