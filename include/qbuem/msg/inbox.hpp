#pragma once

/**
 * @file qbuem/msg/inbox.hpp
 * @brief Modules that send each other messages: `Protocol`, `Inbox`, `Address`, `Group`.
 * @ingroup qbuem_msg
 *
 * Each module has a queue, its inbox, and one coroutine that empties it. The others know only its address. So the data
 * of a module needs no lock, and nobody can reach past its entry.
 *
 * @code
 * namespace stock {
 * struct Left      { int32_t left; };
 * struct Reserve   { using Answer = Left; int64_t order; int32_t item; int32_t quantity = 1; };  // a question
 * struct Restocked { int32_t item, quantity; };                                                  // an event
 * using Api = Protocol<Reserve, Restocked>;
 * }
 *
 * class Stock {
 * public:
 *   Result<stock::Left> on(stock::Reserve &r);   // or Task<Result<stock::Left>>, or void with a Reply<stock::Left>
 *   void on(stock::Restocked &r);                // or Task<void>
 * };
 *
 * Inbox<stock::Api> inbox(1024);
 * dispatcher.spawn(inbox.serve(stock));          // several modules may be on one thread
 *
 * Address<stock::Api> to = inbox.address();      // may be copied, and used from any thread
 * auto left = co_await to.ask(stock::Reserve{.order = 1, .item = 7}, 300ms);
 * auto told = to.tell(stock::Restocked{7, 100}); // never waits
 * @endcode
 *
 * **What an error means.** `not_connected` and `no_buffer_space` from the library: the module has not begun, and never
 * will. `timed_out` and `connection_reset`: nobody knows, so ask again only for what may be done twice. See
 * `surely_not_done()`.
 *
 * What one thread sends to one inbox with one priority arrives in that order.
 *
 * Two modules that take one message after the other must not ask each other: both would wait until the time is over.
 * @{
 */

#include <qbuem/common.hpp>
#include <qbuem/core/cancel.hpp>
#include <qbuem/core/reactor.hpp>
#include <qbuem/core/recycler.hpp>
#include <qbuem/core/task.hpp>
#include <qbuem/channel/async_channel.hpp>
#include <qbuem/channel/priority_channel.hpp>
#include <qbuem/pipeline/stage.hpp>
#include <qbuem/pipeline/task_group.hpp>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <mutex>
#include <optional>
#include <system_error>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace qbuem {

/** @brief A message that is answered: it says with what, `using Answer = Left;`. */
template <typename M>
concept Question = requires { typename M::Answer; };

/** @brief The module has not begun with it, and never will: it is safe to send it again, also to another one. */
[[nodiscard]] inline bool surely_not_done(std::error_code e) noexcept {
  return e == std::errc::not_connected || e == std::errc::no_buffer_space || e == std::errc::message_size || e == std::errc::not_supported ||
         e == std::errc::protocol_not_supported;
}

namespace detail {

inline std::unexpected<std::error_code> msg_error(std::errc e) { return std::unexpected(std::make_error_code(e)); }

/// Where an answer goes.
template <typename A>
class AnswerSink {
public:
  AnswerSink() = default;
  AnswerSink(const AnswerSink &) = delete;
  AnswerSink &operator=(const AnswerSink &) = delete;
  virtual ~AnswerSink() = default;
  virtual void give(Result<A> answer) noexcept = 0;
};

/// To a coroutine that waits. A channel for one item, without memory of its own: there is one for each question.
template <typename A>
class AnswerChannel final : public AnswerSink<A> {
public:
  using value_type = Result<A>;
  /// From any thread. The second time nothing happens.
  void give(Result<A> answer) noexcept override {
    State nothing = State::Nothing;
    if (!state_.compare_exchange_strong(nothing, State::Coming, std::memory_order_relaxed)) return;
    answer_.emplace(std::move(answer));
    state_.store(State::There, std::memory_order_seq_cst); // see WaitList::wake_one()
    waiting_.wake_one();
  }
  /// `co_await` gives `std::optional<Result<A>>`: nothing if it does not come in time. For one coroutine.
  [[nodiscard]] TimedReceiveAwaiter<AnswerChannel> recv_until(std::chrono::steady_clock::time_point until) noexcept { return {*this, until}; }

private:
  friend class ReceiveAwaiter<AnswerChannel>;
  friend class TimedReceiveAwaiter<AnswerChannel>;
  std::optional<Result<A>> try_recv() noexcept {
    if (state_.load(std::memory_order_acquire) != State::There) return std::nullopt;
    state_.store(State::Taken, std::memory_order_relaxed);
    return std::move(answer_);
  }
  [[nodiscard]] static bool is_drained() noexcept { return false; }
  [[nodiscard]] bool next_is_there() const noexcept { return state_.load(std::memory_order_acquire) == State::There; }
  [[nodiscard]] bool may_receive() const noexcept { return state_.load(std::memory_order_seq_cst) == State::There; }
  [[nodiscard]] static bool receiver_goes_on_too_long() noexcept { return false; }
  WaitList &receivers() noexcept { return waiting_; }

  enum class State : uint8_t { Nothing, Coming, There, Taken };
  std::atomic<State> state_{State::Nothing};
  std::optional<Result<A>> answer_;
  WaitList waiting_;
};

/// To a thread that waits.
template <typename A>
class AnswerToThread final : public AnswerSink<A> {
public:
  void give(Result<A> answer) noexcept override {
    const std::lock_guard lock(mu_);
    if (!answer_) answer_.emplace(std::move(answer));
    there_.notify_all();
  }
  Result<A> wait(std::chrono::steady_clock::time_point until) {
    std::unique_lock lock(mu_);
    const auto has_come = [this] { return answer_.has_value(); };
    if (until == std::chrono::steady_clock::time_point::max()) there_.wait(lock, has_come); // some libraries add to it
    else if (!there_.wait_until(lock, until, has_come)) return msg_error(std::errc::timed_out);
    return std::move(*answer_);
  }

private:
  std::mutex mu_;
  std::condition_variable there_;
  std::optional<Result<A>> answer_;
};

} // namespace detail

/**
 * @brief The right to answer a question, once. Can be kept, and used later from any thread.
 *
 * If it is destroyed without an answer, whoever asked gets `connection_reset` at once.
 */
template <typename A>
class Reply {
public:
  Reply() = default;
  /// Made by the library.
  explicit Reply(std::shared_ptr<detail::AnswerSink<A>> to) noexcept : to_(std::move(to)) {}
  Reply(Reply &&) noexcept = default;
  Reply &operator=(Reply &&o) noexcept {
    if (this != &o) {
      drop();
      to_ = std::move(o.to_);
    }
    return *this;
  }
  Reply(const Reply &) = delete;
  Reply &operator=(const Reply &) = delete;
  ~Reply() { drop(); }

  /// The second time nothing happens.
  void operator()(Result<A> answer) {
    if (const auto to = std::exchange(to_, nullptr)) to->give(std::move(answer));
  }

private:
  void drop() noexcept {
    if (const auto to = std::exchange(to_, nullptr)) to->give(detail::msg_error(std::errc::connection_reset));
  }
  std::shared_ptr<detail::AnswerSink<A>> to_;
};

/** @brief All that a module understands. Anything else does not compile. */
template <typename... Ms>
class Protocol;

namespace detail {

using MsgTime = std::chrono::steady_clock::time_point;
/// From now on. As long as you like: `nanoseconds::max()` is for ever.
inline MsgTime msg_time_after(std::chrono::nanoseconds limit) noexcept {
  const MsgTime now = std::chrono::steady_clock::now();
  return limit > MsgTime::max() - now ? MsgTime::max() : now + limit;
}

template <typename M>
struct Envelope {
  M message;
};
template <Question M>
struct Envelope<M> {
  M message;
  Reply<typename M::Answer> reply;
  MsgTime until = MsgTime::max(); ///< After that nobody waits for the answer.
};

template <typename M, typename... Ms>
inline constexpr size_t times_in = (size_t{std::is_same_v<M, Ms>} + ... + 0);

/// Takes the messages of a protocol: a queue, or a connection to one.
template <typename P>
class Port {
public:
  using Any = typename P::Any;
  Port() = default;
  Port(const Port &) = delete;
  Port &operator=(const Port &) = delete;
  virtual ~Port() = default;
  /// Never waits. `m` is only moved from if it succeeds.
  virtual Result<void> push(Any &m, Priority p) = 0;
  /// Waits for room until then.
  virtual Task<Result<void>> push_until(Any m, Priority p, MsgTime until) = 0;
};

} // namespace detail

template <typename... Ms>
class Protocol {
  static_assert(sizeof...(Ms) > 0, "a protocol has at least one message");
  static_assert(((detail::times_in<Ms, Ms...> == 1) && ...), "a message is in the protocol twice");
  static_assert((std::is_nothrow_move_constructible_v<Ms> && ...), "a message must be movable, and that must not throw");

public:
  template <typename M>
  /// Whether `M` is one of the messages.
  static constexpr bool knows = detail::times_in<M, Ms...> == 1;
  /// Any of the messages, with what belongs to it.
  using Any = std::variant<detail::Envelope<Ms>...>;
};

template <typename P>
class Address;
namespace detail {
/// Where it leads to. For a door.
template <typename P>
const std::shared_ptr<Port<P>> &port_of(const Address<P> &a) noexcept;
} // namespace detail

// ─── Address ─────────────────────────────────────────────────────────────────

/** @brief Where to send to. Small, can be copied, and used from any thread. It may outlive the inbox: then sending fails. */
template <typename P>
class Address {
public:
  /// To nobody: `not_connected`.
  Address() = default;
  /// Made by the library.
  explicit Address(std::shared_ptr<detail::Port<P>> port) noexcept : port_(std::move(port)) {}

  /**
   * @brief Send an event. Never waits, and says at once if there is no room.
   *
   * Success means that it is in the queue, not that anything has been done.
   */
  template <typename M>
  [[nodiscard]] Result<void> tell(M message, Priority priority = Priority::Normal) const {
    check<M>();
    static_assert(!Question<M>, "this message has an answer: ask()");
    if (!port_) return detail::msg_error(std::errc::not_connected);
    typename P::Any any(std::in_place_type<detail::Envelope<M>>, std::move(message));
    return port_->push(any, priority);
  }

  /** @brief Send an event, and wait for room if there is none, but not longer than `limit`: then `no_buffer_space`. */
  template <typename M>
  Task<Result<void>> send(M message, std::chrono::nanoseconds limit, Priority priority = Priority::Normal) const {
    check<M>();
    static_assert(!Question<M>, "this message has an answer: ask()");
    return send_to(port_, std::move(message), limit, priority);
  }

  /**
   * @brief Ask, and wait for the answer. The coroutine waits, its thread does not.
   *
   * The module does not begin with a question whose time is over. One that it has begun goes on, though.
   */
  template <Question M>
  Task<Result<typename M::Answer>> ask(M message, std::chrono::nanoseconds limit, Priority priority = Priority::Normal) const {
    check<M>();
    return ask_at(port_, std::move(message), detail::msg_time_after(limit), priority);
  }

  /**
   * @brief The same for a thread that has nothing else to do, like the one of `main()`. It stands still.
   *
   * On a thread of a Dispatcher this would hold up all others there, maybe the module itself:
   * `resource_deadlock_would_occur`.
   */
  template <Question M>
  Result<typename M::Answer> ask_blocking(M message, std::chrono::nanoseconds limit, Priority priority = Priority::Normal) const {
    check<M>();
    if (Reactor::current() != nullptr) return detail::msg_error(std::errc::resource_deadlock_would_occur);
    const auto until = detail::msg_time_after(limit);
    const auto answer = detail::recycled_shared<detail::AnswerToThread<typename M::Answer>>();
    if (auto r = post(port_, std::move(message), answer, until, priority); !r) return std::unexpected(r.error());
    return answer->wait(until);
  }

  /// Is it one at all? It may still have ended.
  explicit operator bool() const noexcept { return port_ != nullptr; }
  /// The same inbox, or the same connection.
  bool operator==(const Address &) const = default;

private:
  template <typename>
  friend class Group;
  template <typename Q>
  friend const std::shared_ptr<detail::Port<Q>> &detail::port_of(const Address<Q> &a) noexcept;
  using PortPtr = std::shared_ptr<detail::Port<P>>;

  template <typename M>
  static consteval void check() {
    static_assert(P::template knows<M>, "this message is not in the Protocol of the module");
  }
  template <typename M>
  static Result<void> post(const PortPtr &port, M message, std::shared_ptr<detail::AnswerSink<typename M::Answer>> answer,
                           detail::MsgTime until, Priority priority) {
    if (!port) return detail::msg_error(std::errc::not_connected);
    typename P::Any any(std::in_place_type<detail::Envelope<M>>, std::move(message), Reply<typename M::Answer>(std::move(answer)), until);
    return port->push(any, priority);
  }
  // These take all they need with them: the address may be gone before they have ended.
  template <typename M>
  static Task<Result<void>> send_to(PortPtr port, M message, std::chrono::nanoseconds limit, Priority priority) {
    if (!port) co_return detail::msg_error(std::errc::not_connected);
    typename P::Any any(std::in_place_type<detail::Envelope<M>>, std::move(message));
    auto r = port->push(any, priority);
    if (!r && r.error() == std::errc::no_buffer_space)
      r = co_await port->push_until(std::move(any), priority, detail::msg_time_after(limit));
    co_return r;
  }
  template <typename M>
  static Task<Result<typename M::Answer>> ask_at(PortPtr port, M message, detail::MsgTime until, Priority priority) {
    const auto answer = detail::recycled_shared<detail::AnswerChannel<typename M::Answer>>();
    if (auto r = post(port, std::move(message), answer, until, priority); !r) co_return std::unexpected(r.error());
    if (auto a = co_await answer->recv_until(until)) co_return std::move(*a);
    co_return detail::msg_error(std::errc::timed_out);
  }

  PortPtr port_;
};

namespace detail {
template <typename P>
const std::shared_ptr<Port<P>> &port_of(const Address<P> &a) noexcept {
  return a.port_;
}
} // namespace detail

// ─── Inbox ───────────────────────────────────────────────────────────────────

namespace detail {

template <typename P>
class Mailbox final : public Port<P> {
public:
  using Any = typename P::Any;
  explicit Mailbox(size_t capacity) : queue(capacity) {}

  Result<void> push(Any &m, Priority p) override {
    // A question that is refused must not answer for itself: whoever asked has the error already.
    if (queue.try_send_from(m, p)) return {};
    return msg_error(queue.is_closed() ? std::errc::not_connected : std::errc::no_buffer_space);
  }
  Task<Result<void>> push_until(Any m, Priority p, MsgTime until) override {
    const auto r = co_await with_timeout(queue.send(std::move(m), p), std::max(until - std::chrono::steady_clock::now(), MsgTime::duration::zero()));
    if (r) co_return Result<void>{};
    const bool is_over = r.error() == std::errc::timed_out || r.error() == std::errc::not_enough_memory; // for the timer
    co_return msg_error(is_over ? std::errc::no_buffer_space : std::errc::not_connected);
  }

  PriorityChannel<Any> queue;
};

template <typename T>
struct WithoutTask {
  using type = T;
  static constexpr bool is_task = false;
};
template <typename T>
struct WithoutTask<Task<T>> {
  using type = T;
  static constexpr bool is_task = true;
};

template <typename H, typename M>
concept HandlesNow = requires(H &h, M &m) { h.on(m); };
template <typename H, typename M>
concept HandlesLater = Question<M> && requires(H &h, M &m, Reply<typename M::Answer> r) { h.on(m, std::move(r)); };

} // namespace detail

/**
 * @brief The queue of a module.
 *
 * When it is destroyed, all that is left in it gets `connection_reset`. The coroutines of `serve()` must have ended
 * before that: `close()`, then wait for them, for example with `Dispatcher::drain()`.
 */
template <typename P>
class Inbox {
public:
  /// @param capacity Messages of each priority that may wait. More are refused.
  explicit Inbox(size_t capacity = 1024) : box_(std::make_shared<detail::Mailbox<P>>(capacity)) {}
  Inbox(Inbox &&) noexcept = default;
  Inbox &operator=(Inbox &&) = delete;
  Inbox(const Inbox &) = delete;
  Inbox &operator=(const Inbox &) = delete;
  ~Inbox() {
    if (!box_) return;
    box_->queue.close();
    for (detail::Backoff wait; box_->queue.size_approx() > 0;) // somebody may be about to put one there
      if (!box_->queue.try_recv()) wait();
  }

  /// For all that want to send. It may be copied, and used from any thread.
  [[nodiscard]] Address<P> address() const noexcept { return Address<P>(box_); }

  /**
   * @brief Give all messages to `handler.on(message)`, until `close()` has been called and none is left.
   *
   * For an event `on(M &)` returns nothing or a `Task<void>`. For a question it returns the answer, a `Result` of it, a
   * `Task` of either, or nothing and takes a `Reply` as its second argument, which may answer later.
   *
   * If `on()` throws, whoever asked gets an error. Nobody waits for an event, so there it goes to
   * `set_unhandled_exception_handler()`, or to stderr. In both cases the next message follows.
   *
   * @param at_once 1: one message after the other, so what `handler` has needs no lock even if `on()` waits. More: so
   *                many of those that wait may be under way together, all on this thread.
   */
  template <typename H>
  Task<void> serve(H &handler, size_t at_once = 1) {
    static_assert(handles_all<H>(static_cast<typename P::Any *>(nullptr)), "the module has no on() for one of the messages of its Protocol");
    return at_once <= 1 ? one_by_one(box_, handler) : together(box_, handler, at_once);
  }

  /// No more messages. What is there will be done.
  void close() { box_->queue.close(); }
  /// Messages that wait.
  [[nodiscard]] size_t size_approx() const noexcept { return box_->queue.size_approx(); }

private:
  using Box = std::shared_ptr<detail::Mailbox<P>>;

  template <typename H, typename... Ms>
  static consteval bool handles_all(std::variant<detail::Envelope<Ms>...> * /*types*/) {
    return ((detail::HandlesNow<H, Ms> || detail::HandlesLater<H, Ms>) && ...);
  }
  template <typename H, typename M>
  static consteval bool forgets_the_answer() {
    using R = typename detail::WithoutTask<typename decltype(returned_by<H, M>())::type>::type;
    if constexpr (!Question<M> || detail::HandlesLater<H, M>) return false;
    else return std::is_void_v<R> && !std::is_void_v<typename M::Answer>;
  }

  template <typename H>
  static Task<void> one_by_one(Box box, H &handler) {
    while (auto any = co_await box->queue.recv()) {
      try {
        Step<void> step = std::visit([&handler](auto &e) { return handle(handler, e); }, *any);
        if (!step.await_ready()) co_await step;
      } catch (...) { // no memory for the coroutine: this message has failed, and the next may not
        std::visit([](auto &e) { failed(e); }, *any);
      }
    }
  }
  template <typename H>
  static Task<Result<void>> one_of_many(Box box, H &handler) {
    co_await one_by_one(std::move(box), handler);
    co_return Result<void>{};
  }
  template <typename H>
  static Task<void> together(Box box, H &handler, size_t n) {
    TaskGroup all;
    std::exception_ptr none; // not even one
    size_t n_running = 0;
    try {
      for (size_t i = 0; i < n; ++i) {
        all.spawn(one_of_many(box, handler));
        ++n_running;
      }
    } catch (const std::bad_alloc &) { // with fewer it takes longer, and that is all
      if (n_running == 0) none = std::current_exception();
    }
    co_await all.wait();
    if (none) std::rethrow_exception(none);
  }

  /// Ready at once if `on()` is no task.
  template <typename H, typename M>
  static Step<void> handle(H &handler, detail::Envelope<M> &e) {
    if constexpr (Question<M>)
      if (e.until != detail::MsgTime::max() && std::chrono::steady_clock::now() >= e.until) {
        e.reply(detail::msg_error(std::errc::timed_out));
        return {};
      }
    static_assert(!forgets_the_answer<H, M>(), "on() returns nothing, but this question has an Answer");
    using Returned = typename decltype(returned_by<H, M>())::type;
    if constexpr (detail::WithoutTask<Returned>::is_task) {
      return wait_for(handler, e);
    } else {
      try {
        if constexpr (detail::HandlesLater<H, M>) handler.on(e.message, std::move(e.reply));
        else if constexpr (Question<M> && std::is_void_v<Returned>) {
          handler.on(e.message);
          e.reply(Result<void>{});
        } else if constexpr (Question<M>) e.reply(handler.on(e.message));
        else handler.on(e.message);
      } catch (...) {
        failed(e);
      }
      return {};
    }
  }
  template <typename H, typename M>
  static Task<void> wait_for(H &handler, detail::Envelope<M> &e) {
    try {
      if constexpr (detail::HandlesLater<H, M>) co_await handler.on(e.message, std::move(e.reply));
      else if constexpr (Question<M> && std::is_same_v<typename decltype(returned_by<H, M>())::type, Task<void>>) {
        co_await handler.on(e.message);
        e.reply(Result<void>{});
      } else if constexpr (Question<M>) e.reply(co_await handler.on(e.message));
      else co_await handler.on(e.message);
    } catch (...) {
      failed(e);
    }
  }
  template <typename M>
  static void failed([[maybe_unused]] detail::Envelope<M> &e) {
    if constexpr (Question<M>) e.reply(std::unexpected(detail::error_of(std::current_exception())));
    else detail::report_exception();
  }
  template <typename H, typename M>
  static consteval auto returned_by() {
    if constexpr (detail::HandlesLater<H, M>)
      return std::type_identity<decltype(std::declval<H &>().on(std::declval<M &>(), std::declval<Reply<typename M::Answer>>()))>{};
    else return std::type_identity<decltype(std::declval<H &>().on(std::declval<M &>()))>{};
  }

  Box box_;
};

// ─── Group ───────────────────────────────────────────────────────────────────

/** @brief Several addresses, to tell or to ask all of them. They may come and go while others send. */
template <typename P>
class Group {
public:
  Group() = default;
  /// With these members.
  explicit Group(std::vector<Address<P>> members) : members_(std::make_shared<const Members>(std::move(members))) {}

  /// One more, from any thread.
  void add(Address<P> a) {
    const std::lock_guard lock(mu_);
    auto next = std::make_shared<Members>(*members_);
    next->push_back(std::move(a));
    members_ = std::move(next);
  }
  /// All that lead to the same module.
  void remove(const Address<P> &a) {
    const std::lock_guard lock(mu_);
    auto next = std::make_shared<Members>(*members_);
    std::erase(*next, a);
    members_ = std::move(next);
  }
  /// Members.
  [[nodiscard]] size_t size() const { return list()->size(); }

  /// Each gets a copy. @returns How many have it in their queue.
  template <typename M>
  size_t tell(const M &message, Priority priority = Priority::Normal) const {
    size_t n = 0;
    for (const auto &a : *list()) n += a.tell(message, priority) ? 1 : 0;
    return n;
  }

  /**
   * @brief Ask all at once. Takes as long as the slowest, but not longer than `limit`.
   * @returns One result for each, in the order in which they were added.
   */
  template <Question M>
  Task<std::vector<Result<typename M::Answer>>> ask(M message, std::chrono::nanoseconds limit, Priority priority = Priority::Normal) const {
    return ask_all(list(), std::move(message), detail::msg_time_after(limit), priority);
  }

private:
  using Members = std::vector<Address<P>>;

  std::shared_ptr<const Members> list() const {
    const std::lock_guard lock(mu_);
    return members_;
  }
  template <typename M>
  static Task<std::vector<Result<typename M::Answer>>> ask_all(std::shared_ptr<const Members> to, M message, detail::MsgTime until, Priority priority) {
    using A = typename M::Answer;
    std::vector<Result<std::shared_ptr<detail::AnswerChannel<A>>>> asked;
    asked.reserve(to->size());
    for (const auto &a : *to) {
      auto answer = detail::recycled_shared<detail::AnswerChannel<A>>();
      if (auto r = Address<P>::post(a.port_, message, answer, until, priority); r) asked.emplace_back(std::move(answer));
      else asked.emplace_back(std::unexpected(r.error()));
    }
    std::vector<Result<A>> all;
    all.reserve(asked.size());
    for (const auto &answer : asked) {
      if (!answer) {
        all.emplace_back(std::unexpected(answer.error()));
        continue;
      }
      auto a = co_await (*answer)->recv_until(until);
      if (a) all.push_back(std::move(*a));
      else all.emplace_back(detail::msg_error(std::errc::timed_out));
    }
    co_return all;
  }

  mutable std::mutex mu_;
  std::shared_ptr<const Members> members_ = std::make_shared<const Members>();
};

} // namespace qbuem

/** @} */
