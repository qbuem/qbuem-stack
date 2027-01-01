#pragma once

/**
 * @file qbuem/pipeline/dynamic_pipeline.hpp
 * @brief A pipeline whose stages can be added, removed, replaced and switched off while it runs.
 * @defgroup qbuem_dynamic_pipeline DynamicPipeline
 * @ingroup qbuem_pipeline
 *
 * All stages take and give the same type and are known by a name. No item gets lost when the
 * stages change: a removed stage finishes what it has received. Newer items may overtake those.
 *
 * @code
 * DynamicPipeline<Order> p;
 * p.add_stage("validate", validate);
 * p.add_stage("price", price);
 * p.start(dispatcher);
 * p.hot_swap("price", better_price);
 * p.remove_stage("validate");
 * @endcode
 * @{
 */

#include <qbuem/pipeline/action.hpp>
#include <qbuem/channel/async_channel.hpp>
#include <qbuem/pipeline/concepts.hpp>
#include <qbuem/pipeline/context.hpp>
#include <qbuem/pipeline/stage.hpp>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace qbuem {

/// Settings of a DynamicPipeline.
struct DynamicPipelineConfig {
  size_t default_channel_cap = 256;    ///< Per stage, unless add_stage() says otherwise; and the output.
  size_t default_workers = 2;          ///< Per stage. More than one gives up the order of the items.
  ServiceRegistry *registry = nullptr; ///< Null: global_registry().
  ItemErrorFn on_error{};              ///< A stage failed; the item is lost.
};

/// Stages for one type of item that can be added, removed and exchanged while items pass. From any thread.
template <typename T>
class DynamicPipeline {
  using Channel = AsyncChannel<ContextualItem<T>>;

public:
  /// Its settings.
  using Config = DynamicPipelineConfig;
  /// What a stage does.
  using StageFn = qbuem::StageFn<T, T>;

  /// Without stages.
  explicit DynamicPipeline(Config cfg = {}) : shared_(std::make_shared<Shared>(std::move(cfg))) {}
  DynamicPipeline(const DynamicPipeline &) = delete;
  DynamicPipeline &operator=(const DynamicPipeline &) = delete;
  DynamicPipeline(DynamicPipeline &&) noexcept = default;
  DynamicPipeline &operator=(DynamicPipeline &&o) noexcept {
    if (this != &o) {
      stop();
      shared_ = std::move(o.shared_);
    }
    return *this;
  }
  /// Stops it. Call drain() before if what it has received shall be finished.
  ~DynamicPipeline() { stop(); }

  /// Add a stage at the end, also while it is running. 0 means the default of the configuration.
  template <typename FnT>
    requires ActionFn<FnT, T, T>
  void add_stage(std::string name, FnT fn, size_t workers = 0, size_t chan_cap = 0) {
    const Config &cfg = shared_->cfg;
    auto stage = std::make_shared<Stage>();
    stage->name = std::move(name);
    stage->workers = std::max<size_t>(workers != 0 ? workers : cfg.default_workers, 1);
    stage->in = std::make_shared<Channel>(chan_cap != 0 ? chan_cap : cfg.default_channel_cap);
    auto full = std::make_shared<const StageFn>(std::move(fn));
    auto to_stage = std::make_shared<Sender>(stage->in);

    const std::lock_guard lock(shared_->mu);
    if (!shared_->to_output) return; // drain() or stop() has been called
    shared_->stages.reserve(shared_->stages.size() + 1);
    stage->change([&](Plan &p) { p = {std::move(full), shared_->to_output}; });
    if (shared_->dispatcher != nullptr) launch(shared_, stage); // may throw, and then nothing has changed
    if (shared_->stages.empty()) shared_->first = std::move(to_stage);
    else shared_->stages.back()->change([&](Plan &p) { p.next = std::move(to_stage); });
    shared_->stages.push_back(std::move(stage));
  }

  /// False if there is none with that name.
  bool remove_stage(std::string_view name) {
    std::shared_ptr<Sender> to_stage; // let go of after the lock
    const std::lock_guard lock(shared_->mu);
    auto &stages = shared_->stages;
    const auto it = find(name);
    if (it == stages.end()) return false;
    shared_->removed.reserve(shared_->removed.size() + 1);
    // The stage before sends to the one after. When nobody is left who could send to the removed
    // one its input is closed; its workers finish what is there and end.
    const auto next = (*it)->plan().next;
    if (it != stages.begin()) (*std::prev(it))->change([&](Plan &p) { to_stage = std::exchange(p.next, next); });
    else to_stage = std::exchange(shared_->first, stages.size() > 1 ? next : nullptr);
    // So do the stages removed earlier that have not finished: otherwise they would have to wait
    // for each other, one after the other, and with many changes there would be more and more.
    std::erase_if(shared_->removed, [&](const std::weak_ptr<Stage> &w) {
      const auto old = w.lock();
      if (!old) return true;
      if (old->plan().next == to_stage) old->change([&](Plan &p) { p.next = next; });
      return false;
    });
    shared_->removed.push_back(*it);
    stages.erase(it);
    return true;
  }

  /// Give a stage another function. Items that are being processed finish with the old one.
  template <typename FnT>
    requires ActionFn<FnT, T, T>
  bool hot_swap(std::string_view name, FnT new_fn) {
    auto fn = std::make_shared<const StageFn>(std::move(new_fn));
    return change(name, [&](Plan &p) { p.fn = std::move(fn); });
  }

  /// A stage that is not enabled passes on its items unchanged.
  bool set_enabled(std::string_view name, bool enabled) {
    return change(name, [&](Plan &p) { p.enabled = enabled; });
  }

  /// Waits while the first stage's input is full. An error if there is no stage or it has ended.
  StageStep<void> push(T item, Context ctx = {}) {
    auto first = shared_->entrance();
    if (!first) return Result<void>(unexpected(std::make_error_code(std::errc::broken_pipe)));
    ContextualItem<T> it{std::move(item), std::move(ctx)};
    if (first->channel->send_batch({&it, 1}) == 1) return Result<void>{};
    return push(std::move(first), std::move(it));
  }
  /// False if the first stage's input is full or closed, or there is no stage.
  bool try_push(T item, Context ctx = {}) {
    const auto first = shared_->entrance();
    return first && first->channel->try_send(ContextualItem<T>{std::move(item), std::move(ctx)});
  }

  /// Start all stages; those that are added later start at once. Only the first call does something.
  void start(Dispatcher &dispatcher) {
    try {
      const std::lock_guard lock(shared_->mu);
      if (shared_->dispatcher != nullptr) return;
      dispatcher.stop_at_end(shared_, [](void *shared) { stop(*static_cast<Shared *>(shared)); });
      shared_->dispatcher = &dispatcher;
      for (auto &s : shared_->stages) launch(shared_, s);
    } catch (...) { // a stage has no worker
      stop();
      throw;
    }
  }

  /**
   * @brief No more input. Waits until everything received has gone through all stages.
   *
   * Somebody has to empty output() meanwhile, if there is more than fits.
   */
  Task<void> drain() { return drain(shared_); }

  /// No more input, and what has not been started is thrown away. Does not wait.
  void stop() noexcept {
    if (shared_) stop(*shared_);
  }

  /// The results: the same channel whatever happens to the stages. Null before the first is added.
  [[nodiscard]] std::shared_ptr<Channel> output() const {
    const std::lock_guard lock(shared_->mu);
    return shared_->stages.empty() && shared_->to_output ? nullptr : shared_->output;
  }

  /// In their order.
  [[nodiscard]] std::vector<std::string> stage_names() const {
    const std::lock_guard lock(shared_->mu);
    std::vector<std::string> names;
    names.reserve(shared_->stages.size());
    for (const auto &s : shared_->stages) names.push_back(s->name);
    return names;
  }
  /// How many there are.
  [[nodiscard]] size_t stage_count() const {
    const std::lock_guard lock(shared_->mu);
    return shared_->stages.size();
  }

private:
  /// The right to send to a channel. It is closed when the last one who has it lets go.
  class Sender {
  public:
    explicit Sender(std::shared_ptr<Channel> c) : channel(std::move(c)) {}
    Sender(const Sender &) = delete;
    Sender &operator=(const Sender &) = delete;
    ~Sender() { channel->close(); }
    const std::shared_ptr<Channel> channel;
  };

  /// What a stage does with an item. Can change any time.
  struct Plan {
    std::shared_ptr<const StageFn> fn;
    std::shared_ptr<Sender> next;
    bool enabled = true;
  };

  struct Stage {
    std::string name;
    size_t workers = 1;
    std::shared_ptr<Channel> in;
    std::atomic<size_t> running{0};
    std::atomic<uint64_t> version{0}; ///< Changes with the plan.

    [[nodiscard]] Plan plan() const {
      const std::lock_guard lock(mu_);
      return plan_;
    }
    template <typename F>
    void change(F &&f) {
      Plan old; // let go of after the lock
      const std::lock_guard lock(mu_);
      old = plan_;
      f(plan_);
      version.fetch_add(1, std::memory_order_release);
    }

  private:
    mutable std::mutex mu_;
    Plan plan_;
  };

  struct Shared {
    explicit Shared(Config c)
        : cfg(std::move(c)), output(std::make_shared<Channel>(cfg.default_channel_cap)),
          to_output(std::make_shared<Sender>(output)) {}
    std::shared_ptr<Sender> entrance() const {
      const std::lock_guard lock(mu);
      return first;
    }

    const Config cfg;
    std::stop_source stop;
    detail::WorkerCount workers; ///< Of all stages, removed ones included.
    const std::shared_ptr<Channel> output;

    mutable std::mutex mu;
    std::vector<std::shared_ptr<Stage>> stages;
    std::vector<std::weak_ptr<Stage>> removed; ///< Those that may still be finishing something.
    std::shared_ptr<Sender> first;
    std::shared_ptr<Sender> to_output;
    Dispatcher *dispatcher = nullptr;
  };

  static void stop(Shared &sh) noexcept {
    sh.stop.request_stop();
    std::shared_ptr<Sender> first; // let go of after the lock
    std::shared_ptr<Sender> to_output;
    {
      const std::lock_guard lock(sh.mu);
      first.swap(sh.first);
      to_output.swap(sh.to_output);
    }
    // Not with the lock, which whoever is woken may want. From the end, so that none is left out if one is removed meanwhile.
    size_t count = 0;
    {
      const std::lock_guard lock(sh.mu);
      count = sh.stages.size();
    }
    for (size_t i = count; i-- > 0;) {
      std::shared_ptr<Stage> s;
      {
        const std::lock_guard lock(sh.mu);
        if (i < sh.stages.size()) s = sh.stages[i];
      }
      if (s) s->in->close();
    }
    sh.output->close();
  }

  auto find(std::string_view name) const {
    return std::ranges::find_if(shared_->stages, [&](const auto &s) { return s->name == name; });
  }

  template <typename F>
  bool change(std::string_view name, F &&f) {
    const std::lock_guard lock(shared_->mu);
    const auto it = find(name);
    if (it == shared_->stages.end()) return false;
    (*it)->change(std::forward<F>(f));
    return true;
  }

  static Task<Result<void>> push(std::shared_ptr<Sender> to, ContextualItem<T> item) {
    co_return co_await to->channel->send(std::move(item));
  }

  /// With the lock held. Throws if not even one worker can be started; with fewer than wanted the stage works, but slower.
  static void launch(const std::shared_ptr<Shared> &sh, const std::shared_ptr<Stage> &stage) {
    stage->running.store(stage->workers, std::memory_order_relaxed);
    sh->workers.enter(stage->workers);
    size_t i = 0;
    try {
      for (; i < stage->workers; ++i) sh->dispatcher->spawn(worker(sh, stage, i));
    } catch (...) {
      const bool none = i == 0;
      for (; i < stage->workers; ++i) worker_gone(*sh, *stage);
      if (none) throw;
    }
  }
  static void worker_gone(Shared &sh, Stage &stage) {
    if (stage.running.fetch_sub(1, std::memory_order_acq_rel) == 1) stage.change([](Plan &p) { p.next.reset(); });
    sh.workers.leave();
  }

  static Task<void> worker(std::shared_ptr<Shared> sh, std::shared_ptr<Stage> stage, size_t number) {
    const Config &cfg = sh->cfg;
    const detail::OwnStop stop(sh->stop.get_token());
    ServiceRegistry *registry = cfg.registry != nullptr ? cfg.registry : &global_registry();
    ActionEnv env{.ctx = {}, .stop = stop.token(), .worker_idx = number, .registry = registry};
    Plan plan;
    uint64_t version = 0;
    for (;;) {
      auto item = stage->in->receiver_goes_on_too_long() ? std::nullopt : stage->in->try_recv(); // recv() lets the others go first
      if (!item) {
        plan = {}; // whoever removes the next stage waits for this one to let go
        item = co_await stage->in->recv();
        if (!item) break;
      }
      if (sh->stop.stop_requested()) break;
      if (!plan.fn || stage->version.load(std::memory_order_acquire) != version) {
        version = stage->version.load(std::memory_order_acquire);
        plan = stage->plan();
      }
      if (!plan.enabled) {
        (void)co_await plan.next->channel->send(std::move(*item));
        continue;
      }
      env.ctx = std::move(item->ctx);
      std::optional<Result<T>> result;
      try {
        result.emplace(co_await (*plan.fn)(std::move(item->value), env));
      } catch (...) {
        result.emplace(unexpected(detail::error_of(std::current_exception())));
      }
      if (*result) (void)co_await plan.next->channel->send(ContextualItem<T>{std::move(**result), std::move(env.ctx)});
      else detail::tell(cfg.on_error, result->error(), env.ctx);
    }
    plan = {};
    worker_gone(*sh, *stage);
  }

  static Task<void> drain(std::shared_ptr<Shared> sh) {
    bool started = false;
    {
      std::shared_ptr<Sender> first; // let go of after the lock
      std::shared_ptr<Sender> to_output;
      const std::lock_guard lock(sh->mu);
      first.swap(sh->first);
      to_output.swap(sh->to_output);
      started = sh->dispatcher != nullptr;
    }
    if (!started) sh->output->close();
    co_await sh->workers.idle();
  }

  std::shared_ptr<Shared> shared_;
};

/// A stage function that gives a copy of every item to `action` and passes the item on.
template <typename In, typename Out>
  requires std::same_as<In, Out>
auto make_dynamic_action(std::shared_ptr<Action<In, Out>> action) -> StageFn<In, In> {
  return [action = std::move(action)](In value, const ActionEnv &env) -> StageStep<In> {
    if (action->try_push(value, env.ctx)) return Result<In>(std::move(value));
    return [](std::shared_ptr<Action<In, Out>> to, In v, Context ctx) -> Task<Result<In>> {
      if (auto r = co_await to->push(v, std::move(ctx)); !r) co_return unexpected(r.error());
      co_return v;
    }(action, std::move(value), env.ctx);
  };
}

} // namespace qbuem

/** @} */
