#pragma once

/**
 * @file qbuem/pipeline/message_bus.hpp
 * @brief Publish and subscribe by topic, within one process.
 * @defgroup qbuem_message_bus MessageBus
 * @ingroup qbuem_pipeline
 *
 * @code
 * MessageBus bus;
 * bus.start(dispatcher);
 * auto orders = bus.subscribe_stream<Order>("orders");     // an AsyncChannel<Order>
 * auto log = bus.subscribe("orders", [](MessageBus::Msg m, Context) -> Task<Result<void>> {
 *   write(std::any_cast<const Order &>(m));
 *   co_return Result<void>{};
 * });
 * co_await bus.publish("orders", order);
 * @endcode
 *
 * All functions can be called by any thread. A stream gets only messages of its type.
 * @{
 */

#include <qbuem/channel/async_channel.hpp>
#include <qbuem/pipeline/context.hpp>
#include <qbuem/pipeline/stage.hpp>
#include <qbuem/pipeline/static_pipeline.hpp>

#include <algorithm>
#include <any>
#include <atomic>
#include <cstddef>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <typeinfo>
#include <unordered_map>
#include <utility>
#include <vector>

namespace qbuem {

/// Lets a map with string keys be searched with a string_view.
struct StringHash {
  /// For the standard library.
  using is_transparent = void;
  /// The hash of a text.
  size_t operator()(std::string_view s) const noexcept { return std::hash<std::string_view>{}(s); }
};

/// Passes messages to all who have subscribed to a topic. From any thread.
class MessageBus {
  struct Topic;

public:
  /// A message for handlers that take any type.
  using Msg = std::any;
  /// A coroutine that gives `Task<Result<void>>`, or a function that gives `Result<void>`.
  using Handler = std::function<StageStep<void>(Msg, Context)>;

  /// Ends the subscription when it is destroyed. May outlive the bus.
  class Subscription {
  public:
    Subscription() = default;
    ~Subscription() { cancel(); }
    Subscription(const Subscription &) = delete;
    Subscription &operator=(const Subscription &) = delete;
    Subscription(Subscription &&o) noexcept : topic_(std::exchange(o.topic_, {})), id_(o.id_) {}
    Subscription &operator=(Subscription &&o) noexcept {
      if (this != &o) {
        cancel();
        topic_ = std::exchange(o.topic_, {});
        id_ = o.id_;
      }
      return *this;
    }

    /**
     * The handler is not called any more afterwards, if this is done by the thread that calls it. Another thread may be
     * calling it at this moment, and a coroutine that has begun goes on: what it uses has to stay until it has ended.
     */
    void cancel() {
      if (const auto t = std::exchange(topic_, {}).lock()) t->remove(id_);
    }
    /// Is it still subscribed?
    [[nodiscard]] bool is_active() const noexcept { return !topic_.expired(); }

  private:
    friend class MessageBus;
    Subscription(std::weak_ptr<Topic> t, size_t id) : topic_(std::move(t)), id_(id) {}
    std::weak_ptr<Topic> topic_;
    size_t id_ = 0;
  };

  MessageBus() = default;
  MessageBus(const MessageBus &) = delete;
  MessageBus &operator=(const MessageBus &) = delete;

  /// For subscribe_accumulate(), and for handlers when try_publish() is used.
  void start(Dispatcher &dispatcher) {
    std::vector<Accumulating> waiting;
    dispatcher.stop_at_end(home_, [](void *home) { static_cast<Home *>(home)->dispatcher.store(nullptr); });
    {
      const std::lock_guard lock(mu_);
      home_->dispatcher.store(&dispatcher);
      waiting.swap(waiting_);
    }
    for (auto &w : waiting) w.start(dispatcher); // one that cannot be started closes its channel, like one that has ended
  }

  /**
   * @brief Call `handler` for every message.
   * @param cap With try_publish() so many calls may be running before messages are dropped.
   */
  Subscription subscribe(std::string topic, Handler handler, size_t cap = 64) {
    auto s = std::make_shared<Subscriber>();
    s->handler = std::move(handler);
    s->cap = std::max<size_t>(cap, 1);
    return add(std::move(topic), std::move(s));
  }

  /// A channel that gets the messages of type `T`. The subscription ends when nobody has the
  /// channel any more or it is closed.
  template <typename T>
  std::shared_ptr<AsyncChannel<T>> subscribe_stream(std::string topic, size_t cap = 256) {
    auto channel = std::make_shared<AsyncChannel<T>>(cap);
    auto s = std::make_shared<Subscriber>();
    s->stream = std::make_unique<StreamOf<T>>(channel);
    (void)add(std::move(topic), std::move(s)).release();
    // Closed when the last one lets go of it: a publisher may be waiting for room at that moment.
    return std::shared_ptr<AsyncChannel<T>>(channel.get(), [channel](auto *) { channel->close(); });
  }

  /// Run `fn` once, with a channel that gets the messages of type `In`. The channel is closed
  /// when the subscription ends, and also when `fn` has ended and nobody has the channel any more: publishers do not
  /// wait for it then. `fn` starts with start(), or at once if that has been called.
  template <typename In, typename Out>
  Subscription subscribe_accumulate(std::string topic,
                                    std::function<Task<Result<Out>>(std::shared_ptr<AsyncChannel<In>>)> fn,
                                    size_t cap = 256) {
    auto channel = std::make_shared<AsyncChannel<In>>(cap);
    auto s = std::make_shared<Subscriber>();
    s->stream = std::make_unique<StreamOf<In>>(channel);
    s->keep = std::shared_ptr<void>(channel.get(), [channel](void *) { channel->close(); });
    Task<void> task = [](auto f, std::shared_ptr<AsyncChannel<In>> ch) -> Task<void> {
      try {
        (void)co_await f(std::move(ch));
      } catch (...) {
        detail::report_exception();
      }
    }(std::move(fn), std::shared_ptr<AsyncChannel<In>>(channel.get(), [channel](auto *) { channel->close(); }));
    Accumulating run{std::move(task), channel, [](void *ch) { static_cast<AsyncChannel<In> *>(ch)->close(); }};
    {
      const std::lock_guard lock(mu_);
      if (Dispatcher *d = home_->dispatcher.load()) run.start(*d);
      else waiting_.push_back(std::move(run));
    }
    return add(std::move(topic), std::move(s));
  }

  /**
   * @brief Give the message to all subscribers, one after the other.
   *
   * Waits for streams that are full and for handlers to finish, so a slow subscriber slows down
   * the publisher. Without subscribers the message is dropped.
   * @returns The first error of a handler; the others were called nevertheless. `broken_pipe`
   *          after close_topic().
   */
  template <typename T>
  StageStep<void> publish(std::string_view topic, T msg, Context ctx = {}) {
    auto t = find(topic);
    if (!t) return Result<void>{};
    if (t->closed.load(std::memory_order_acquire)) return Result<void>(unexpected(std::make_error_code(std::errc::broken_pipe)));
    auto subscribers = t->list(); // keeps it while others change the topic
    Result<void> result;
    for (size_t i = 0; i < subscribers->size(); ++i) {
      const auto &s = (*subscribers)[i];
      if (s->cancelled.load(std::memory_order_acquire)) continue;
      if (s->stream) {
        auto r = AnyStream::Sent::Yes;
        try {
          r = s->stream->try_send(typeid(T), &msg);
        } catch (...) { // it could not be copied
          if (result) result = unexpected(detail::error_of(std::current_exception()));
        }
        if (r == AnyStream::Sent::Gone) t->remove(s->id);
        if (r != AnyStream::Sent::Full) continue;
        return publish_rest(std::move(t), std::move(subscribers), i, std::nullopt, result, std::move(msg), std::move(ctx));
      }
      std::optional<StageStep<void>> step;
      try {
        step.emplace(s->handler(Msg(msg), ctx));
        if (step->await_ready()) {
          if (auto r = step->await_resume(); !r && result) result = std::move(r);
          continue;
        }
      } catch (...) {
        if (result) result = unexpected(detail::error_of(std::current_exception()));
        continue;
      }
      return publish_rest(std::move(t), std::move(subscribers), i, std::move(step), result, std::move(msg), std::move(ctx));
    }
    return result;
  }

  /**
   * @brief Give the message to all subscribers without waiting.
   *
   * Handlers run on the dispatcher given to start(). @returns False if any did not get it: a
   * stream is full or has another type, a handler has too much to do, or the topic is closed.
   */
  template <typename T>
  bool try_publish(std::string_view topic, T msg, Context ctx = {}) {
    const auto t = find(topic);
    if (!t) return true;
    if (t->closed.load(std::memory_order_acquire)) return false;
    bool all = true;
    const auto subscribers = t->list(); // keeps it while others change the topic
    for (const auto &s : *subscribers) {
      if (s->cancelled.load(std::memory_order_acquire)) continue;
      try {
        if (s->stream) all &= t->try_send(*s, typeid(T), &msg);
        else all &= call_later(s, msg, ctx);
      } catch (...) { // no memory for this one
        all = false;
      }
    }
    return all;
  }

  /// Publishing fails from now on, and the streams end when they are empty.
  void close_topic(std::string_view topic) {
    if (const auto t = find(topic)) t->close();
  }

  /// How many a message would go to.
  [[nodiscard]] size_t subscriber_count(std::string_view topic) const {
    const auto t = find(topic);
    return t ? static_cast<size_t>(std::ranges::count_if(*t->list(), [](const auto &s) { return s->alive(); })) : 0;
  }

  /// Every topic that has ever been subscribed to, but for forget_topic().
  [[nodiscard]] std::vector<std::string> topics() const {
    const std::shared_lock lock(mu_);
    std::vector<std::string> names;
    names.reserve(topics_.size());
    for (const auto &[name, t] : topics_) names.push_back(name);
    return names;
  }

  /// close_topic(), and nothing is left of it. For names that come and go, such as one for each client: otherwise every
  /// topic that there has ever been takes some memory. Subscribed to again it is a new one.
  void forget_topic(std::string_view topic) {
    std::shared_ptr<Topic> t;
    {
      const std::lock_guard lock(mu_);
      const auto it = topics_.find(topic);
      if (it == topics_.end()) return;
      t = std::move(it->second);
      topics_.erase(it);
    }
    t->close();
  }

  /// close_topic() for all.
  Task<void> drain() {
    const std::shared_lock lock(mu_); // no list of the names, which would need memory
    for (const auto &[name, t] : topics_) t->close();
    co_return;
  }

private:
  /// A stream without its type.
  class AnyStream {
  public:
    AnyStream() = default;
    AnyStream(const AnyStream &) = delete;
    AnyStream &operator=(const AnyStream &) = delete;
    virtual ~AnyStream() = default;
    enum class Sent { Yes, Full, Gone, OtherType };
    virtual Sent try_send(const std::type_info &type, const void *msg) = 0;
    virtual Task<void> send(const void *msg) = 0;
    virtual void close() = 0;
    [[nodiscard]] virtual bool alive() const = 0;
  };

  template <typename T>
  class StreamOf final : public AnyStream {
  public:
    explicit StreamOf(std::weak_ptr<AsyncChannel<T>> c) : channel_(std::move(c)) {}
    Sent try_send(const std::type_info &type, const void *msg) override {
      const auto c = channel_.lock();
      if (!c || c->is_closed()) return Sent::Gone;
      if (type != typeid(T)) return Sent::OtherType;
      if (c->try_send(*static_cast<const T *>(msg))) return Sent::Yes;
      return c->is_closed() ? Sent::Gone : Sent::Full;
    }
    Task<void> send(const void *msg) override {
      if (const auto c = channel_.lock()) (void)co_await c->send(*static_cast<const T *>(msg));
    }
    void close() override {
      if (const auto c = channel_.lock()) c->close();
    }
    [[nodiscard]] bool alive() const override {
      const auto c = channel_.lock();
      return c && !c->is_closed();
    }

  private:
    std::weak_ptr<AsyncChannel<T>> channel_;
  };

  /// Either a handler or a stream.
  struct Subscriber {
    size_t id = 0;
    Handler handler;
    size_t cap = 0;
    std::atomic<size_t> running{0};
    std::atomic<bool> cancelled{false};
    std::unique_ptr<AnyStream> stream;
    std::shared_ptr<void> keep;
    [[nodiscard]] bool alive() const { return !cancelled.load(std::memory_order_acquire) && (!stream || stream->alive()); }
  };

  struct Topic {
    using List = std::vector<std::shared_ptr<Subscriber>>;

    std::shared_ptr<const List> list() const {
      const std::shared_lock lock(mu);
      return subscribers;
    }
    /// The list is replaced, not changed: publishers go on with the one they have.
    template <typename F>
    void change(F &&f) {
      std::shared_ptr<const List> old;
      const std::lock_guard lock(mu);
      auto next = std::make_shared<List>(*subscribers);
      std::forward<F>(f)(*next);
      old = std::exchange(subscribers, std::move(next));
    }
    void remove(size_t id) noexcept {
      const auto now = list();
      for (const auto &s : *now)
        if (s->id == id) s->cancelled.store(true, std::memory_order_release); // also for calls that try_publish() has asked for
      try {
        change([&](List &l) { std::erase_if(l, [&](const auto &s) { return s->id == id; }); });
      } catch (const std::bad_alloc &) {} // NOLINT(bugprone-empty-catch): it gets nothing more, and the next change removes it
    }
    bool try_send(const Subscriber &s, const std::type_info &type, const void *msg) {
      const auto r = s.stream->try_send(type, msg);
      if (r == AnyStream::Sent::Gone) remove(s.id);
      return r == AnyStream::Sent::Yes || r == AnyStream::Sent::Gone;
    }
    void close() {
      closed.store(true, std::memory_order_release);
      const auto now = list();
      for (const auto &s : *now)
        if (s->stream) s->stream->close();
    }

    mutable std::shared_mutex mu;
    std::shared_ptr<const List> subscribers = std::make_shared<const List>();
    std::atomic<size_t> next_id{1};
    std::atomic<bool> closed{false};
  };

  /// The function of subscribe_accumulate().
  struct Accumulating {
    Task<void> task;
    std::weak_ptr<void> channel;
    void (*close)(void *) = nullptr;
    void start(Dispatcher &d) {
      d.stop_at_end(std::move(channel), close);
      d.spawn(std::move(task));
    }
  };

  struct Added {
    std::shared_ptr<Topic> topic;
    size_t id;
    operator Subscription() const { return Subscription(topic, id); } // NOLINT(google-explicit-constructor)
    size_t release() const { return id; }
  };

  Added add(std::string name, std::shared_ptr<Subscriber> s) {
    std::shared_ptr<Topic> t;
    {
      const std::lock_guard lock(mu_);
      auto &place = topics_[std::move(name)];
      if (!place) place = std::make_shared<Topic>();
      t = place;
    }
    s->id = t->next_id.fetch_add(1, std::memory_order_relaxed);
    const size_t id = s->id;
    t->change([&](auto &l) {
      std::erase_if(l, [](const auto &old) { return !old->alive(); });
      l.push_back(std::move(s));
    });
    return {std::move(t), id};
  }

  std::shared_ptr<Topic> find(std::string_view name) const {
    const std::shared_lock lock(mu_);
    const auto it = topics_.find(name);
    return it != topics_.end() ? it->second : nullptr;
  }

  /// From subscriber `i` on, which made publish() wait: with a full stream, or with a handler that has been called.
  template <typename T>
  static Task<Result<void>> publish_rest(std::shared_ptr<Topic> t, std::shared_ptr<const typename Topic::List> subscribers,
                                         size_t i, std::optional<StageStep<void>> called, Result<void> result, T msg, Context ctx) {
    for (; i < subscribers->size(); ++i) {
      const auto &s = (*subscribers)[i];
      if (!called && s->cancelled.load(std::memory_order_acquire)) continue;
      try {
        if (s->stream) {
          const auto r = s->stream->try_send(typeid(T), &msg);
          if (r == AnyStream::Sent::Full) co_await s->stream->send(&msg);
          else if (r == AnyStream::Sent::Gone) t->remove(s->id);
          continue;
        }
        if (!called) called.emplace(s->handler(Msg(msg), ctx));
        if (auto r = co_await *called; !r && result) result = std::move(r);
      } catch (...) {
        if (result) result = unexpected(detail::error_of(std::current_exception()));
      }
      called.reset();
    }
    co_return result;
  }

  template <typename T>
  bool call_later(const std::shared_ptr<Subscriber> &s, const T &msg, const Context &ctx) {
    Dispatcher *const d = home_->dispatcher.load(std::memory_order_acquire);
    if (d == nullptr) return false;
    if (s->running.fetch_add(1, std::memory_order_relaxed) >= s->cap) {
      s->running.fetch_sub(1, std::memory_order_relaxed);
      return false;
    }
    try {
      d->spawn([](std::shared_ptr<Subscriber> sub, Msg m, Context c) -> Task<void> {
        try {
          if (!sub->cancelled.load(std::memory_order_acquire)) (void)co_await sub->handler(std::move(m), std::move(c));
        } catch (...) {
          detail::report_exception();
        }
        sub->running.fetch_sub(1, std::memory_order_relaxed);
      }(s, Msg(msg), ctx));
    } catch (...) {
      s->running.fetch_sub(1, std::memory_order_relaxed);
      throw;
    }
    return true;
  }

  mutable std::shared_mutex mu_;
  std::unordered_map<std::string, std::shared_ptr<Topic>, StringHash, std::equal_to<>> topics_;
  /// The dispatcher takes itself out when it ends.
  struct Home {
    std::atomic<Dispatcher *> dispatcher{nullptr};
  };
  const std::shared_ptr<Home> home_ = std::make_shared<Home>();
  std::vector<Accumulating> waiting_; ///< Accumulating functions before start().
};

/// A StaticPipeline with the interface of an Action.
template <typename In, typename Out>
class SubpipelineAction {
public:
  /// @param pipeline Not started yet.
  explicit SubpipelineAction(StaticPipeline<In, Out> pipeline) : pipeline_(std::move(pipeline)) {}

  /// See StaticPipeline::push().
  StageStep<void> push(In item, Context ctx = {}) { return pipeline_.push(std::move(item), std::move(ctx)); }
  /// See StaticPipeline::try_push().
  bool try_push(In item, Context ctx = {}) { return pipeline_.try_push(std::move(item), std::move(ctx)); }

  /// With `out` the results go there, and it is closed after the last one.
  Result<void> start(Dispatcher &dispatcher, std::shared_ptr<AsyncChannel<ContextualItem<Out>>> out = nullptr) {
    if (out) {
      out_ = out;
      dispatcher.spawn([](auto from, auto to) -> Task<void> {
        while (auto item = co_await from->recv())
          if (!co_await to->send(std::move(*item))) from->close();
        to->close();
      }(pipeline_.output(), std::move(out)));
    }
    return pipeline_.start(dispatcher);
  }
  /// See StaticPipeline::drain().
  Task<void> drain() { return pipeline_.drain(); }
  /// See StaticPipeline::stop().
  void stop() { pipeline_.stop(); }
  /// The results: what start() was given, or else the output of the pipeline.
  [[nodiscard]] std::shared_ptr<AsyncChannel<ContextualItem<Out>>> output() const {
    return out_ ? out_ : pipeline_.output();
  }

private:
  StaticPipeline<In, Out> pipeline_;
  std::shared_ptr<AsyncChannel<ContextualItem<Out>>> out_;
};

/// For PipelineBuilder::with_source(): the messages of a topic. The bus has to outlive the pipeline.
template <typename T>
class MessageBusSource {
public:
  /// @param cap Messages that can wait.
  MessageBusSource(MessageBus &bus, std::string topic, size_t cap = 256)
      : bus_(&bus), topic_(std::move(topic)), cap_(cap) {}

  /// Subscribes. The pipeline calls it.
  Result<void> init() {
    stream_ = bus_->subscribe_stream<T>(topic_, cap_);
    return {};
  }
  /// The next message. Valid until the next call.
  Step<std::optional<const T *>> next() {
    if (item_ = stream_->receiver_goes_on_too_long() ? std::nullopt : stream_->try_recv(); item_) return std::optional<const T *>(&*item_);
    return wait();
  }
  /// No more messages.
  void close() {
    if (stream_) stream_->close();
  }

private:
  Task<std::optional<const T *>> wait() {
    item_ = co_await stream_->recv();
    if (!item_) co_return std::nullopt;
    co_return &*item_;
  }

  MessageBus *bus_;
  std::string topic_;
  size_t cap_;
  std::shared_ptr<AsyncChannel<T>> stream_;
  std::optional<T> item_;
};

/// For PipelineBuilder::with_sink(): publishes everything. The bus has to outlive the pipeline.
template <typename T>
class MessageBusSink {
public:
  /// @param topic Where to.
  MessageBusSink(MessageBus &bus, std::string topic) : bus_(&bus), topic_(std::move(topic)) {}
  /// Does nothing.
  Result<void> init() noexcept { return {}; }
  /// Publish a message.
  StageStep<void> sink(const T &msg) { return bus_->publish(topic_, msg); }

private:
  MessageBus *bus_;
  std::string topic_;
};

} // namespace qbuem

/** @} */
