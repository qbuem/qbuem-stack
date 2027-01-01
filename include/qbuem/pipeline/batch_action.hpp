#pragma once

/**
 * @file qbuem/pipeline/batch_action.hpp
 * @brief A stage whose function gets several items at once: for bulk inserts and the like.
 * @ingroup qbuem_action
 *
 * A worker waits for an item, then takes more until the batch is full or `max_wait_ms` is over.
 */

#include <qbuem/pipeline/concepts.hpp>
#include <qbuem/pipeline/stage.hpp>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <functional>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

namespace qbuem {

/// Settings of a BatchAction.
struct BatchActionConfig {
  /// Items that the function gets at a time, at most.
  size_t max_batch_size = 64;
  size_t max_wait_ms = 10; ///< After the first item. 0: only take what is there.
  size_t workers = 1; ///< Batches that are worked on at the same time. More than one gives up the order of the items.
  size_t channel_cap = 1024;           ///< Input, and output if start() gets none.
  ServiceRegistry *registry = nullptr; ///< Null: global_registry().
  ItemErrorFn on_error{};              ///< The function failed; the whole batch is lost.
  std::shared_ptr<TimeSource> time{};  ///< For tests, see ManualClock. Null: the real time.
};

/// What a BatchAction shares with its workers.
template <typename In, typename Out>
struct BatchActionState : detail::StageState<In, Out> {
  /// What to do with a batch.
  std::function<Task<Result<std::vector<Out>>>(std::vector<In>, ActionEnv)> fn;
  /// The settings.
  BatchActionConfig cfg;
};

/// A stage whose function gets several items at a time.
template <typename In, typename Out>
class BatchAction : public detail::StageHandle<BatchActionState<In, Out>, In, Out> {
  using State = BatchActionState<In, Out>;
  using Handle = detail::StageHandle<State, In, Out>;

public:
  /// Its settings.
  using Config = BatchActionConfig;

  /// @param fn `ActionEnv::ctx`, and the context of all results, is that of the batch's first item.
  template <typename FnT>
    requires requires(FnT f, std::vector<In> v, ActionEnv e) {
      { f(std::move(v), e) } -> std::same_as<Task<Result<std::vector<Out>>>>;
    }
  explicit BatchAction(FnT fn, Config cfg = {}) : Handle(std::make_shared<State>()) {
    State &st = *this->state_;
    st.fn = std::move(fn);
    st.cfg = std::move(cfg);
    st.cfg.max_batch_size = std::max<size_t>(st.cfg.max_batch_size, 1);
    st.cfg.workers = std::max<size_t>(st.cfg.workers, 1);
    st.in = std::make_shared<AsyncChannel<ContextualItem<In>>>(st.cfg.channel_cap);
  }

  /// Without `out` a channel is created: get it with output(), and empty it.
  void start(Dispatcher &dispatcher, std::shared_ptr<AsyncChannel<ContextualItem<Out>>> out = nullptr) {
    const auto &st = this->state_;
    st->out = out ? std::move(out) : std::make_shared<AsyncChannel<ContextualItem<Out>>>(st->cfg.channel_cap);
    this->runs_on(dispatcher);
    st->start_workers(dispatcher, st->cfg.workers, [&st](size_t i) { return worker(st, i); });
  }

private:
  static Task<void> worker(std::shared_ptr<State> st, size_t number) {
    const BatchActionConfig &cfg = st->cfg;
    const detail::OwnStop stop(st->stop.get_token());
    while (auto item = co_await st->in->recv()) {
      if (st->stop.stop_requested()) break;
      const auto until = detail::later(cfg.time ? cfg.time->now() : std::chrono::steady_clock::now(), std::chrono::duration<uint64_t, std::milli>(cfg.max_wait_ms));
      Context ctx = std::move(item->ctx);
      std::optional<Result<std::vector<Out>>> result;
      try {
        std::vector<In> batch;
        batch.reserve(cfg.max_batch_size);
        batch.push_back(std::move(item->value));
        while (batch.size() < cfg.max_batch_size) {
          item = st->in->try_recv();
          if (!item) {
            try {
              if (cfg.time) item = co_await detail::recv_until(*st->in, *cfg.time, until);
              else item = co_await st->in->recv_until(until);
            } catch (const std::bad_alloc &) { // for the timer: go on with what there is
              item.reset();
            }
          }
          if (!item) break;
          batch.push_back(std::move(item->value));
        }
        result.emplace(co_await st->fn(
            std::move(batch), ActionEnv{.ctx = ctx,
                                        .stop = stop.token(),
                                        .worker_idx = number,
                                        .registry = cfg.registry != nullptr ? cfg.registry : &global_registry()}));
      } catch (...) {
        result.emplace(unexpected(detail::error_of(std::current_exception())));
      }
      item.reset();
      if (!*result) {
        detail::tell(cfg.on_error, result->error(), ctx);
        continue;
      }
      for (Out &o : **result) {
        if (co_await st->out->send(ContextualItem<Out>{std::move(o), ctx})) continue;
        st->in->close(); // nobody wants results any more
        break;
      }
    }
    st->leave();
  }
};

} // namespace qbuem
