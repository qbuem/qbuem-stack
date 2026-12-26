#pragma once

/**
 * @file qbuem/pipeline/action.hpp
 * @brief A pipeline stage: workers that take items from a channel, call a function and pass on the results.
 * @defgroup qbuem_action Action
 * @ingroup qbuem_pipeline
 *
 * @code
 * Action<std::string, Order> parse([](std::string s) -> Task<Result<Order>> { co_return parse_order(s); },
 *                                  {.min_workers = 4});
 * auto out = std::make_shared<AsyncChannel<ContextualItem<Order>>>(256);
 * parse.start(dispatcher, out);
 * co_await parse.push("...");
 * co_await parse.drain();
 * @endcode
 *
 * With one worker the results have the order of the items; with several they do not.
 * The dispatcher has to outlive the action.
 * @{
 */

#include <qbuem/common.hpp>
#include <qbuem/pipeline/concepts.hpp>
#include <qbuem/pipeline/observability.hpp>
#include <qbuem/pipeline/slo.hpp>
#include <qbuem/pipeline/stage.hpp>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace qbuem {

/// Independent of the types a stage works with.
struct ActionConfig {
  size_t min_workers = 1;   ///< How many start() starts, at least 1.
  size_t max_workers = 4;   ///< `ActionEnv::worker_idx` is always below this (or min_workers, if larger).
  size_t channel_cap = 256; ///< Input channel, rounded up to a power of two.
  /// Start another worker whenever the input is more than half full, up to max_workers. Those
  /// above min_workers leave when the input is empty. Gives up the order of the items.
  bool auto_scale = false;
  ServiceRegistry *registry = nullptr; ///< What `ActionEnv::registry` is. Null: global_registry().
  std::string name;                    ///< For the observer and on_violation.
  std::optional<SloConfig> slo;        ///< Checked after every 1024 items.
  std::shared_ptr<PipelineObserver> observer; ///< Called by the workers: must be thread-safe and quick.
  ItemErrorFn on_error;                ///< The function gave an error or threw; the item is lost.
};

namespace detail {

template <typename In, typename Out>
struct ActionState : StageState<In, Out> {
  StageFn<In, Out> fn;
  ActionConfig cfg;
  std::optional<ErrorBudgetTracker> slo;
  Dispatcher *dispatcher = nullptr;
  std::atomic<uint64_t> items{0};

  std::mutex mu;
  std::vector<bool> numbers; ///< Which worker numbers are in use.
  size_t running = 0;
  std::atomic<size_t> wanted{0};

  /// A number for another worker, if one is wanted.
  std::optional<size_t> join(size_t limit) {
    const std::lock_guard lock(mu);
    if (running >= limit) return std::nullopt;
    const auto free = std::ranges::find(numbers, false);
    const auto i = static_cast<size_t>(free - numbers.begin());
    if (free == numbers.end()) numbers.push_back(true);
    else *free = true;
    ++running;
    this->enter();
    return i;
  }

  /// May this worker go because there are too many?
  bool retire(size_t number, size_t limit) {
    {
      const std::lock_guard lock(mu);
      if (running <= limit) return false;
      gone(number);
    }
    this->leave();
    return true;
  }
  void end(size_t number) {
    {
      const std::lock_guard lock(mu);
      gone(number);
    }
    this->leave();
  }

private:
  void gone(size_t number) {
    numbers[number] = false;
    --running;
  }
};

template <typename In, typename Out>
Task<void> action_worker(std::shared_ptr<ActionState<In, Out>> st, size_t number);

template <typename In, typename Out>
size_t add_workers(const std::shared_ptr<ActionState<In, Out>> &st, size_t limit) {
  size_t added = 0;
  while (const auto number = st->join(limit)) {
    st->dispatcher->spawn(action_worker(st, *number));
    ++added;
  }
  return added;
}

#if defined(__GNUC__) && !defined(__clang__)
#  pragma GCC diagnostic push
#  pragma GCC diagnostic ignored "-Wsubobject-linkage" // items may be of a type that only one file knows
#endif
template <typename In, typename Out>
Task<void> action_worker(std::shared_ptr<ActionState<In, Out>> st, size_t number) {
  using Clock = std::chrono::steady_clock;
  const ActionConfig &cfg = st->cfg;
  const OwnStop stop(st->stop.get_token());
  const bool timed = cfg.observer != nullptr || st->slo.has_value();
  ServiceRegistry *registry = cfg.registry != nullptr ? cfg.registry : &global_registry();

  ActionEnv env{.ctx = {}, .stop = stop.token(), .worker_idx = number, .registry = registry};

  // One that is alone takes and hands on several items at once if they are waiting anyway. More of them would take
  // them away from each other.
  constexpr size_t kMost = std::min(kGroup<ContextualItem<In>>, kGroup<ContextualItem<Out>>);
  Group<ContextualItem<In>, kMost> waiting;
  Group<ContextualItem<Out>, kMost> results;
  GroupPace pace(cfg.auto_scale ? 1 : kMost);

  for (;;) {
    std::optional<ContextualItem<In>> item;
    if (waiting.empty()) {
      auto receiving = st->in->recv();
      item = co_await receiving;
      if (!item) break;
      if (!receiving.has_waited() && st->wanted.load(std::memory_order_relaxed) == 1) {
        if (const size_t others = pace.others(); others != 0)
          pace.begin(st->in->try_recv_each(others, [&](ContextualItem<In> &&i) { waiting.push(std::move(i)); }));
      }
    } else {
      item.emplace(waiting.pop());
    }
    if (st->stop.stop_requested()) break;
    const size_t wanted = st->wanted.load(std::memory_order_relaxed);
    if (cfg.auto_scale && st->in->size_approx() > st->in->capacity() / 2) {
      const size_t limit = std::max(wanted, cfg.max_workers);
      if (const auto another = st->join(limit)) {
        if (cfg.observer) (void)guarded([&] { cfg.observer->on_scale_event(cfg.name, st->workers.size() - 1, st->workers.size()); });
        st->dispatcher->spawn(action_worker(st, *another));
      }
    }

    const uint64_t id = timed ? st->items.fetch_add(1, std::memory_order_relaxed) : 0;
    if (cfg.observer) (void)guarded([&] { cfg.observer->on_item_start(cfg.name, id); });
    const auto began = timed ? Clock::now() : Clock::time_point{};

    env.ctx = std::move(item->ctx);
    std::optional<Result<Out>> result;
    try {
      auto step = st->fn(std::move(item->value), env);
      // What is finished does not wait for something that has to wait itself.
      if (!results.empty() && !step.start() && !co_await hand_on(*st->out, results)) st->in->close();
      result.emplace(co_await std::move(step));
    } catch (...) {
      result.emplace(unexpected(error_of(std::current_exception())));
    }

    if (timed) {
      const auto took = std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - began);
      if (cfg.observer) {
        if (*result || is_no_result(result->error())) (void)guarded([&] { cfg.observer->on_item_done(cfg.name, id, static_cast<uint64_t>(took.count())); });
        else (void)guarded([&] { cfg.observer->on_error(cfg.name, result->error()); });
      }
      if (st->slo) {
        if (*result || is_no_result(result->error())) st->slo->record_success(took);
        else st->slo->record_error();
        if (id % 1024 == 1023) (void)guarded([&] { st->slo->check_slo(); });
      }
    }
    if (!*result) {
      tell(cfg.on_error, result->error(), env.ctx);
    } else if (st->out && (!waiting.empty() || !results.empty())) {
      results.push(ContextualItem<Out>{std::move(**result), std::move(env.ctx)});
    } else if (st->out) {
      // An error means that nobody wants results any more.
      if (!co_await st->out->send(ContextualItem<Out>{std::move(**result), std::move(env.ctx)})) st->in->close();
    }

    if (!waiting.empty()) continue;
    if (!results.empty() && !co_await hand_on(*st->out, results)) st->in->close();
    pace.end();

    const size_t limit = cfg.auto_scale && st->in->size_approx() != 0 ? std::max(wanted, cfg.max_workers) : wanted;
    if (st->workers.size_approx() > limit && st->retire(number, limit)) {
      if (cfg.observer) (void)guarded([&] { cfg.observer->on_scale_event(cfg.name, st->workers.size() + 1, st->workers.size()); });
      co_return;
    }
  }
  if (!results.empty()) (void)co_await hand_on(*st->out, results); // stopped: what has been done is still handed on
  st->end(number);
}
#if defined(__GNUC__) && !defined(__clang__)
#  pragma GCC diagnostic pop
#endif

} // namespace detail

/// A stage with a channel in front of it and a number of workers that can be changed while it runs.
template <typename In, typename Out>
class Action : public detail::StageHandle<detail::ActionState<In, Out>, In, Out> {
  using State = detail::ActionState<In, Out>;
  using Handle = detail::StageHandle<State, In, Out>;

public:
  /// Its settings.
  using Config = ActionConfig;

  /**
   * @param fn `Out(In)`, `Result<Out>(In)` or, if it waits for something, `Task<Result<Out>>(In)`,
   *           with a `std::stop_token` or an `ActionEnv` as second argument if it likes. Several workers call it at the same time.
   */
  template <typename FnT>
    requires ActionFn<FnT, In, Out>
  explicit Action(FnT fn, Config cfg = {}) : Action(std::move(fn), std::move(cfg), nullptr) {}

  /// Take the items from an existing channel.
  template <typename FnT>
    requires ActionFn<FnT, In, Out>
  Action(FnT fn, Config cfg, std::shared_ptr<AsyncChannel<ContextualItem<In>>> in)
      : Handle(std::make_shared<State>()) {
    State &st = *this->state_;
    st.fn = std::move(fn);
    st.cfg = std::move(cfg);
    st.cfg.min_workers = std::max<size_t>(st.cfg.min_workers, 1);
    if (st.cfg.slo) st.slo.emplace(*st.cfg.slo, st.cfg.name);
    st.in = in ? std::move(in) : std::make_shared<AsyncChannel<ContextualItem<In>>>(st.cfg.channel_cap);
  }

  /// Start the workers. Without `out` the results are thrown away. To be called once.
  void start(Dispatcher &dispatcher, std::shared_ptr<AsyncChannel<ContextualItem<Out>>> out = nullptr) {
    this->state_->out = std::move(out);
    this->state_->dispatcher = &dispatcher;
    scale_to(this->state_->cfg.min_workers, dispatcher);
  }

  /// Have `n` workers. If there are more, a worker leaves after its current or next item.
  void scale_to(size_t n, Dispatcher & /*the one of start()*/) {
    const auto &st = this->state_;
    if (st->dispatcher == nullptr || st->in->is_closed()) return;
    n = std::max<size_t>(n, 1);
    st->wanted.store(n, std::memory_order_relaxed);
    detail::add_workers(st, n);
  }
  /// One more.
  void scale_out(Dispatcher &dispatcher) { scale_to(this->state_->wanted.load() + 1, dispatcher); }
  /// One less, but not less than min_workers.
  void scale_in() {
    const auto &st = this->state_;
    const size_t n = st->wanted.load();
    if (n > st->cfg.min_workers) st->wanted.store(n - 1);
  }

  /// Workers that run at the moment. After scale_in() one of them may still finish an item.
  [[nodiscard]] size_t worker_count() const noexcept { return this->state_->workers.size(); }
  /// Null without `Config::slo`.
  [[nodiscard]] const ErrorBudgetTracker *slo() const noexcept {
    return this->state_->slo ? &*this->state_->slo : nullptr;
  }
};

} // namespace qbuem

/** @} */
