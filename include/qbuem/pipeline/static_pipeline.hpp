#pragma once

/**
 * @file qbuem/pipeline/static_pipeline.hpp
 * @brief Actions connected one after the other, with types checked by the compiler.
 * @defgroup qbuem_static_pipeline StaticPipeline
 * @ingroup qbuem_pipeline
 *
 * @code
 * auto pipeline = PipelineBuilder<RawEvent>{}
 *     .add<ParsedEvent>(parse)
 *     .add<StoredEvent>(store, {.min_workers = 4})
 *     .build();
 * pipeline.start(dispatcher);
 * co_await pipeline.push(raw);
 * co_await pipeline.drain();
 * @endcode
 *
 * The workers of a stage take their items directly from the channel into which the stage before
 * writes. The results of the last stage are in output(): somebody has to take them out, or the
 * pipeline comes to a halt when it is full. Alternatively give it a sink.
 *
 * Declare the dispatcher before the pipeline. If it is destroyed first, it stops the pipeline.
 * @{
 */

#include <qbuem/core/awaiters.hpp>
#include <qbuem/pipeline/action.hpp>
#include <qbuem/channel/async_channel.hpp>
#include <qbuem/pipeline/concepts.hpp>
#include <qbuem/pipeline/context.hpp>
#include <qbuem/pipeline/stage.hpp>

#include <algorithm>
#include <atomic>
#include <memory>
#include <type_traits>
#include <utility>
#include <vector>

namespace qbuem {

/// Something that takes items of a type, whatever happens to them.
template <typename T>
class IPipelineInput {
public:
  virtual ~IPipelineInput() = default;
  /// Give it an item. Waits while there is no room.
  virtual StageStep<void> push(T item, Context ctx = {}) = 0;
  /// Give it an item if there is room. False if there is none.
  virtual bool try_push(T item, Context ctx = {}) = 0;
};

namespace detail {

/// A stage of any type.
class AnyStage {
public:
  AnyStage() = default;
  AnyStage(const AnyStage &) = delete;
  AnyStage &operator=(const AnyStage &) = delete;
  virtual ~AnyStage() = default;
  virtual Result<void> start(Dispatcher &d) = 0;
  virtual Task<void> drain() = 0;
  virtual void stop() = 0;
};

/// The channel between two stages. The one that reads from it decides how large it is.
template <typename T>
struct Link {
  std::shared_ptr<ItemChannel<T>> channel;
  size_t capacity = 256;
  const std::shared_ptr<ItemChannel<T>> &get() {
    if (!channel) channel = std::make_shared<ItemChannel<T>>(capacity);
    return channel;
  }
};

template <typename In, typename Out>
class ActionStage final : public AnyStage {
public:
  ActionStage(Action<In, Out> a, std::shared_ptr<Link<Out>> out) : action_(std::move(a)), out_(std::move(out)) {}
  Result<void> start(Dispatcher &d) override {
    action_.start(d, out_->get());
    return {};
  }
  Task<void> drain() override { return action_.drain(); }
  void stop() override { action_.stop(); }

private:
  Action<In, Out> action_;
  std::shared_ptr<Link<Out>> out_;
};

/// Counted from before it starts until it calls leave(), but not if it cannot be started.
template <typename F>
void start_one(Dispatcher &d, WorkerCount &count, F make) {
  count.enter();
  try {
    d.spawn(make());
  } catch (...) {
    count.leave();
    throw;
  }
}

template <typename T, typename Source>
class SourceStage final : public AnyStage {
  struct State {
    Source source;
    std::shared_ptr<ItemChannel<T>> out;
    ItemErrorFn on_error;
    WorkerCount running;
    std::atomic<bool> ending{false};
  };

public:
  SourceStage(Source s, std::shared_ptr<ItemChannel<T>> out, ItemErrorFn on_error)
      : state_(std::make_shared<State>(std::move(s), std::move(out), std::move(on_error))) {}
  Result<void> start(Dispatcher &d) override {
    if (auto r = state_->source.init(); !r) return unexpected(r.error());
    start_one(d, state_->running, [this] { return run(state_); });
    return {};
  }
  /// What has been taken from the source is still handed on.
  Task<void> drain() override {
    end();
    return wait(state_);
  }
  void stop() override {
    end();
    state_->out->close();
  }

private:
  void end() {
    state_->ending.store(true, std::memory_order_relaxed);
    if constexpr (requires(Source &s) { s.close(); }) (void)guarded([this] { state_->source.close(); });
  }

  static Task<void> run(std::shared_ptr<State> st) {
    // Items that are there already are handed on together, like in a stage.
    constexpr size_t kMost = kGroup<ContextualItem<T>>;
    Group<ContextualItem<T>, kMost> items;
    GroupPace pace(kMost);
    size_t wanted = 1;
    const auto take = [&items](auto &item) {
      if (!item) return false;
      if constexpr (std::is_convertible_v<decltype(*std::move(item)), T>) {
        items.push(ContextualItem<T>{*std::move(item), {}});
      } else {
        if (*item == nullptr) return false;
        items.push(ContextualItem<T>{**item, {}});
      }
      return true;
    };
    for (bool more = true; more && !st->ending.load(std::memory_order_relaxed);) {
      std::error_code failed;
      try {
        if (items.empty()) {
          wanted = pace.others() + 1;
          pace.begin(wanted - 1);
        }
        auto &&next = st->source.next();
        bool had_to_wait = false;
        if constexpr (requires { next.await_ready(); next.await_resume(); }) {
          if (next.await_ready()) {
            auto item = next.await_resume();
            more = take(item);
          } else {
            had_to_wait = true;
          }
        } else {
          had_to_wait = true;
        }
        if (had_to_wait) {
          while (some_are_left(*st->out, items))
            if (!co_await st->out->send(items.pop())) more = false;
          if (!more) break;
          auto item = co_await std::forward<decltype(next)>(next);
          more = take(item);
        }
        if (!items.empty() && (had_to_wait || !more || items.size() >= wanted)) {
          if (!had_to_wait && more) pace.end();
          while (some_are_left(*st->out, items))
            if (!co_await st->out->send(items.pop())) more = false;
        }
      } catch (const std::bad_alloc &) { // that does not have to be the end
        failed = std::make_error_code(std::errc::not_enough_memory);
      } catch (...) { // the end of the source, but not like any other
        failed = error_of(std::current_exception());
        more = false;
      }
      if (!failed) continue;
      tell(st->on_error, failed, {});
      if (more) co_await sleep(1);
    }
    while (some_are_left(*st->out, items))
      if (!co_await st->out->send(items.pop())) items.drop(items.size());
    st->out->close();
    st->running.leave();
  }
  static Task<void> wait(std::shared_ptr<State> st) { co_await st->running.idle(); }

  std::shared_ptr<State> state_;
};

template <typename T, typename Sink>
class SinkStage final : public AnyStage {
  struct State {
    Sink sink;
    std::shared_ptr<Link<T>> in;
    ItemErrorFn on_error;
    WorkerCount running;
  };

public:
  SinkStage(Sink s, std::shared_ptr<Link<T>> in, ItemErrorFn on_error)
      : state_(std::make_shared<State>(std::move(s), std::move(in), std::move(on_error))) {}
  Result<void> start(Dispatcher &d) override {
    if (auto r = state_->sink.init(); !r) return unexpected(r.error());
    start_one(d, state_->running, [this] { return run(state_); });
    return {};
  }
  Task<void> drain() override { return wait(state_); }
  void stop() override { state_->in->get()->close(); }

private:
  static Task<void> run(std::shared_ptr<State> st) {
    const auto in = st->in->get();
    Group<ContextualItem<T>, kGroup<ContextualItem<T>>> waiting;
    for (;;) {
      std::optional<ContextualItem<T>> item;
      if (waiting.empty()) {
        auto receiving = in->recv();
        item = co_await receiving;
        if (!item) break;
        if (!receiving.has_waited())
          (void)in->try_recv_each(kGroup<ContextualItem<T>> - 1,
                                  [&](ContextualItem<T> &&i) { waiting.push(std::move(i)); });
      } else {
        item.emplace(waiting.pop());
      }
      std::error_code error;
      try {
        if constexpr (std::is_void_v<decltype(st->sink.sink(item->value).await_resume())>) {
          co_await st->sink.sink(item->value);
        } else {
          if (auto r = co_await st->sink.sink(item->value); !r) error = r.error();
        }
      } catch (...) {
        error = error_of(std::current_exception());
      }
      if (error) tell(st->on_error, error, item->ctx);
    }
    if constexpr (requires(Sink &s) { s.finish(); }) {
      std::error_code error;
      try {
        if (auto r = co_await st->sink.finish(); !r) error = r.error();
      } catch (...) {
        error = error_of(std::current_exception());
      }
      if (error) tell(st->on_error, error, {});
    }
    st->running.leave();
  }
  static Task<void> wait(std::shared_ptr<State> st) {
    st->in->get()->close(); // done already unless there is no stage before
    co_await st->running.idle();
  }

  std::shared_ptr<State> state_;
};

} // namespace detail

/// Made by PipelineBuilder.
template <typename In, typename Out>
class StaticPipeline : public IPipelineInput<In> {
public:
  /// What it is doing.
  enum class State { Created, Starting, Running, Draining, Stopped };

  /// For PipelineBuilder.
  StaticPipeline(std::shared_ptr<AsyncChannel<ContextualItem<In>>> head,
                 std::shared_ptr<AsyncChannel<ContextualItem<Out>>> tail,
                 std::vector<std::shared_ptr<detail::AnyStage>> stages)
      : shared_(std::make_shared<Shared>(std::move(head), std::move(tail), std::move(stages))) {}
  StaticPipeline(const StaticPipeline &) = delete;
  StaticPipeline &operator=(const StaticPipeline &) = delete;
  StaticPipeline(StaticPipeline &&) noexcept = default;
  StaticPipeline &operator=(StaticPipeline &&o) noexcept {
    if (this != &o) {
      if (shared_) stop();
      shared_ = std::move(o.shared_);
    }
    return *this;
  }
  /// Stops it. Call drain() before if what it has received shall be finished.
  ~StaticPipeline() override {
    if (shared_) stop();
  }

  /// To be called once. An error of a source's or sink's `init()` stops the pipeline.
  Result<void> start(Dispatcher &dispatcher) {
    State expected = State::Created;
    if (!shared_->state.compare_exchange_strong(expected, State::Starting))
      return unexpected(std::make_error_code(std::errc::operation_not_permitted));
    // From the end, so that the first item finds everything in place.
    try {
      dispatcher.stop_at_end(shared_, [](void *shared) { stop(*static_cast<Shared *>(shared)); });
      for (auto it = shared_->stages.rbegin(); it != shared_->stages.rend(); ++it) {
        if (auto r = (*it)->start(dispatcher); !r) {
          stop();
          return r;
        }
      }
    } catch (...) { // from init(), or no memory
      stop();
      throw;
    }
    expected = State::Starting;
    shared_->state.compare_exchange_strong(expected, State::Running);
    return {};
  }

  /**
   * @brief No more input. Waits until everything received has gone through all stages.
   *
   * Without a sink somebody has to empty output() meanwhile, if there is more than fits.
   */
  Task<void> drain() { return drain(shared_); }

  /// No more input, and what has not been started is thrown away. Does not wait.
  void stop() { stop(*shared_); }

  /// Waits while the input is full. An error after drain() or stop().
  StageStep<void> push(In item, Context ctx = {}) override {
    ContextualItem<In> it{std::move(item), std::move(ctx)};
    if (shared_->head->send_batch({&it, 1}) == 1) return Result<void>{};
    return Task<Result<void>>(shared_->head->send(std::move(it)));
  }
  /// False if the input is full or closed.
  bool try_push(In item, Context ctx = {}) override {
    return shared_->head->try_send(ContextualItem<In>{std::move(item), std::move(ctx)});
  }

  /// The channel into which push() writes.
  [[nodiscard]] std::shared_ptr<AsyncChannel<ContextualItem<In>>> input() const { return shared_->head; }
  /// The results. It is closed after the last one.
  [[nodiscard]] std::shared_ptr<AsyncChannel<ContextualItem<Out>>> output() const { return shared_->tail; }
  /// What it is doing.
  [[nodiscard]] State state() const noexcept { return shared_->state.load(); }

private:
  struct Shared {
    std::shared_ptr<AsyncChannel<ContextualItem<In>>> head;
    std::shared_ptr<AsyncChannel<ContextualItem<Out>>> tail;
    std::vector<std::shared_ptr<detail::AnyStage>> stages;
    std::atomic<State> state{State::Created};
  };
  static void stop(Shared &sh) {
    sh.state.store(State::Stopped);
    for (auto &s : sh.stages) s->stop();
    sh.head->close();
    sh.tail->close();
  }

  static Task<void> drain(std::shared_ptr<Shared> s) {
    State expected = State::Running;
    if (!s->state.compare_exchange_strong(expected, State::Draining)) co_return;
    // The first stage ends when its input is closed and empty, and then closes that of the second.
    try {
      for (auto &stage : s->stages) co_await stage->drain();
    } catch (...) { // no memory: it can be called again
      expected = State::Draining;
      s->state.compare_exchange_strong(expected, State::Running);
      throw;
    }
    expected = State::Draining;
    s->state.compare_exchange_strong(expected, State::Stopped);
  }

  std::shared_ptr<Shared> shared_;
};

/**
 * @tparam OrigIn What the pipeline takes.
 * @tparam CurOut What the last stage so far gives.
 */
template <typename OrigIn, typename CurOut = OrigIn>
class PipelineBuilder {
public:
  /// Settings of a stage.
  using Config = ActionConfig;

  PipelineBuilder() = default;

  /**
   * @brief Begin with a source instead of push().
   *
   * It has `Result<void> init()`, `next()`, which gives `std::optional<T>` or
   * `std::optional<const T *>`, as a `Step`, a `Task` or anything else to `co_await`, and nothing at
   * the end; and optionally `void close()`, after which next() must come back. What a pointer
   * points to is copied before next() is called again. If next() throws, that is the end as well, and
   * @p on_error is told.
   */
  template <typename Source>
    requires std::same_as<OrigIn, CurOut>
  PipelineBuilder with_source(Source source, size_t cap = 256, ItemErrorFn on_error = {}) && {
    tail_ = std::make_shared<detail::Link<CurOut>>();
    tail_->capacity = cap;
    head_ = tail_;
    stages_.push_back(std::make_shared<detail::SourceStage<CurOut, Source>>(std::move(source), tail_->get(), std::move(on_error)));
    return std::move(*this);
  }
  /// The same for a builder with a name.
  template <typename Source>
    requires std::same_as<OrigIn, CurOut>
  PipelineBuilder with_source(Source source, size_t cap = 256, ItemErrorFn on_error = {}) & {
    return std::move(*this).with_source(std::move(source), cap, std::move(on_error));
  }

  /**
   * @brief End with a sink instead of output().
   *
   * It has `Result<void> init()` and `Step<Result<void>> sink(const T &)`, and may have
   * `Task<Result<void>> finish()` for after the last item. A `Task` will do in place of a `Step`.
   */
  template <typename Sink>
  PipelineBuilder with_sink(Sink sink, ItemErrorFn on_error = {}) && {
    begin();
    stages_.push_back(
        std::make_shared<detail::SinkStage<CurOut, Sink>>(std::move(sink), tail_, std::move(on_error)));
    return std::move(*this);
  }
  /// The same for a builder with a name.
  template <typename Sink>
  PipelineBuilder with_sink(Sink sink, ItemErrorFn on_error = {}) & {
    return std::move(*this).with_sink(std::move(sink), std::move(on_error));
  }

  /// Another stage. See Action for `fn` and `cfg`, and chain() for several functions in one stage.
  template <typename FnT>
    requires ActionFn<FnT, CurOut, stage_out_t<FnT, CurOut>>
  auto add(FnT fn, ActionConfig cfg = {}) {
    return add<stage_out_t<FnT, CurOut>, FnT>(std::move(fn), std::move(cfg));
  }
  /// The same, with the type of the results.
  template <typename NextOut, typename FnT>
    requires ActionFn<FnT, CurOut, NextOut>
  PipelineBuilder<OrigIn, NextOut> add(FnT fn, ActionConfig cfg = {}) {
    begin(cfg.channel_cap);
    auto out = std::make_shared<detail::Link<NextOut>>();
    out->capacity = cfg.channel_cap;
    stages_.push_back(std::make_shared<detail::ActionStage<CurOut, NextOut>>(
        Action<CurOut, NextOut>(std::move(fn), std::move(cfg), tail_->get()), out));
    PipelineBuilder<OrigIn, NextOut> next;
    next.head_ = std::move(head_);
    next.tail_ = std::move(out);
    next.stages_ = std::move(stages_);
    return next;
  }

  /// Without any stage it is a mere channel.
  [[nodiscard]] StaticPipeline<OrigIn, CurOut> build() {
    begin();
    return {head_->get(), tail_->get(), std::move(stages_)};
  }

private:
  template <typename, typename>
  friend class PipelineBuilder;

  void begin(size_t cap = 256) {
    if (tail_) {
      if (!tail_->channel) tail_->capacity = cap;
      return;
    }
    if constexpr (std::is_same_v<OrigIn, CurOut>) {
      tail_ = std::make_shared<detail::Link<CurOut>>();
      tail_->capacity = cap;
      head_ = tail_;
    }
  }

  std::shared_ptr<detail::Link<OrigIn>> head_;
  std::shared_ptr<detail::Link<CurOut>> tail_;
  std::vector<std::shared_ptr<detail::AnyStage>> stages_;
};

/// The beginning of a pipeline for items of this type.
template <typename OrigIn>
PipelineBuilder<OrigIn, OrigIn> pipeline_builder() {
  return {};
}

} // namespace qbuem

/** @} */
