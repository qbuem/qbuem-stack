#pragma once

/**
 * @file qbuem/tracing/sampler.hpp
 * @brief Which traces to record.
 * @defgroup qbuem_sampler Sampler
 * @ingroup qbuem_tracing
 *
 * @code
 * // One in ten of the traces that begin here; those of others as they decided.
 * PipelineTracer::global().set_sampler(
 *     std::make_shared<ParentBasedSampler>(std::make_shared<ProbabilitySampler>(0.1)));
 * @endcode
 * @{
 */

#include <qbuem/tracing/trace_context.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <string_view>
#include <utility>

namespace qbuem::tracing {

/// What a sampler says.
enum class SamplingDecision {
  DROP,             ///< Do not record the span.
  RECORD_AND_SAMPLE ///< Record it.
};

/** @brief What a sampler can look at. */
struct SamplingContext {
  /// The pipeline.
  std::string_view pipeline_name;
  /// The stage.
  std::string_view action_name;
  /// The span.
  std::string_view span_name;
  const TraceContext *parent = nullptr; ///< nullptr for the first span of a trace.
  TraceId trace_id = {};                ///< The trace the span belongs to.
};

/** @brief Decides about spans. Called by any thread at any time. */
class Sampler {
public:
  virtual ~Sampler() = default;
  /// Should this span be recorded?
  [[nodiscard]] virtual SamplingDecision should_sample(const SamplingContext &ctx) noexcept = 0;
  /// Its name, for people.
  [[nodiscard]] virtual std::string_view description() const noexcept = 0;

protected:
  /// From a bool.
  static SamplingDecision decision(bool record) noexcept {
    return record ? SamplingDecision::RECORD_AND_SAMPLE : SamplingDecision::DROP;
  }
};

/** @brief Records everything. */
class AlwaysSampler final : public Sampler {
public:
  /// Always.
  [[nodiscard]] SamplingDecision should_sample(const SamplingContext &) noexcept override { return decision(true); }
  /// Its name.
  [[nodiscard]] std::string_view description() const noexcept override { return "AlwaysSampler"; }
};

/** @brief Records nothing. */
class NeverSampler final : public Sampler {
public:
  /// Never.
  [[nodiscard]] SamplingDecision should_sample(const SamplingContext &) noexcept override { return decision(false); }
  /// Its name.
  [[nodiscard]] std::string_view description() const noexcept override { return "NeverSampler"; }
};

/**
 * @brief Records a share of all traces.
 *
 * Decides by the trace id, so all spans of a trace, and all services with the same share, come
 * to the same decision. Somebody who chooses the trace id also chooses the decision.
 */
class ProbabilitySampler final : public Sampler {
public:
  /** @param rate From 0 for none to 1 for all. */
  explicit ProbabilitySampler(double rate) noexcept
      : rate_(rate > 0 ? std::min(rate, 1.0) : 0.0), // NaN is 0
        limit_(static_cast<uint64_t>(rate_ * 0x1p63)) {}

  /// By the trace id, or at random without one.
  [[nodiscard]] SamplingDecision should_sample(const SamplingContext &ctx) noexcept override {
    uint64_t v = 0;
    if (ctx.trace_id.is_valid()) {
      for (size_t i = 8; i < 16; ++i) v = v << 8 | ctx.trace_id.bytes[i];
    } else {
      try {
        v = crypto::pooled_random_u64();
      } catch (...) {
        return decision(false);
      }
    }
    return decision((v >> 1) < limit_);
  }
  /// Its name.
  [[nodiscard]] std::string_view description() const noexcept override { return "ProbabilitySampler"; }
  /// The share, 0 to 1.
  [[nodiscard]] double rate() const noexcept { return rate_; }

private:
  double rate_;
  uint64_t limit_;
};

/** @brief Records so many per second at most. After a pause that many at once, and at least one. */
class RateLimitingSampler final : public Sampler {
public:
  /** @param max_per_second May be below 1: 0.1 is one in ten seconds. 0 records nothing. */
  explicit RateLimitingSampler(double max_per_second) noexcept
      : each_(max_per_second > 0 ? static_cast<int64_t>(std::clamp(1e9 / max_per_second, 1.0, 1e18)) : 0),
        ahead_(max_per_second > 1 ? 1'000'000'000 - each_ : 0) {}

  /// If there have not been too many.
  [[nodiscard]] SamplingDecision should_sample(const SamplingContext &) noexcept override {
    if (each_ == 0) return decision(false);
    // `next_` is the time up to which recordings are used up. It may be ahead by the burst.
    const int64_t now = std::chrono::steady_clock::now().time_since_epoch() / std::chrono::nanoseconds(1);
    int64_t next = next_.load(std::memory_order_relaxed);
    for (;;) {
      if (next > now + ahead_) return decision(false);
      if (next_.compare_exchange_weak(next, std::max(next, now) + each_, std::memory_order_relaxed)) return decision(true);
    }
  }
  /// Its name.
  [[nodiscard]] std::string_view description() const noexcept override { return "RateLimitingSampler"; }

private:
  int64_t each_;
  int64_t ahead_;
  std::atomic<int64_t> next_{0};
};

/**
 * @brief Does as the parent did, and asks another sampler where there is none.
 *
 * This keeps traces complete. If requests come from strangers, they decide what is recorded.
 */
class ParentBasedSampler final : public Sampler {
public:
  /** @param root For the first span of a trace. nullptr records all of them. */
  explicit ParentBasedSampler(std::shared_ptr<Sampler> root = nullptr)
      : root_(root != nullptr ? std::move(root) : std::make_shared<AlwaysSampler>()) {}

  /// As the parent, or the other sampler without one.
  [[nodiscard]] SamplingDecision should_sample(const SamplingContext &ctx) noexcept override {
    return ctx.parent == nullptr ? root_->should_sample(ctx) : decision(ctx.parent->is_sampled());
  }
  /// Its name.
  [[nodiscard]] std::string_view description() const noexcept override { return "ParentBasedSampler"; }

private:
  std::shared_ptr<Sampler> root_;
};

} // namespace qbuem::tracing

/** @} */
