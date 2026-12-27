#pragma once

/**
 * @file qbuem/pipeline/slo.hpp
 * @brief Is a stage as fast and as reliable as it should be? Service level objectives.
 * @defgroup qbuem_slo SLO Tracking
 * @ingroup qbuem_pipeline
 *
 * Give a SloConfig to an Action, or record the results of anything else in an ErrorBudgetTracker.
 * All functions can be called by any thread.
 * @{
 */

#include <qbuem/core/striped.hpp>
#include <qbuem/common.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <utility>

namespace qbuem {

using std::chrono::microseconds;

/// What an action promises.
struct SloConfig {
  /// 99 of 100 items are at most as slow as this.
  microseconds p99_target{10'000};
  /// 999 of 1000 items are at most as slow as this.
  microseconds p999_target{50'000};
  double error_budget{0.001}; ///< Share of errors that is acceptable, 0 to 1.
  /// Called by check_slo() if a target is missed.
  std::function<void(std::string_view action_name)> on_violation{};
};

/// Percentiles of the last 1024 latencies, and counts of all since the last reset().
class LatencyHistogram {
public:
  /// Latencies that it remembers.
  static constexpr size_t kWindow = 1024;

  /// One more. From any thread.
  void record(microseconds latency) noexcept {
    const auto us = static_cast<uint64_t>(std::max<microseconds::rep>(latency.count(), 0));
    const uint64_t i = next_.fetch_add(1, std::memory_order_relaxed);
    samples_[place(i)].store(static_cast<uint32_t>(std::min<uint64_t>(us, UINT32_MAX)), std::memory_order_relaxed);
    buckets_.add(us < 1'000 ? 0 : us < 10'000 ? 1 : us < 100'000 ? 2 : 3);
  }

  /// The latency that 99 of 100 do not exceed. 0 if there is none.
  [[nodiscard]] microseconds p99() const { return percentile(990); }
  /// With so few samples this is the second highest.
  [[nodiscard]] microseconds p999() const { return percentile(999); }

  /// Below 1 ms, 10 ms, 100 ms, and above.
  [[nodiscard]] std::array<uint64_t, 4> bucket_counts() const noexcept {
    std::array<uint64_t, 4> out{};
    for (size_t i = 0; i < out.size(); ++i) out[i] = buckets_.sum(i);
    return out;
  }

  /// From 0 again. Not while others record.
  void reset() noexcept {
    next_.store(0, std::memory_order_relaxed);
    results_.store(0, std::memory_order_relaxed);
    buckets_.reset();
  }

private:
  /// Threads that record at the same time get places that are not next to each other.
  static size_t place(uint64_t i) noexcept { return static_cast<size_t>(i * 61 % kWindow); }
  [[nodiscard]] microseconds percentile(size_t per_mille) const {
    const auto n = static_cast<size_t>(std::min<uint64_t>(next_.load(std::memory_order_relaxed), kWindow));
    if (n == 0) return microseconds{0};
    std::array<uint32_t, kWindow> copy; // NOLINT(cppcoreguidelines-pro-type-member-init)
    for (size_t i = 0; i < n; ++i) copy[i] = samples_[place(i)].load(std::memory_order_relaxed);
    const size_t rank = (n * per_mille + 999) / 1000 - 1;
    const auto at = copy.begin() + static_cast<std::ptrdiff_t>(rank);
    std::nth_element(copy.begin(), at, copy.begin() + static_cast<std::ptrdiff_t>(n));
    return microseconds{*at};
  }

  friend class ErrorBudgetTracker;
  alignas(kCacheLineSize) std::atomic<uint64_t> next_{0};
  std::atomic<uint64_t> results_{0}; ///< With the errors, for ErrorBudgetTracker: whoever has one of the two has both.
  detail::StripedCounters<4> buckets_;
  std::array<std::atomic<uint32_t>, kWindow> samples_{};
};

/// Compares latencies and errors with what an SloConfig promises. From any thread.
class ErrorBudgetTracker {
public:
  /// Results that error_rate() looks at.
  static constexpr size_t kRollingWindow = 1024;

  /// @param action_name For `SloConfig::on_violation`.
  ErrorBudgetTracker(SloConfig cfg, std::string_view action_name) : cfg_(std::move(cfg)), action_name_(action_name) {}

  /// One has worked.
  void record_success(microseconds latency) noexcept {
    record(false);
    histogram_.record(latency);
  }
  /// One has failed.
  void record_error() noexcept {
    errors_.fetch_add(1, std::memory_order_relaxed);
    record(true);
  }

  /// Compare with the targets and call `on_violation` if one is missed. Takes some microseconds.
  void check_slo() const {
    if (cfg_.on_violation && (histogram_.p99() > cfg_.p99_target || histogram_.p999() > cfg_.p999_target || budget_exhausted()))
      cfg_.on_violation(action_name_);
  }

  /// Are there more errors than `SloConfig::error_budget` allows?
  [[nodiscard]] bool budget_exhausted() const noexcept { return error_rate() > cfg_.error_budget; }

  /// Of the last 1024 results.
  [[nodiscard]] double error_rate() const noexcept {
    const uint64_t n = std::min<uint64_t>(total_count(), kRollingWindow);
    const int64_t errors = std::max<int64_t>(recent_errors_.load(std::memory_order_relaxed), 0);
    return n == 0 ? 0.0 : static_cast<double>(errors) / static_cast<double>(n);
  }

  /// Of those that have worked.
  [[nodiscard]] const LatencyHistogram &histogram() const noexcept { return histogram_; }
  /// Since the last reset().
  [[nodiscard]] uint64_t total_count() const noexcept { return histogram_.results_.load(std::memory_order_relaxed); }
  /// Since the last reset().
  [[nodiscard]] uint64_t error_count() const noexcept { return errors_.load(std::memory_order_relaxed); }

  /// While nothing is being recorded.
  void reset() noexcept {
    errors_.store(0, std::memory_order_relaxed);
    recent_errors_.store(0, std::memory_order_relaxed);
    for (auto &w : recent_) w.store(0, std::memory_order_relaxed);
    histogram_.reset();
  }

private:
  void record(bool error) noexcept {
    const uint64_t i = histogram_.results_.fetch_add(1, std::memory_order_relaxed) % kRollingWindow;
    auto &word = recent_[i / 64];
    const uint64_t bit = uint64_t{1} << (i % 64);
    if (error) {
      if ((word.fetch_or(bit, std::memory_order_relaxed) & bit) == 0) recent_errors_.fetch_add(1, std::memory_order_relaxed);
    } else if ((word.load(std::memory_order_relaxed) & bit) != 0) {
      if ((word.fetch_and(~bit, std::memory_order_relaxed) & bit) != 0) recent_errors_.fetch_sub(1, std::memory_order_relaxed);
    }
  }

  SloConfig cfg_;
  std::string action_name_;
  LatencyHistogram histogram_;
  alignas(kCacheLineSize) std::atomic<uint64_t> errors_{0}; // changes only if there is one: all threads can keep it
  std::atomic<int64_t> recent_errors_{0};
  std::array<std::atomic<uint64_t>, kRollingWindow / 64> recent_{}; ///< One bit per result: was it an error?
};

} // namespace qbuem

/** @} */
