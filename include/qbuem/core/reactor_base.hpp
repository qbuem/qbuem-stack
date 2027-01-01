#pragma once

/**
 * @file qbuem/core/reactor_base.hpp
 * @brief Everything the reactors have in common, which is all but the system calls.
 * @ingroup qbuem_io
 *
 * Timers, `post()`, signals, the table of callbacks and the order in which things run live
 * here, so that a program behaves the same on kqueue, epoll and io_uring. A backend only tells
 * the kernel what to watch and waits for it.
 */

#include <qbuem/core/cpu_hints.hpp>
#include <qbuem/core/reactor.hpp>
#include <qbuem/core/timer_wheel.hpp>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <system_error>
#include <vector>

namespace qbuem {

/// What the reactors for kqueue, epoll and io_uring have in common: callbacks, timers, posts, signals.
class ReactorBase : public Reactor {
public:
  size_t run_leftovers() noexcept final;
  void end() noexcept final;
  /** @brief Timers that can wait at the same time in one reactor. */
  static constexpr uint32_t kMaxTimers = (1U << 20) - 1;

  ~ReactorBase() override;
  ReactorBase(const ReactorBase &) = delete;
  ReactorBase &operator=(const ReactorBase &) = delete;
  ReactorBase(ReactorBase &&) = delete;
  ReactorBase &operator=(ReactorBase &&) = delete;

  Result<void> register_event(int fd, EventType type, EventCallback callback) final;
  Result<void> unregister_event(int fd, EventType type) final;
  Result<void> wait_event(int fd, EventType type, EventCallback callback, uint64_t &ticket) final;
  [[nodiscard]] bool is_watching(int fd, EventType type, uint64_t ticket) noexcept final;
  [[nodiscard]] uint64_t last_look() const noexcept final { return keeps_interest_ ? 0 : uint64_t{id_} << 40 | looks_; }
  void forget(int fd) noexcept final;
  Result<int> register_timer(int timeout_ms, EventCallback callback) final;
  Result<int> register_timer(std::chrono::nanoseconds delay, EventCallback callback) final;
  Result<void> unregister_timer(int timer_id) final;
  /// See Reactor.
  Result<void> register_signal(int sig, EventCallback callback) final;
  /// See Reactor.
  Result<void> unregister_signal(int sig) final;
  Result<int> poll(int timeout_ms) final;
  void post(PostCallback fn) final;
  /// See Reactor.
  void run_soon(Soon *s) noexcept final;
  void run_next_turn(Soon *s) noexcept final;
  void run_soon_from_any(Soon *s) noexcept final;
  void cancel_soon(Soon *s) noexcept final;
  void stop() final;
  /// See Reactor.
  void add_poller(Poller *p) noexcept final;
  [[nodiscard]] bool prefers_to_look() const noexcept final {
    return busy_poll_ns_.load(std::memory_order_relaxed) > 0 && poller_count_ < 16 && soon_ == nullptr && next_turn_ == nullptr;
  }
  void remove_poller(Poller *p) noexcept final;
  void set_busy_poll(std::chrono::nanoseconds limit) noexcept final { busy_poll_ns_.store(limit.count(), std::memory_order_relaxed); }
  [[nodiscard]] bool is_running() const final;

protected:
  /// What is watched: a bit mask.
  enum Side : uint8_t { kRead = 1, kWrite = 2 };
  /// For `arm()`: the fd is another file than the one that was watched.
  static constexpr uint8_t kReplaced = 4;

  /// What the kernel says about an fd.
  struct Event {
    /// Which one.
    int fd;
    /// Of the Request; an event for an older one is dropped.
    uint32_t generation;
    /// A mask of Side.
    uint8_t sides;
    bool forced = false; ///< Deliver although the kernel does not watch the fd (it refused to).
    bool ended = false;  ///< The peer has closed: there will be no other event for that.
    bool rearm = false;  ///< The kernel has stopped watching: ask again if a callback remains.
  };

  /// What `arm()` is to watch.
  struct Request {
    /// Which one.
    int fd;
    /// What to watch now.
    Side side;
    uint8_t others;    ///< Sides that are watched and must stay so.
    bool known;        ///< The fd is being watched already, in any way.
    bool repeated;     ///< The callback stayed after an event, so expect it to stay again.
    uint32_t generation; ///< Events must carry it.
  };

  /// Events that one wait() can bring.
  static constexpr size_t kMaxEvents = 256;

  /// @param keeps_interest See `disarm()`.
  explicit ReactorBase(bool keeps_interest);

  /**
   * Report a side of an fd from now on, starting at once if it is ready already.
   *
   * @param[out] changed The sides whose events carry the new generation. More than the one asked
   *                     for if the backend cannot change one alone.
   */
  virtual std::error_code arm(const Request &r, uint8_t &changed) = 0;

  /**
   * Stop reporting `side`.
   *
   * With `keeps_interest` this is not called when a callback is removed but at the first event
   * that finds none. An fd that is read again and again then costs no call to stop and start,
   * and one that was closed in the meantime none at all.
   */
  virtual void disarm(int fd, Side side, uint8_t others, uint32_t generation) = 0;

  /// Wait up to `timeout_ns` (-1: forever) and pass what happened to `add_event()`, at most
  /// `kMaxEvents` times. Returns 0 or an errno value.
  virtual int wait(int64_t timeout_ns) = 0;

  uint64_t looks_ = 1; ///< See last_look(): a backend that does not keep interest counts its waits.
  /// Call back for what is no event of an fd, after `has_finished_` was set. Returns how many.
  virtual int run_finished() { return 0; }
  /// There is something for run_finished().
  bool has_finished_ = false;

  /// Can `wait()` find anything? If not, a reactor that polls rarely asks.
  [[nodiscard]] virtual bool expects_events() const noexcept { return callbacks_ != 0; }

  /// End a `wait()`, the current or the next. From any thread and from signal handlers.
  virtual void wake() noexcept = 0;

  /// The kernel has forgotten everything: `arm()` again whatever is waited for.
  void arm_all_again();

  /// For wait(): this has happened.
  void add_event(const Event &e) noexcept { events_[event_count_++] = e; }
  /// Deliver an event in the next round without the kernel's help.
  void inject_event(const Event &e) { injected_.push_back(e); }

  /// Give back what belongs to the system. Nothing waits any more, but the other functions may still be called.
  virtual void close_all() noexcept {}

  /// Backends call this first in their destructor: it runs what was posted and not yet run, so
  /// that spawned coroutines that never started are not leaked.
  void shutdown() noexcept;
  /// For destructors: until no thread is within post() any more.
  void wait_for_posters() noexcept;

private:
  struct Watch {
    std::array<EventCallback, 2> callback;
    std::array<uint32_t, 2> generation{};
    std::array<uint32_t, 2> ticket{}; // changes when the kernel is asked to watch, 0: none
    std::array<bool, 2> changed{}; // registered or removed while its callback ran
    uint8_t armed = 0;
  };
  struct TimerCallback {
    EventCallback fn;
    int number = 0; ///< What register_timer() has returned.
    void operator()() { fn(number); }
    explicit operator bool() const noexcept { return static_cast<bool>(fn); }
  };
  struct SignalSlot {
    int sig;
    EventCallback callback;
  };

  static constexpr size_t kChunk = 64;
  using Chunk = std::array<Watch, kChunk>;

  int number_for(uint64_t id) noexcept;
  static void on_signal(int sig) noexcept;

  [[nodiscard]] Watch *find(int fd) noexcept;
  Watch *find_or_create(int fd) noexcept;
  uint32_t next_generation() noexcept;
  std::error_code start(int fd, Watch &w, size_t i, bool repeated = false);
  void stop_watching(int fd, Watch &w, size_t i);
  int dispatch_events();
  int deliver(const Event &e, size_t i);
  int run_posted();
  int run_soon_list();
  static void append(Soon *s, Soon *&first, Soon *&last) noexcept;
  void begin_turn() noexcept;
  void drop_callbacks() noexcept;
  void take_inbox() noexcept;
  void set_callback(Watch &w, size_t i, EventCallback fn);
  int run_signals();
  int run_timers();
  [[nodiscard]] uint64_t now_ns() const noexcept;
  [[nodiscard]] int64_t wait_time(int timeout_ms) const noexcept;
  int wait_for_work(int timeout_ms);
  int busy_poll(int64_t ns);
  void look_around();
  [[nodiscard]] bool has_work() const noexcept {
    return has_finished_ || soon_ != nullptr || next_turn_ != nullptr || inbox_.load(std::memory_order_seq_cst) != nullptr || posted_.load(std::memory_order_seq_cst) || interrupted_.load(std::memory_order_seq_cst);
  }

  const bool keeps_interest_;
  const uint32_t id_; // of the reactor, in tickets
  bool polling_ = false;
  std::atomic<bool> running_{true};
  std::atomic<bool> posted_{false};      // something is in posts_, and the loop knows
  std::atomic<bool> interrupted_{false}; // stop() or a signal: return from poll()
  std::atomic<bool> asleep_{false};      // in wait(), or about to be: post() has to wake it
  std::atomic<int64_t> busy_poll_ns_{0};
  static constexpr uint64_t kCrowdedNs = 300'000;
  static constexpr uint64_t kCrowdedForNs = 100'000'000;
  int long_yields_ = 0;
  int short_yields_ = 0;
  uint64_t crowded_until_ = 0; ///< No busy polling until then: there are more threads than CPUs.
  std::atomic<uint64_t> pending_signals_{0};

  std::vector<std::unique_ptr<Chunk>> watches_; // by fd
  uint32_t generation_ = 0;

  std::array<Event, kMaxEvents> events_;
  size_t event_count_ = 0;
  size_t event_next_ = 0;
  std::vector<Event> injected_;
  Poller *pollers_ = nullptr;
  size_t poller_count_ = 0;
  uint32_t not_asked_ = 0; // how often the kernel was not asked, because it has nothing to say
  Soon *soon_ = nullptr;
  Soon *soon_last_ = nullptr;
  Soon *next_turn_ = nullptr; // these come into the list above when the kernel has been asked
  Soon *next_turn_last_ = nullptr;
  alignas(kCacheLineSize) std::atomic<Soon *> inbox_{nullptr}; // from other threads, the newest first
  alignas(kCacheLineSize) size_t callbacks_ = 0;               // how many fds and sides have one

  std::mutex post_mutex_;
  std::atomic<uint32_t> waking_{0}; // threads that are in wake()
  std::vector<PostCallback> posts_;
  std::vector<PostCallback> running_posts_;
  size_t post_next_ = 0;

  std::vector<std::unique_ptr<SignalSlot>> signals_;

  /// The wheel counts in 1.024 µs, which a shift makes of nanoseconds.
  static constexpr unsigned kUnitShift = 10;
  BasicTimerWheel<TimerCallback> timers_;
  // For number_for().
  int index_bits_ = 0;
  uint32_t first_round_ = 0;
  uint32_t largest_number_ = 0;
  std::chrono::steady_clock::time_point origin_ = std::chrono::steady_clock::now();
};

} // namespace qbuem
