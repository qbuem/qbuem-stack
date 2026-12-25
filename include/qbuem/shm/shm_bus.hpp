#pragma once

/**
 * @file qbuem/shm/shm_bus.hpp
 * @brief SHMBus — channels by name, within a process or between processes.
 * @defgroup qbuem_shm_bus SHMBus
 * @ingroup qbuem_shm
 *
 * | Scope         | Made of           | Reaches |
 * |---------------|-------------------|---------|
 * | `LOCAL_ONLY`  | `AsyncChannel<T>` | the threads of this process |
 * | `SYSTEM_WIDE` | `SHMChannel<T>`   | every process that declares the same topic |
 *
 * A message goes to **one** of the subscribers of its topic, as with any channel. For a copy to
 * each of them, use `MessageBus` (within a process) or one topic per subscriber.
 *
 * @code
 * SHMBus bus;
 * bus.declare<Order>("orders", TopicScope::SYSTEM_WIDE, 4096); // in each process, in any order
 *
 * co_await bus.publish("orders", order);
 *
 * auto sub = bus.subscribe<Order>("orders");
 * while (auto order = co_await sub->recv()) use(**order);
 * @endcode
 *
 * `SHMSource` and `SHMSink` connect a pipeline to a channel:
 * @code
 * auto pipeline = PipelineBuilder<Order, Order>{}
 *     .with_source(SHMSource<Order>("orders.raw"))
 *     .add<Order>(normalize)
 *     .with_sink(SHMSink<Order>("orders.clean"))
 *     .build();
 * @endcode
 * @{
 */

#include <qbuem/common.hpp>
#include <qbuem/core/task.hpp>
#include <qbuem/pipeline/async_channel.hpp>
#include <qbuem/shm/shm_broadcast.hpp>
#include <qbuem/shm/shm_byte_channel.hpp>
#include <qbuem/shm/shm_channel.hpp>

#include <array>
#include <atomic>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

namespace qbuem::shm {

/** @brief Who can see a topic. */
enum class TopicScope : uint8_t {
  LOCAL_ONLY = 0, ///< This process.
  SYSTEM_WIDE = 1 ///< All processes of this user.
};

/** @brief One reader of a topic. For one coroutine at a time; the bus must outlive it. */
template <typename T>
class ISubscription {
public:
  virtual ~ISubscription() = default;

  /** @brief The next message, or nothing if the topic is closed. Valid until the next call. */
  virtual Step<std::optional<const T *>> recv() = 0;
  /** @brief The next message if there is one. Valid until the next call. */
  virtual std::optional<const T *> try_recv() = 0;
  /// Its name.
  [[nodiscard]] virtual std::string_view topic() const noexcept = 0;
  /// Who can see it.
  [[nodiscard]] virtual TopicScope scope() const noexcept = 0;
};

/** @brief See the top of this file. All functions may be called from any thread. */
class SHMBus {
public:
  /// Topics that there can be.
  static constexpr size_t kMaxTopics = 64;

  SHMBus() = default;
  SHMBus(const SHMBus &) = delete;
  SHMBus &operator=(const SHMBus &) = delete;

  /**
   * @brief Add a topic for messages of type `T`.
   *
   * With `SYSTEM_WIDE` an existing channel of that name is used, whatever its capacity.
   *
   * @returns False if this bus has the topic, or 64 others, or the channel could not be made.
   */
  template <typename T>
  bool declare(std::string_view name, TopicScope scope, size_t capacity = 1024) {
    const std::scoped_lock lock(mutex_);
    const size_t n = count_.load(std::memory_order_relaxed);
    if (n == kMaxTopics || find(name) != nullptr) return false;
    std::shared_ptr<void> channel;
    if (scope == TopicScope::LOCAL_ONLY) {
      channel = std::make_shared<AsyncChannel<T>>(capacity);
    } else {
      if constexpr (std::is_trivially_copyable_v<T>) {
        auto c = SHMChannel<T>::open_or_create(name, capacity);
        if (!c) return false;
        channel = std::shared_ptr<SHMChannel<T>>(std::move(*c));
      } else {
        return false; // only bytes can be shared between processes
      }
    }
    topics_[n] = {std::string(name), scope, type_id<T>(), std::move(channel)};
    count_.store(n + 1, std::memory_order_release);
    return true;
  }

  /** @brief Send, and wait for room. Fails if the topic is unknown, of another type or closed. */
  template <typename T>
  Step<Result<void>> publish(std::string_view name, T msg) {
    const Topic *t = find(name);
    if (t == nullptr) return std::unexpected(std::make_error_code(std::errc::no_such_file_or_directory));
    if (t->type != type_id<T>()) return std::unexpected(std::make_error_code(std::errc::invalid_argument));
    if constexpr (std::is_trivially_copyable_v<T>) {
      if (t->scope == TopicScope::SYSTEM_WIDE) {
        if (shared<T>(*t).try_send(msg)) return Result<void>{};
        return wait_to_send(shared<T>(*t), std::move(msg));
      }
    }
    if (local<T>(*t).send_batch({&msg, 1}) == 1) return Result<void>{};
    return wait_to_send(local<T>(*t), std::move(msg));
  }

  /** @brief Send if there is room. */
  template <typename T>
  bool try_publish(std::string_view name, const T &msg) {
    const Topic *t = find(name);
    if (t == nullptr || t->type != type_id<T>()) return false;
    if constexpr (std::is_trivially_copyable_v<T>)
      if (t->scope == TopicScope::SYSTEM_WIDE) return shared<T>(*t).try_send(msg);
    return local<T>(*t).try_send(msg);
  }

  /** @brief A reader of a topic. Null if the topic is unknown or of another type. */
  template <typename T>
  std::unique_ptr<ISubscription<T>> subscribe(std::string_view name) {
    const Topic *t = find(name);
    if (t == nullptr || t->type != type_id<T>()) return nullptr;
    if constexpr (std::is_trivially_copyable_v<T>)
      if (t->scope == TopicScope::SYSTEM_WIDE) return std::make_unique<Reader<T, SHMChannel<T>, SHMView<T>>>(*t);
    return std::make_unique<Reader<T, AsyncChannel<T>, T>>(*t);
  }

  /** @brief End a topic, for all processes that use it. Subscribers still get what has been sent. */
  template <typename T>
  void close(std::string_view name) {
    const Topic *t = find(name);
    if (t == nullptr || t->type != type_id<T>()) return;
    if constexpr (std::is_trivially_copyable_v<T>)
      if (t->scope == TopicScope::SYSTEM_WIDE) return shared<T>(*t).close();
    local<T>(*t).close();
  }

  /// How many there are.
  [[nodiscard]] size_t topic_count() const noexcept { return count_.load(std::memory_order_acquire); }
  /// Has it been declared?
  [[nodiscard]] bool has_topic(std::string_view name) const noexcept { return find(name) != nullptr; }

private:
  struct Topic {
    std::string name;
    TopicScope scope = TopicScope::LOCAL_ONLY;
    const void *type = nullptr;
    std::shared_ptr<void> channel;
  };

  template <typename T, typename Channel, typename Held>
  class Reader final : public ISubscription<T> {
  public:
    explicit Reader(const Topic &t) : topic_(t), channel_(*static_cast<Channel *>(t.channel.get())) {}
    Step<std::optional<const T *>> recv() override {
      if (const auto now = try_recv()) return now;
      return wait();
    }
    std::optional<const T *> try_recv() override {
      held_.reset();
      held_ = channel_.try_recv();
      return message();
    }
    [[nodiscard]] std::string_view topic() const noexcept override { return topic_.name; }
    [[nodiscard]] TopicScope scope() const noexcept override { return topic_.scope; }

  private:
    Task<std::optional<const T *>> wait() {
      held_ = co_await channel_.recv();
      co_return message();
    }
    std::optional<const T *> message() const noexcept {
      if (!held_) return std::nullopt;
      if constexpr (std::is_same_v<Held, T>) return &*held_;
      else return held_->get();
    }
    const Topic &topic_;
    Channel &channel_;
    std::optional<Held> held_;
  };

  template <typename Channel, typename T>
  static Task<Result<void>> wait_to_send(Channel &channel, T msg) {
    co_return co_await channel.send(std::move(msg));
  }

  template <typename T>
  static const void *type_id() noexcept {
    static const char id = 0;
    return &id;
  }
  template <typename T>
  static SHMChannel<T> &shared(const Topic &t) noexcept { return *static_cast<SHMChannel<T> *>(t.channel.get()); }
  template <typename T>
  static AsyncChannel<T> &local(const Topic &t) noexcept { return *static_cast<AsyncChannel<T> *>(t.channel.get()); }

  [[nodiscard]] const Topic *find(std::string_view name) const noexcept {
    const size_t n = count_.load(std::memory_order_acquire);
    for (size_t i = 0; i < n; ++i)
      if (topics_[i].name == name) return &topics_[i];
    return nullptr;
  }

  std::mutex mutex_; // for declare(). A topic does not change once it is counted.
  std::array<Topic, kMaxTopics> topics_;
  std::atomic<size_t> count_{0};
};

// ─── Pipelines ────────────────────────────────────────────────────────────────

/** @brief Start of a pipeline: the messages of a channel that another has made. */
template <typename T>
class SHMSource {
public:
  /// @param channel Its name. Somebody must have created it before the pipeline starts.
  explicit SHMSource(std::string_view channel) : name_(channel) {}

  /// Opens the channel. The pipeline calls it.
  Result<void> init() {
    auto r = SHMChannel<T>::open(name_);
    if (!r) return std::unexpected(r.error());
    channel_ = std::move(*r);
    return {};
  }
  /** @brief The next message, or nothing if the channel is closed. */
  auto next() { return channel_->recv(); }
  /** @brief Stop reading. The channel stays open for others. */
  void close() {
    if (channel_) channel_->stop();
  }

private:
  std::string name_;
  typename SHMChannel<T>::Ptr channel_;
};

/** @brief Start of a pipeline: every message of an SHMPublisher, like for all its other subscribers. */
template <typename T>
class SHMBroadcastSource {
public:
  /// @param name As the publisher has it. It must exist before the pipeline starts.
  explicit SHMBroadcastSource(std::string_view name) : name_(name) {}

  /// Subscribes. The pipeline calls it.
  Result<void> init() {
    auto r = SHMSubscriber<T>::open(name_);
    if (!r) return std::unexpected(r.error());
    subscriber_ = std::move(*r);
    return {};
  }
  /// The next message.
  auto next() { return subscriber_->recv(); }
  /// Stop reading.
  void close() {
    if (subscriber_) subscriber_->stop();
  }

private:
  std::string name_;
  typename SHMSubscriber<T>::Ptr subscriber_;
};

/** @brief End of a pipeline: tells everything to all subscribers. Never waits for them. */
template <typename T>
class SHMBroadcastSink {
public:
  /// @param name For the subscribers.
  /// @param capacity Messages that the ring keeps for those who are slow.
  explicit SHMBroadcastSink(std::string_view name, size_t capacity = 1024) : name_(name), capacity_(capacity) {}

  /// Creates the ring. The pipeline calls it.
  Result<void> init() {
    auto r = SHMPublisher<T>::create(name_, capacity_);
    if (!r) return std::unexpected(r.error());
    publisher_ = std::move(*r);
    return {};
  }
  /// Publish a message. Does not wait for subscribers.
  Step<Result<void>> sink(const T &msg) {
    publisher_->publish(msg);
    return Result<void>{};
  }

private:
  std::string name_;
  size_t capacity_;
  typename SHMPublisher<T>::Ptr publisher_;
};

/** @brief End of a pipeline: puts everything into a channel, which it makes if there is none. */
template <typename T>
class SHMSink {
public:
  /// @param channel Its name.
  /// @param capacity Messages that it has room for.
  explicit SHMSink(std::string_view channel, size_t capacity = 1024) : name_(channel), capacity_(capacity) {}

  /// Creates the channel. The pipeline calls it.
  Result<void> init() {
    auto r = SHMChannel<T>::open_or_create(name_, capacity_);
    if (!r) return std::unexpected(r.error());
    channel_ = std::move(*r);
    return {};
  }
  /** @brief Send, and wait while the channel is full. */
  Step<Result<void>> sink(const T &msg) {
    if (channel_->try_send(msg)) return Result<void>{};
    return Task<Result<void>>(channel_->send(msg));
  }

private:
  std::string name_;
  size_t capacity_;
  typename SHMChannel<T>::Ptr channel_;
};

/**
 * @brief Start of a pipeline: the messages of an SHMSender, each copied into a `std::string`.
 *
 * With `with_source()` of a `PipelineBuilder<std::string, …>`.
 */
class SHMBytesSource {
public:
  /// @param name As the sender has it. It must exist before the pipeline starts.
  explicit SHMBytesSource(std::string_view name) : name_(name) {}

  /// Opens the channel. The pipeline calls it.
  Result<void> init() {
    auto r = SHMReceiver::open(name_);
    if (!r) return std::unexpected(r.error());
    receiver_ = std::move(*r);
    return {};
  }
  /// The next message, as a copy.
  Step<std::optional<std::string>> next() {
    if (const auto msg = receiver_->try_recv()) return std::optional<std::string>(msg->text());
    return wait(*receiver_);
  }
  /// Stop reading.
  void close() {
    if (receiver_) receiver_->stop();
  }

private:
  static Task<std::optional<std::string>> wait(SHMReceiver &r) {
    if (const auto msg = co_await r.recv()) co_return std::string(msg->text());
    co_return std::nullopt;
  }

  std::string name_;
  SHMReceiver::Ptr receiver_;
};

/** @brief End of a pipeline: sends text, or whatever becomes a `std::string_view`, to an SHMReceiver. */
class SHMBytesSink {
public:
  /// @param name For the receiver.
  /// @param capacity Bytes that it has room for.
  explicit SHMBytesSink(std::string_view name, size_t capacity = size_t{1} << 20U) : name_(name), capacity_(capacity) {}

  /// Creates the channel. The pipeline calls it.
  Result<void> init() {
    auto r = SHMSender::create(name_, capacity_);
    if (!r) return std::unexpected(r.error());
    sender_ = std::move(*r);
    return {};
  }
  /** @brief Send, and wait for room. `message_size` if it is too long for the capacity. */
  template <typename T>
    requires std::convertible_to<const T &, std::string_view>
  Step<Result<void>> sink(const T &msg) {
    const std::string_view text = msg;
    if (sender_->try_send(text)) return Result<void>{};
    return Task<Result<void>>(sender_->send(text));
  }

private:
  std::string name_;
  size_t capacity_;
  SHMSender::Ptr sender_;
};

} // namespace qbuem::shm

/** @} */
