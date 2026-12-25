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

#include <qbuem/core/cpu_hints.hpp>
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

/// Where an item goes.
enum class RoutingMode : uint8_t {
  FirstMatch,  ///< To the first route whose condition holds.
  AllMatch,    ///< A copy to every route whose condition holds.
  LoadBalance, ///< To one route after the other. Conditions are not looked at.
};

/// Passes items to channels, by conditions.
template <typename T>
class DynamicRouter {
public:
  /// Without routes.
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

  /// @returns How many channels took the item. No coroutine if none of them is full.
  [[nodiscard]] Step<size_t> route(T item, const std::stop_token &stop = {}) {
    if (stop.stop_requested()) return size_t{0};
    Way way{.item = std::move(item)};
    if (mode_ == RoutingMode::LoadBalance) {
      way.at = routes_.size();
      if (!routes_.empty()) way.to = &routes_[next_.fetch_add(1, std::memory_order_relaxed) % routes_.size()];
    }
    if (go(way, stop)) return way.sent;
    return wait(std::move(way), stop);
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

  /// How many there are.
  [[nodiscard]] size_t route_count() const noexcept { return routes_.size(); }

private:
  struct Route {
    std::string name;
    std::function<bool(const T &)> when;
    AsyncChannel<T> *channel;
    bool blocking;
    alignas(kCacheLineSize) std::atomic<uint64_t> routed{0};
    std::atomic<uint64_t> dropped{0};

    Route(std::string n, std::function<bool(const T &)> w, AsyncChannel<T> *c, bool b)
        : name(std::move(n)), when(std::move(w)), channel(c), blocking(b) {}
    [[nodiscard]] bool matches(const T &item) const { return !when || when(item); }
  };

  /// How far an item has come.
  struct Way {
    T item;
    size_t at = 0;         ///< The next route to look at.
    Route *to = nullptr;   ///< Gets it, but has not got it yet.
    Route *next = nullptr; ///< The one after that; if there is none, `to` needs no copy.
    size_t sent = 0;
  };

  /// False if somebody has to wait for `to`.
  bool go(Way &w, const std::stop_token &stop) {
    for (; w.at < routes_.size() || w.next != nullptr;) {
      if (w.next == nullptr) {
        Route &r = routes_[w.at++];
        if (!r.matches(w.item)) continue;
        w.next = &r;
      }
      if (w.to != nullptr) {
        T copy = w.item;
        if (!put(w, copy)) return false;
      }
      w.to = std::exchange(w.next, nullptr);
      if (mode_ == RoutingMode::FirstMatch) w.at = routes_.size();
      else if (stop.stop_requested()) return true;
    }
    if (w.to == nullptr && !default_.empty()) w.to = &default_.front();
    return w.to == nullptr || put(w, w.item);
  }
  /// Without waiting. False, and nothing has happened, if one has to.
  static bool put(Way &w, T &item) {
    Route &r = *w.to;
    const bool ok = r.channel->send_batch({&item, 1}) == 1;
    if (!ok && r.blocking && !r.channel->is_closed()) return false;
    count(w, ok);
    return true;
  }
  static void count(Way &w, bool ok) noexcept {
    (ok ? w.to->routed : w.to->dropped).fetch_add(1, std::memory_order_relaxed);
    w.sent += ok ? 1 : 0;
    w.to = nullptr;
  }
  Task<size_t> wait(Way w, std::stop_token stop) {
    do {
      const bool last = w.next == nullptr;
      const auto r = co_await w.to->channel->send(last ? std::move(w.item) : T(w.item));
      count(w, r.has_value());
      if (last) break;
    } while (!go(w, stop));
    co_return w.sent;
  }

  RoutingMode mode_;
  std::deque<Route> routes_;
  std::deque<Route> default_;
  std::atomic<size_t> next_{0};
};

} // namespace qbuem

/** @} */
