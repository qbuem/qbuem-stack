#pragma once

/**
 * @file qbuem/tracing/exporter.hpp
 * @brief Tracers, which make spans, and exporters, which get them when they end.
 * @defgroup qbuem_tracing_exporter Exporter
 * @ingroup qbuem_tracing
 *
 * @code
 * auto &tracer = PipelineTracer::global();
 * tracer.set_exporter(std::make_shared<LoggingSpanExporter>());
 * {
 *   Span outer = tracer.start_span("order", "shop", "place");
 *   Span inner = tracer.start_span("charge", "shop", "pay", outer.context());
 * }
 * @endcode
 *
 * Until there is an exporter nothing is recorded, and children get the context of the parent
 * as it came: for the services around it this one does not exist.
 * @{
 */

#include <qbuem/compat/print.hpp>
#include <qbuem/core/text.hpp>
#include <qbuem/tracing/metrics_exporter.hpp>
#include <qbuem/tracing/sampler.hpp>
#include <qbuem/tracing/span.hpp>

#include <atomic>
#include <cstdio>
#include <format>
#include <iterator>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace qbuem::tracing {

/**
 * @brief Gets spans that have ended.
 *
 * Several threads may call it at once, on the threads that did the work: reactors, too. So it
 * must be quick and must not wait, except in `flush()` and `shutdown()`.
 */
class SpanExporter {
public:
  virtual ~SpanExporter() = default;
  /// A span has ended.
  virtual void export_span(const SpanData &span) = 0;
  /** @brief The same, for exporters that keep spans and can take them over without a copy. */
  virtual void take_span(SpanData &&span) { export_span(span); }
  /** @brief Send all that is waiting. */
  virtual void flush() {}
  /** @brief Send all that is waiting and stop. No spans come afterwards. */
  virtual void shutdown() {}
};

/** @brief Does nothing. */
class NoopSpanExporter final : public SpanExporter {
public:
  /// Does nothing.
  void export_span(const SpanData &) override {}
  void take_span(SpanData &&) override {}
};

/** @brief Writes a line per span to stderr. For development: the thread waits for the terminal. */
class LoggingSpanExporter final : public SpanExporter {
public:
  /// Writes the line.
  void export_span(const SpanData &span) override {
    const std::string line = format(span);
    (void)std::fwrite(line.data(), 1, line.size(), stderr); // one call, so lines do not mix
  }

  /** @brief The line, with its end. What others wrote into names and values cannot start a new one. */
  [[nodiscard]] static std::string format(const SpanData &span) {
    std::string out = "[SPAN] ";
    qbuem::detail::append_line(out, span.name);
    out += " pipeline=";
    qbuem::detail::append_line(out, span.pipeline_name);
    out += " action=";
    qbuem::detail::append_line(out, span.action_name);
    const std::chrono::duration<double, std::milli> took = span.end_time - span.start_time;
    std::format_to(std::back_inserter(out), " trace={} span={} parent={} status={} duration={:.3f}ms", span.trace_id.to_string(),
                   span.span_id.to_string(), span.parent_span_id.is_valid() ? span.parent_span_id.to_string() : "-",
                   span.status == SpanStatus::Ok ? "Ok" : span.status == SpanStatus::Error ? "Error" : "Unset", took.count());
    if (!span.error_message.empty()) {
      out += " error=";
      qbuem::detail::append_line(out, span.error_message);
    }
    for (const auto &a : span.attributes) {
      out += ' ';
      qbuem::detail::append_line(out, a.key);
      out += '=';
      qbuem::detail::append_line(out, a.value);
    }
    out += '\n';
    return out;
  }
};

/**
 * @brief Makes spans, asks the sampler about them and hands them to the exporter.
 *
 * Any number of threads may use it without waiting for each other, while others exchange the
 * exporter or the sampler. Those that were replaced are kept until the tracer goes, since a
 * thread may still be using them: replace them when settings change, not all the time.
 */
class Tracer {
public:
  Tracer() = default;
  /// @param exporter See set_exporter().
  explicit Tracer(std::shared_ptr<SpanExporter> exporter) { set_exporter(std::move(exporter)); }
  Tracer(const Tracer &) = delete;
  Tracer &operator=(const Tracer &) = delete;

  /**
   * @brief Start a span.
   * @param parent From `Span::context()` or `TraceContext::from_traceparent()`. Without one the
   *               span starts a new trace. One with only a trace id names the new trace; if it
   *               is not sampled, the trace is not recorded.
   */
  [[nodiscard]] Span start_span(std::string_view name, std::string_view pipeline_name, std::string_view action_name,
                                const TraceContext &parent = {}) {
    SpanData data;
    const bool named = parent.trace_id.is_valid(); // maybe a new trace whose name is known already
    const bool child = named && parent.parent_span_id.is_valid();
    data.trace_id = named ? parent.trace_id : TraceId::generate();
    data.parent_span_id = parent.parent_span_id;
    if (child && exporter_.load(std::memory_order_relaxed) == nullptr) {
      data.span_id = parent.parent_span_id;
      return {std::move(data), nullptr, parent.flags};
    }
    data.span_id = SpanId::generate();

    bool record = exporter_.load(std::memory_order_relaxed) != nullptr && (child || parent.is_sampled());
    if (Sampler *sampler = sampler_.load(std::memory_order_acquire); record && sampler == nullptr)
      record = parent.is_sampled();
    else if (record)
      record = sampler->should_sample({pipeline_name, action_name, name, child ? &parent : nullptr, data.trace_id}) ==
               SamplingDecision::RECORD_AND_SAMPLE;
    if (record) {
      data.name = name;
      data.pipeline_name = pipeline_name;
      data.action_name = action_name;
      data.start_time = std::chrono::system_clock::now();
    }
    return {std::move(data), record ? this : nullptr};
  }

  /** @brief Hand a span that has ended to the exporter. `Span` does this by itself. */
  void export_span(const SpanData &span) {
    if (SpanExporter *e = exporter_.load(std::memory_order_acquire)) e->export_span(span);
  }
  /// The same for a span that is not needed any more.
  void take_span(SpanData &&span) {
    if (SpanExporter *e = exporter_.load(std::memory_order_acquire)) e->take_span(std::move(span));
  }

  /** @brief Exchange the exporter. The old one is flushed. nullptr: spans are no longer recorded. */
  void set_exporter(std::shared_ptr<SpanExporter> exporter) {
    const std::scoped_lock lock(mutex_);
    SpanExporter *old = exporter_.exchange(exporter.get(), std::memory_order_acq_rel);
    if (old != nullptr && old != exporter.get()) old->flush();
    if (exporter != nullptr) exporters_.push_back(std::move(exporter));
  }

  /** @brief Exchange the sampler. nullptr, as in the beginning: new traces are recorded, others if
   *        their parent is. */
  void set_sampler(std::shared_ptr<Sampler> sampler) {
    const std::scoped_lock lock(mutex_);
    sampler_.store(sampler.get(), std::memory_order_release);
    if (sampler != nullptr) samplers_.push_back(std::move(sampler));
  }

private:
  std::atomic<SpanExporter *> exporter_{nullptr};
  std::atomic<Sampler *> sampler_{nullptr};
  std::mutex mutex_; ///< For the lists, which own all of them.
  std::vector<std::shared_ptr<SpanExporter>> exporters_;
  std::vector<std::shared_ptr<Sampler>> samplers_;
};

inline void Span::end() noexcept {
  if (tracer_ == nullptr) return;
  data_.end_time = data_.start_time + std::chrono::duration_cast<std::chrono::system_clock::duration>(
                                          std::chrono::steady_clock::now() - begun_);
  try {
    // The names in context() stay.
    const TraceId trace = data_.trace_id;
    const SpanId span = data_.span_id;
    std::exchange(tracer_, nullptr)->take_span(std::move(data_));
    data_.trace_id = trace;
    data_.span_id = span;
  } catch (...) { // NOLINT(bugprone-empty-catch) a lost span is better than a lost program
  }
}

/** @brief The tracer of the program. */
class PipelineTracer : public Tracer {
public:
  /// Those of Tracer.
  using Tracer::Tracer;

  /** @brief The one of `set_global_tracer()`, or one that is always there. */
  static PipelineTracer &global() {
    static PipelineTracer &standard = *new PipelineTracer; // NOLINT(cppcoreguidelines-owning-memory) spans may end late
    PipelineTracer *set = current_.load(std::memory_order_acquire);
    return set != nullptr ? *set : standard;
  }

  /**
   * @brief Make @p tracer the one of the program, nullptr for the standard one.
   *
   * Tracers set here are kept until the program ends, since spans may still refer to them. Call
   * `shutdown()` of the exporter before that, or the last spans may get lost.
   */
  static void set_global_tracer(std::unique_ptr<PipelineTracer> tracer) {
    static std::mutex mutex;
    static auto &all = *new std::vector<std::unique_ptr<PipelineTracer>>; // NOLINT(cppcoreguidelines-owning-memory)
    const std::scoped_lock lock(mutex);
    current_.store(tracer.get(), std::memory_order_release);
    if (tracer != nullptr) all.push_back(std::move(tracer));
  }

  /** @brief The same as `export_span()`. */
  void end_span(const SpanData &span) { export_span(span); }

private:
  static inline std::atomic<PipelineTracer *> current_{nullptr};
};

} // namespace qbuem::tracing

namespace qbuem {

/**
 * @brief Carries a `TraceContext` in the `Context` of a pipeline.
 * @code
 * ctx = ctx.put(TraceContextSlot{span.context()});
 * if (auto slot = ctx.get<TraceContextSlot>()) tracer.start_span("next", "p", "a", slot->value);
 * @endcode
 */
struct TraceContextSlot {
  /// The trace and the span.
  tracing::TraceContext value;
};

} // namespace qbuem

/** @} */
