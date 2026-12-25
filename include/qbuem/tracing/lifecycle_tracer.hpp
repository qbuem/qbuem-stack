#pragma once

/**
 * @file qbuem/tracing/lifecycle_tracer.hpp
 * @brief Spans of fixed size, sent through shared memory to another process.
 * @defgroup qbuem_lifecycle_tracer Lifecycle Tracer
 * @ingroup qbuem_tracing
 *
 * For code that must not allocate or lock to be traced: ending a span copies 128 bytes into an
 * `SHMChannel`. Turning them into something for a trace server is the work of a collector,
 * which can be another process. If it does not keep up, spans are dropped and counted.
 *
 * @code
 * // The program
 * auto tracer = LifecycleTracer::create("orders.spans", "order-service");
 * ActiveSpan order = tracer->start_lifecycle("process_order");
 * ActiveSpan check = tracer->start_span("validate", order.context());
 *
 * // The collector
 * auto spans = shm::SHMChannel<SpanRecord>::open("orders.spans");
 * while (auto record = co_await (*spans)->recv()) write_down(**record);
 * @endcode
 *
 * Spans have no attributes, and names are cut after 55 bytes. `Tracer` has neither limit.
 * @{
 */

#include <qbuem/core/cpu_hints.hpp>
#include <qbuem/common.hpp>
#include <qbuem/shm/shm_channel.hpp>
#include <qbuem/tracing/span.hpp>
#include <qbuem/tracing/trace_context.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string_view>
#include <type_traits>
#include <utility>

namespace qbuem::tracing {

/** @brief A span as it lies in shared memory. */
struct alignas(64) SpanRecord {
  /// Bytes for the name, with the NUL.
  static constexpr size_t kNameLen = 56;
  /// Bytes for the service, with the NUL.
  static constexpr size_t kServiceLen = 16;

  /// The trace it belongs to.
  TraceId trace_id;
  /// Its own id.
  SpanId span_id;
  SpanId parent_span_id; ///< All zero for the first span of a trace.
  uint64_t start_ns = 0; ///< Since 1970.
  uint64_t end_ns = 0; ///< Since 1970.
  uint8_t status = 0; ///< A `SpanStatus`.
  std::array<uint8_t, 7> reserved{}; ///< 0.
  std::array<char, kNameLen> name{};       ///< With a NUL at the end, like the next one.
  std::array<char, kServiceLen> service{}; ///< Which service it comes from.

  /// What is too long is cut off.
  void set_name(std::string_view s) noexcept { copy(name, s); }
  /// What is too long is cut off.
  void set_service(std::string_view s) noexcept { copy(service, s); }

private:
  template <size_t N>
  static void copy(std::array<char, N> &to, std::string_view s) noexcept {
    const size_t n = std::min(s.size(), N - 1);
    std::memcpy(to.data(), s.data(), n);
    std::memset(to.data() + n, 0, N - n);
  }
};
static_assert(sizeof(SpanRecord) == 128 && std::is_trivially_copyable_v<SpanRecord>);

class LifecycleTracer;

/** @brief A span that is going on. Ends, as `Ok`, when it is destroyed. */
class [[nodiscard]] ActiveSpan {
public:
  ActiveSpan(ActiveSpan &&o) noexcept : record_(o.record_), tracer_(std::exchange(o.tracer_, nullptr)), begun_(o.begun_), flags_(o.flags_) {}
  ActiveSpan(const ActiveSpan &) = delete;
  ActiveSpan &operator=(const ActiveSpan &) = delete;
  ActiveSpan &operator=(ActiveSpan &&) = delete;
  ~ActiveSpan() { end(); }

  /** @brief End the span and send it. Does nothing the second time. */
  inline void end(SpanStatus status = SpanStatus::Ok) noexcept;

  /** @brief To start children with, here or in another service. */
  [[nodiscard]] TraceContext context() const noexcept { return {record_.trace_id, record_.span_id, flags_}; }

private:
  friend class LifecycleTracer;
  ActiveSpan() = default;

  SpanRecord record_;
  LifecycleTracer *tracer_ = nullptr;
  std::chrono::steady_clock::time_point begun_;
  uint8_t flags_ = 1;
};

/** @brief Makes spans and sends them when they end. Any thread may use it. It must outlive its spans. */
class LifecycleTracer {
public:
  /**
   * @param channel  Name of the `SHMChannel<SpanRecord>`. An older one of this name is replaced.
   * @param service  Written into every span, cut after 15 bytes.
   * @param capacity Spans that can wait for the collector, rounded up to a power of two.
   */
  [[nodiscard]] static Result<std::unique_ptr<LifecycleTracer>> create(std::string_view channel, std::string_view service,
                                                                       size_t capacity = 4096) {
    auto spans = shm::SHMChannel<SpanRecord>::create(channel, capacity);
    if (!spans) return std::unexpected(spans.error());
    return std::unique_ptr<LifecycleTracer>(new LifecycleTracer(*std::move(spans), service));
  }

  LifecycleTracer(const LifecycleTracer &) = delete;
  LifecycleTracer &operator=(const LifecycleTracer &) = delete;

  /** @brief Start a new trace. @throws std::system_error if there are no random numbers. */
  ActiveSpan start_lifecycle(std::string_view name) { return start(name, TraceContext{TraceId::generate(), {}, 1}); }

  /** @brief Start a span below @p parent. It is not sent if the trace is not recorded. */
  ActiveSpan start_span(std::string_view name, const TraceContext &parent) {
    return parent.trace_id.is_valid() ? start(name, parent) : start_lifecycle(name);
  }

  /** @brief Take spans out here instead of in a collector, until @p fn returns false. */
  template <typename Fn>
  void drain(Fn &&fn) {
    while (auto record = channel_->try_recv())
      if (!fn(**record)) break;
  }

  /** @brief Spans that wait for the collector. */
  [[nodiscard]] uint64_t buffered_spans() const noexcept { return channel_->size_approx(); }
  /** @brief Spans that were started. */
  [[nodiscard]] uint64_t total_spans() const noexcept { return started_.load(std::memory_order_relaxed); }
  /** @brief Spans that were lost since there was no room for them. */
  [[nodiscard]] uint64_t dropped_spans() const noexcept { return dropped_.load(std::memory_order_relaxed); }

private:
  friend class ActiveSpan;

  LifecycleTracer(shm::SHMChannel<SpanRecord>::Ptr channel, std::string_view service) : channel_(std::move(channel)) {
    prototype_.set_service(service);
  }

  ActiveSpan start(std::string_view name, const TraceContext &parent) {
    ActiveSpan span;
    span.record_ = prototype_;
    span.record_.trace_id = parent.trace_id;
    span.record_.parent_span_id = parent.parent_span_id;
    span.record_.span_id = SpanId::generate();
    span.flags_ = parent.flags;
    started_.fetch_add(1, std::memory_order_relaxed);
    if (parent.is_sampled()) {
      span.record_.set_name(name);
      span.record_.start_ns = static_cast<uint64_t>(std::chrono::system_clock::now().time_since_epoch() / std::chrono::nanoseconds(1));
      span.begun_ = std::chrono::steady_clock::now();
      span.tracer_ = this;
    }
    return span;
  }

  SpanRecord prototype_;
  shm::SHMChannel<SpanRecord>::Ptr channel_;
  alignas(kCacheLineSize) std::atomic<uint64_t> started_{0};
  std::atomic<uint64_t> dropped_{0};
};

void ActiveSpan::end(SpanStatus status) noexcept {
  LifecycleTracer *tracer = std::exchange(tracer_, nullptr);
  if (tracer == nullptr) return;
  record_.end_ns = record_.start_ns + static_cast<uint64_t>((std::chrono::steady_clock::now() - begun_) / std::chrono::nanoseconds(1));
  record_.status = static_cast<uint8_t>(status);
  if (!tracer->channel_->try_send(record_)) tracer->dropped_.fetch_add(1, std::memory_order_relaxed);
}

} // namespace qbuem::tracing

/** @} */
