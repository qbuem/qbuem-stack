#pragma once

/**
 * @file qbuem/pipeline/dynamic_router.hpp
 * @brief Sends items to channels according to conditions, or to one after the other.
 * @defgroup qbuem_dynamic_router DynamicRouter
 * @ingroup qbuem_pipeline
 *
 * @code
 * DynamicRouter<Order> router(RoutingMode::FirstMatch);
 * router.add_route("urgent", urgent, [](const Order &o) { return o.priority > 8; });
 * router.add_route("normal", normal, [](const Order &o) { return o.priority > 0; });
 * router.set_default(rest);
 * co_await router.route(order);
 * @endcode
 *
 * Add the routes first; then route() may be called by any number of threads. The channels have
 * to outlive the router.
 * @{
 */

#include <qbuem/common.hpp>
#include <qbuem/core/task.hpp>
#include <qbuem/pipeline/async_channel.hpp>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace qbuem {

enum class RoutingMode : uint8_t {
  FirstMatch,  ///< To the first route whose condition holds.
  AllMatch,    ///< A copy to every route whose condition holds.
  LoadBalance, ///< To one route after the other. Conditions are not looked at.
};

template <typename T>
class DynamicRouter {
public:
  explicit DynamicRouter(RoutingMode mode = RoutingMode::AllMatch) noexcept : mode_(mode) {}
  DynamicRouter(const DynamicRouter &) = delete;
  DynamicRouter &operator=(const DynamicRouter &) = delete;

  /**
   * @param predicate Null: always true.
   * @param blocking Wait while the channel is full. Otherwise the item is dropped and counted.
   */
  void add_route(std::string name, AsyncChannel<T> &channel, std::function<bool(const T &)> predicate = nullptr,
                 bool blocking = true) {
    routes_.emplace_back(std::move(name), std::move(predicate), &channel, blocking);
  }

  /// For items that no route's condition holds for.
  void set_default(AsyncChannel<T> &channel, bool blocking = false) {
    default_.emplace_back("", nullptr, &channel, blocking);
    while (default_.size() > 1) default_.pop_front();
  }

  /// @returns How many channels took the item.
  [[nodiscard]] Task<size_t> route(T item, std::stop_token stop = {}) {
    if (stop.stop_requested()) co_return 0;
    Route *to = nullptr;
    size_t sent = 0;
    if (mode_ == RoutingMode::LoadBalance) {
      if (!routes_.empty()) to = &routes_[next_.fetch_add(1, std::memory_order_relaxed) % routes_.size()];
    } else {
      for (Route &r : routes_) {
        if (!r.matches(item)) continue;
        if (to != nullptr) sent += co_await send(*to, item) ? 1 : 0;
        to = &r;
        if (mode_ == RoutingMode::FirstMatch) break;
        if (stop.stop_requested()) co_return sent;
      }
    }
    if (to == nullptr && !default_.empty()) to = &default_.front();
    if (to != nullptr) sent += co_await send(*to, std::move(item)) ? 1 : 0; // the last one needs no copy
    co_return sent;
  }

  /// For every item the routes whose condition holds: bit `i` for the route added as number `i`, up to 64.
  [[nodiscard]] std::vector<uint64_t> evaluate_batch(std::span<const T> batch) const {
    std::vector<uint64_t> masks(batch.size());
    const size_t n = std::min<size_t>(routes_.size(), 64);
    for (size_t i = 0; i < batch.size(); ++i)
      for (size_t r = 0; r < n; ++r) masks[i] |= uint64_t{routes_[r].matches(batch[i])} << r;
    return masks;
  }

  /// How many items the route has {taken, dropped}.
  [[nodiscard]] std::pair<uint64_t, uint64_t> stats(std::string_view name) const noexcept {
    for (const Route &r : routes_)
      if (r.name == name) return {r.routed.load(std::memory_order_relaxed), r.dropped.load(std::memory_order_relaxed)};
    return {0, 0};
  }

  [[nodiscard]] size_t route_count() const noexcept { return routes_.size(); }

private:
  struct Route {
    std::string name;
    std::function<bool(const T &)> when;
    AsyncChannel<T> *channel;
    bool blocking;
    alignas(64) std::atomic<uint64_t> routed{0};
    std::atomic<uint64_t> dropped{0};

    Route(std::string n, std::function<bool(const T &)> w, AsyncChannel<T> *c, bool b)
        : name(std::move(n)), when(std::move(w)), channel(c), blocking(b) {}
    [[nodiscard]] bool matches(const T &item) const { return !when || when(item); }
  };

  /// Awaits whether the channel took it, and counts.
  struct Send {
    Route &route;
    decltype(std::declval<AsyncChannel<T> &>().send(std::declval<T>())) inner;
    bool ok = false;
    bool await_ready() {
      if (route.blocking) return inner.await_ready();
      ok = inner.attempt_once();
      return true;
    }
    bool await_suspend(std::coroutine_handle<> h) { return inner.await_suspend(h); }
    bool await_resume() {
      if (route.blocking) ok = inner.await_resume().has_value();
      (ok ? route.routed : route.dropped).fetch_add(1, std::memory_order_relaxed);
      return ok;
    }
  };
  static Send send(Route &r, T item) { return {r, r.channel->send(std::move(item))}; }

  RoutingMode mode_;
  std::deque<Route> routes_;
  std::deque<Route> default_;
  std::atomic<size_t> next_{0};
};

} // namespace qbuem

/** @} */
