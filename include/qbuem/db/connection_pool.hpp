#pragma once

/**
 * @file qbuem/db/connection_pool.hpp
 * @brief ConnectionPool — shares a limited number of database connections.
 * @defgroup qbuem_db_pool ConnectionPool
 * @ingroup qbuem_db
 *
 * @code
 * db::ConnectionPool pool([&] { return connect(dsn); }, {.max_size = 8});
 *
 * auto conn = co_await db::PooledConnection::acquire(pool);
 * if (!conn) co_return conn.error();           // no connection within acquire_timeout_ms
 * auto rows = co_await conn->get().query("SELECT 1");
 * // given back here
 * @endcode
 *
 * - The connection used last is given out first, so that the others can time out.
 * - If all are in use, coroutines wait in line for one: first come, first served.
 * - A connection that comes back closed, or in the middle of a query or transaction, is not used
 *   again. One that has not been used for `check_after_ms` is asked with `ping()` first.
 * - Connections that nobody has needed for `idle_timeout_ms` are closed, but `min_size` stay.
 * @{
 */

#include <qbuem/common.hpp>
#include <qbuem/core/reactor.hpp>
#include <qbuem/core/recycler.hpp>
#include <qbuem/core/task.hpp>
#include <qbuem/db/driver.hpp>

#include <algorithm>
#include <chrono>
#include <coroutine>
#include <cstddef>
#include <functional>
#include <memory>
#include <mutex>
#include <span>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace qbuem::db {

/** @brief See the top of this file. May be used from any thread, and destroyed before what it gave out. */
class ConnectionPool final : public IConnectionPool {
  using Clock = std::chrono::steady_clock;
  using Connection = std::unique_ptr<IConnection>;

public:
  /// Opens a connection.
  using ConnFactory = std::function<Task<Result<Connection>>()>;

  /** @param factory Makes a connection. It has to keep to `connect_timeout_ms` by itself. */
  explicit ConnectionPool(ConnFactory factory, PoolConfig config = {})
      : state_(std::make_shared<State>(std::move(factory), config)) {}
  ConnectionPool(const ConnectionPool &) = delete;
  ConnectionPool &operator=(const ConnectionPool &) = delete;
  ~ConnectionPool() override { state_->close(); }

  /**
   * @brief Get a connection. It goes back when it is destroyed, or with its `close()`.
   *
   * @returns `timed_out` after `acquire_timeout_ms` of waiting, `operation_canceled` after
   *          `drain()`, or the error of the factory. Without a reactor on this thread it cannot
   *          wait: `resource_unavailable_try_again`.
   */
  Step<Result<Connection>> acquire() override {
    Grant g;
    {
      const std::scoped_lock lock(state_->mutex);
      if (!state_->try_get(g)) return wait(state_);
    }
    if (g.error) return std::unexpected(g.error);
    Place place(state_);
    if (g.connection && is_fresh(*state_, g)) return std::move(place).with(std::move(g.connection));
    return make(std::move(place), std::move(g));
  }

  /** @brief Take back a connection that `acquire()` gave out: the same as destroying it. */
  void return_connection(Connection c) noexcept override { c.reset(); }

  /** @brief Connect until there are `min_size` connections. */
  Task<Result<void>> warmup() {
    const auto s = state_;
    while (s->reserve_for_warmup()) {
      Place place(s);
      auto r = co_await s->factory();
      if (!r) co_return std::unexpected(r.error());
      if (!*r) co_return std::unexpected(std::make_error_code(std::errc::not_connected));
      place.keep();
      s->give_back(std::move(*r));
    }
    co_return Result<void>{};
  }

  /** @brief Close: nobody gets a connection any more. Those in use are closed when they come back. */
  Task<void> drain() override {
    state_->close();
    co_return;
  }

  /** @brief Connections given out, and those being made. */
  [[nodiscard]] size_t active_count() const noexcept override {
    const std::scoped_lock lock(state_->mutex);
    return state_->total - state_->idle.size();
  }
  [[nodiscard]] size_t idle_count() const noexcept override {
    const std::scoped_lock lock(state_->mutex);
    return state_->idle.size();
  }
  [[nodiscard]] size_t max_size() const noexcept override { return state_->config.max_size; }

private:
  /// The answer to a request: a connection, an error, or neither: the right to make a connection.
  struct Grant {
    Connection connection;
    Clock::time_point since;
    std::error_code error;
  };
  struct Waiter : Reactor::Soon {
    std::coroutine_handle<> handle;
    Reactor *reactor = nullptr;
    int timer = -1;
    Grant grant;
    bool is_waiting = false;
    Waiter *before = nullptr; ///< In the line.
    Waiter *after = nullptr;
    bool is_in_line = false;
    /// Under the lock, once, by whoever took it out of the list.
    void answer(Grant g) {
      grant = std::move(g);
      this->run_ = [](Reactor::Soon *s) {
        auto *const me = static_cast<Waiter *>(s);
        if (me->timer >= 0) (void)me->reactor->unregister_timer(std::exchange(me->timer, -1));
        me->is_waiting = false;
        me->handle.resume(); // last
      };
      reactor->run_soon_from_any(this); // needs no memory: nobody else would give this one an answer
    }
  };
  /// Those who wait, in the order in which they came. All of it under the lock.
  class Line {
  public:
    [[nodiscard]] bool empty() const noexcept { return first_ == nullptr; }
    void push(Waiter *w) noexcept {
      w->before = last_;
      w->after = nullptr;
      (last_ != nullptr ? last_->after : first_) = w;
      last_ = w;
      w->is_in_line = true;
    }
    /// False if it is not in the line any more: its answer is on its way.
    bool remove(Waiter *w) noexcept {
      if (!w->is_in_line) return false;
      (w->before != nullptr ? w->before->after : first_) = w->after;
      (w->after != nullptr ? w->after->before : last_) = w->before;
      w->is_in_line = false;
      return true;
    }
    Waiter *pop() noexcept {
      Waiter *w = first_;
      remove(w);
      return w;
    }

  private:
    Waiter *first_ = nullptr;
    Waiter *last_ = nullptr;
  };
  struct Idle {
    Connection connection;
    Clock::time_point since;
  };

  struct State : std::enable_shared_from_this<State> {
    State(ConnFactory f, PoolConfig c) : factory(std::move(f)), config(c) {
      config.max_size = std::max<size_t>(config.max_size, 1);
      config.min_size = std::min(config.min_size, config.max_size);
      idle.reserve(config.max_size); // so that give_back() does not allocate
    }

    /// Under the lock. False if one has to wait.
    bool try_get(Grant &g) {
      if (closed) {
        g.error = std::make_error_code(std::errc::operation_canceled);
      } else if (!idle.empty()) {
        g.connection = std::move(idle.back().connection);
        g.since = idle.back().since;
        idle.pop_back();
      } else if (total < config.max_size) {
        ++total;
      } else {
        return false;
      }
      return true;
    }
    bool reserve_for_warmup() {
      const std::scoped_lock lock(mutex);
      if (closed || total >= config.min_size) return false;
      ++total;
      return true;
    }
    void give_back(Connection c) noexcept {
      if (c->state() != ConnectionState::Idle) {
        c.reset(); // before its place is free: the database may have a limit as well
        return leave();
      }
      c->rest();
      const auto now = Clock::now();
      std::vector<Connection> old;
      {
        const std::scoped_lock lock(mutex);
        if (closed) {
          if (total != 0) --total;
        } else if (!waiters.empty()) {
          waiters.pop()->answer({.connection = std::move(c), .since = now, .error = {}});
        } else {
          idle.push_back({std::move(c), now});
          old = take_old(now);
          start_timer();
        }
      }
    }
    /// A connection is gone. The first in line may make another.
    void leave() noexcept {
      const std::scoped_lock lock(mutex);
      if (waiters.empty()) --total;
      else waiters.pop()->answer({});
    }
    void close() noexcept {
      std::vector<Idle> old;
      const std::scoped_lock lock(mutex);
      closed = true;
      total -= idle.size();
      old.swap(idle);
      while (!waiters.empty())
        waiters.pop()->answer({.connection = nullptr, .since = {}, .error = std::make_error_code(std::errc::operation_canceled)});
    }

    /// Under the lock. What it returns is to be destroyed without.
    std::vector<Connection> take_old(Clock::time_point now) {
      std::vector<Connection> old;
      const auto limit = std::chrono::milliseconds(config.idle_timeout_ms);
      size_t n = 0; // those at the front have been there longest
      while (n < idle.size() && total - n > config.min_size && now - idle[n].since >= limit) ++n;
      try {
        old.reserve(n);
      } catch (const std::bad_alloc &) { // they go one after the other, then
        for (size_t i = 0; i < n; ++i) idle[i].connection.reset();
      }
      if (old.capacity() >= n)
        for (size_t i = 0; i < n; ++i) old.push_back(std::move(idle[i].connection));
      idle.erase(idle.begin(), idle.begin() + static_cast<std::ptrdiff_t>(n));
      total -= n;
      return old;
    }
    /// Under the lock. Look again when the oldest has had its time.
    void start_timer() {
      Reactor *r = Reactor::current();
      if (timer_running || r == nullptr || idle.empty() || total <= config.min_size) return;
      const auto left = std::chrono::ceil<std::chrono::milliseconds>(
          idle.front().since + std::chrono::milliseconds(config.idle_timeout_ms) - Clock::now());
      timer_running = r->register_timer(static_cast<int>(std::clamp<int64_t>(left.count(), 1, 1 << 30)),
                                        [weak = this->weak_from_this()](int) {
                                          const auto s = weak.lock();
                                          if (!s) return;
                                          std::vector<Connection> old;
                                          const std::scoped_lock lock(s->mutex);
                                          s->timer_running = false;
                                          old = s->take_old(Clock::now());
                                          s->start_timer();
                                        })
                          .has_value();
    }

    ConnFactory factory; ///< Here, because a connection may be made while the pool goes away.
    PoolConfig config;
    std::mutex mutex;
    std::vector<Idle> idle;
    Line waiters;
    size_t total = 0; ///< Idle, given out, or being made.
    bool closed = false;
    bool timer_running = false;
  };

  /// What the user holds: gives the connection back when it goes away, however that happens.
  class Lease final : public IConnection {
  public:
    Lease(std::shared_ptr<State> s, Connection c) noexcept : state_(std::move(s)), connection_(std::move(c)) {}
    Lease(const Lease &) = delete;
    Lease &operator=(const Lease &) = delete;
    ~Lease() override { give_back(); }
    static void *operator new(size_t n) { return qbuem::detail::recycled_new(n); } // every request takes one
    static void operator delete(void *p, size_t n) noexcept { qbuem::detail::recycled_delete(p, n); }

    [[nodiscard]] ConnectionState state() const noexcept override { return connection_ ? connection_->state() : ConnectionState::Closed; }
    Step<Result<std::unique_ptr<IStatement>>> prepare(std::string_view sql) override {
      return connection_ ? connection_->prepare(sql) : gone<std::unique_ptr<IStatement>>();
    }
    Step<Result<std::unique_ptr<IResultSet>>> query(std::string_view sql, std::span<const Value> params) override {
      return connection_ ? connection_->query(sql, params) : gone<std::unique_ptr<IResultSet>>();
    }
    Step<Result<std::unique_ptr<ITransaction>>> begin(IsolationLevel level) override {
      return connection_ ? connection_->begin(level) : gone<std::unique_ptr<ITransaction>>();
    }
    Step<Result<void>> close() override {
      give_back();
      return Result<void>{};
    }
    [[nodiscard]] Step<bool> ping() override { return connection_ ? connection_->ping() : no(); }
    [[nodiscard]] std::string_view error_message() const noexcept override {
      return connection_ ? connection_->error_message() : std::string_view{};
    }

  private:
    template <typename T>
    static Step<Result<T>> gone() {
      return Result<T>(std::unexpected(std::make_error_code(std::errc::not_connected)));
    }
    static Step<bool> no() { return false; }
    void give_back() noexcept {
      if (connection_) state_->give_back(std::move(connection_));
    }
    std::shared_ptr<State> state_;
    Connection connection_;
  };

  /// The right to have one connection more, given back unless the connection was made.
  class Place {
  public:
    explicit Place(std::shared_ptr<State> s) noexcept : state_(std::move(s)) {}
    Place(Place &&) noexcept = default;
    Place &operator=(Place &&) = delete;
    Place(const Place &) = delete;
    Place &operator=(const Place &) = delete;
    ~Place() {
      if (state_ != nullptr) state_->leave();
    }
    [[nodiscard]] State &state() const noexcept { return *state_; }
    void keep() noexcept { state_.reset(); }
    /// The connection for this place, as the user gets it.
    Result<Connection> with(Connection c) && {
      Connection lease = std::make_unique<Lease>(state_, std::move(c));
      keep();
      return lease;
    }

  private:
    std::shared_ptr<State> state_;
  };

  static bool is_fresh(const State &s, const Grant &g) {
    return Clock::now() - g.since < std::chrono::milliseconds(s.config.check_after_ms);
  }
  static Task<Result<Connection>> wait(std::shared_ptr<State> s) {
    Grant g = co_await Acquire(*s);
    if (g.error) co_return std::unexpected(g.error);
    Place place(std::move(s));
    co_return co_await make(std::move(place), std::move(g));
  }
  /// The one that was granted if it is still alive, or a new one.
  static Task<Result<Connection>> make(Place place, Grant g) {
    if (g.connection) {
      if (is_fresh(place.state(), g) || co_await g.connection->ping()) co_return std::move(place).with(std::move(g.connection));
      g.connection.reset(); // and make another in its place
    }
    auto r = co_await place.state().factory();
    if (!r) co_return std::unexpected(r.error());
    if (!*r) co_return std::unexpected(std::make_error_code(std::errc::not_connected));
    co_return std::move(place).with(std::move(*r));
  }

  class [[nodiscard]] Acquire : Waiter {
  public:
    explicit Acquire(State &s) noexcept : state_(s) {}
    Acquire(const Acquire &) = delete;
    Acquire &operator=(const Acquire &) = delete;
    ~Acquire() {
      if (this->is_waiting) [[unlikely]] take_back();
    }
    [[nodiscard]] bool await_ready() const noexcept { return false; }
    bool await_suspend(std::coroutine_handle<> h) {
      this->handle = h;
      this->reactor = Reactor::current();
      const std::scoped_lock lock(state_.mutex);
      if (state_.try_get(this->grant)) return false;
      if (this->reactor == nullptr) {
        this->grant.error = std::make_error_code(std::errc::resource_unavailable_try_again);
        return false;
      }
      const auto t = this->reactor->register_timer(std::chrono::nanoseconds(std::chrono::milliseconds(state_.config.acquire_timeout_ms)), [this](int) { expire(); });
      if (!t) { // better than to wait without a limit
        this->grant.error = t.error();
        return false;
      }
      this->timer = *t;
      // An answer comes through this reactor, so not before it is back in its loop.
      state_.waiters.push(this);
      this->is_waiting = true;
      return true;
    }
    Grant await_resume() noexcept { return std::move(this->grant); }

  private:
    void expire() {
      this->timer = -1;
      {
        const std::scoped_lock lock(state_.mutex);
        if (!state_.waiters.remove(this)) return; // the answer is on its way
      }
      this->grant.error = std::make_error_code(std::errc::timed_out);
      this->is_waiting = false;
      this->handle.resume();
    }
    /// The coroutine is destroyed: leave the line, or pass on what it was given.
    void take_back() noexcept {
      if (this->timer >= 0) (void)this->reactor->unregister_timer(this->timer);
      {
        const std::scoped_lock lock(state_.mutex);
        if (state_.waiters.remove(this)) return;
      }
      this->reactor->cancel_soon(this);
      if (this->grant.connection) state_.give_back(std::move(this->grant.connection));
      else if (!this->grant.error) state_.leave();
    }
    State &state_;
  };

  std::shared_ptr<State> state_;
};

/// The name of earlier versions. It never was lock-free, and has no need to be.
using LockFreeConnectionPool = ConnectionPool;

/** @brief A connection of a pool as a value that can be moved, and given back with `release()`. */
class PooledConnection {
public:
  PooledConnection() = default;
  /// @param pool Gets the connection back.
  PooledConnection(std::unique_ptr<IConnection> conn, IConnectionPool *pool) noexcept : conn_(std::move(conn)), pool_(pool) {}
  PooledConnection(PooledConnection &&) noexcept = default;
  PooledConnection &operator=(PooledConnection &&o) noexcept {
    if (this != &o) {
      release();
      conn_ = std::move(o.conn_);
      pool_ = o.pool_;
    }
    return *this;
  }
  ~PooledConnection() { release(); }

  /// The same as `IConnectionPool::acquire()`, with a result of this type.
  static Step<Result<PooledConnection>> acquire(IConnectionPool &pool) {
    auto step = pool.acquire();
    if (step.await_ready()) return of(step.await_resume(), pool);
    return [](Step<Result<std::unique_ptr<IConnection>>> s, IConnectionPool &p) -> Task<Result<PooledConnection>> {
      co_return of(co_await s, p);
    }(std::move(step), pool);
  }

  /// The connection. There must be one: see valid().
  [[nodiscard]] IConnection &get() noexcept { return *conn_; }
  /// The connection. There must be one: see valid().
  [[nodiscard]] const IConnection &get() const noexcept { return *conn_; }
  /// The connection.
  [[nodiscard]] IConnection *operator->() noexcept { return conn_.get(); }
  /// Is there a connection? Not after release().
  [[nodiscard]] bool valid() const noexcept { return conn_ != nullptr; }
  /** @brief Give it back now. */
  void release() noexcept {
    if (conn_ && pool_ != nullptr) pool_->return_connection(std::move(conn_));
    conn_.reset();
  }

private:
  static Result<PooledConnection> of(Result<std::unique_ptr<IConnection>> r, IConnectionPool &pool) {
    if (!r) return std::unexpected(r.error());
    return PooledConnection(std::move(*r), &pool);
  }

  std::unique_ptr<IConnection> conn_;
  IConnectionPool *pool_ = nullptr;
};

} // namespace qbuem::db

/** @} */
