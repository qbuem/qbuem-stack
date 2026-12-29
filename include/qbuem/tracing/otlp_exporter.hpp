#pragma once

/**
 * @file qbuem/tracing/otlp_exporter.hpp
 * @brief Spans for an OpenTelemetry collector, as OTLP/JSON.
 * @ingroup qbuem_tracing_exporter
 *
 * `encode_otlp_traces_json()` writes the body of a `POST /v1/traces`. `OtlpHttpExporter`
 * collects spans and gives such bodies to a function of yours, on a thread of its own.
 *
 * @code
 * auto exporter = std::make_shared<OtlpHttpExporter>(
 *     [](std::string_view json) { post_to_collector(json); }, // may wait, throws if it failed
 *     OtlpHttpExporter::Config{.service_name = "orders"});
 * PipelineTracer::global().set_exporter(exporter);
 * …
 * exporter->shutdown(); // before the end of the program
 * @endcode
 */

#include <qbuem/core/text.hpp>
#include <qbuem/core/thread.hpp>
#include <qbuem/core/ticks.hpp>
#include <qbuem/tracing/exporter.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <iterator>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace qbuem::tracing {

/**
 * @brief Spans as the JSON of an `ExportTraceServiceRequest`.
 *
 * `pipeline_name` and `action_name` become the attributes `qbuem.pipeline` and `qbuem.action`.
 * Bytes that are not UTF-8 are replaced.
 */
[[nodiscard]] inline std::string encode_otlp_traces_json(std::span<const SpanData> spans, std::string_view service_name) {
  std::string out;
  out.reserve(256 + spans.size() * 512);
  const auto text = [&](std::string_view before, std::string_view s) {
    out += before;
    out += '"';
    qbuem::detail::append_json(out, s);
    out += '"';
  };
  const auto number = [&](int64_t n) {
    std::array<char, 24> digits; // NOLINT(cppcoreguidelines-pro-type-member-init)
    out.append(digits.data(), std::to_chars(digits.data(), digits.data() + digits.size(), n).ptr);
  };
  const auto time = [&](std::string_view before, std::chrono::system_clock::time_point t) {
    out += before;
    out += '"';
    number(t.time_since_epoch() / std::chrono::nanoseconds(1));
    out += '"';
  };
  const auto name = [&]<size_t N>(std::string_view before, const TraceName<N> &id) {
    std::array<char, 2 * N + 1> digits; // NOLINT(cppcoreguidelines-pro-type-member-init)
    out += before;
    out += '"';
    out.append(digits.data(), id.to_chars(digits.data(), digits.size()));
    out += '"';
  };

  text(R"({"resourceSpans":[{"resource":{"attributes":[{"key":"service.name","value":{"stringValue":)", service_name);
  out += R"(}}]},"scopeSpans":[{"scope":{"name":"qbuem-stack"},"spans":[)";
  for (const SpanData &s : spans) {
    if (&s != spans.data()) out += ',';
    name(R"({"traceId":)", s.trace_id);
    name(R"(,"spanId":)", s.span_id);
    if (s.parent_span_id.is_valid()) name(R"(,"parentSpanId":)", s.parent_span_id);
    text(R"(,"name":)", s.name);
    out += R"(,"kind":)";
    number(static_cast<int>(s.kind));
    time(R"(,"startTimeUnixNano":)", s.start_time);
    time(R"(,"endTimeUnixNano":)", s.end_time);

    out += R"(,"attributes":[)";
    bool first = true;
    const auto attribute = [&](std::string_view key, std::string_view value) {
      text(first ? R"({"key":)" : R"(,{"key":)", key);
      text(R"(,"value":{"stringValue":)", value);
      out += "}}";
      first = false;
    };
    if (!s.pipeline_name.empty()) attribute("qbuem.pipeline", s.pipeline_name);
    if (!s.action_name.empty()) attribute("qbuem.action", s.action_name);
    for (const auto &a : s.attributes) attribute(a.key, a.value);
    out += ']';
    if (s.dropped_attributes != 0) {
      out += R"(,"droppedAttributesCount":)";
      number(static_cast<int64_t>(s.dropped_attributes));
    }

    out += R"(,"status":{"code":)";
    out += s.status == SpanStatus::Ok ? '1' : s.status == SpanStatus::Error ? '2' : '0';
    if (s.status == SpanStatus::Error && !s.error_message.empty()) text(R"(,"message":)", s.error_message);
    out += "}}";
  }
  out += "]}]}]}";
  return out;
}

/**
 * @brief Collects spans and sends them in batches on a thread of its own.
 *
 * Ending a span takes a mutex for as long as it takes to move the span into a list. If a batch
 * cannot be sent, it is tried again with the next one, until there is no room: then new spans are
 * dropped and counted.
 */
class OtlpHttpExporter final : public SpanExporter {
public:
  /** @brief Brings a body to the collector. May wait. Throws if it failed. Called by one thread at a time. */
  using Transport = std::function<void(std::string_view json_body)>;

  /// Settings.
  struct Config {
    /// `service.name` in what is sent.
    std::string service_name = "qbuem-service";
    std::chrono::milliseconds flush_interval = std::chrono::milliseconds{1000}; ///< Longest wait of a span.
    size_t max_queue = 4096;                                                    ///< Spans that can wait.
    size_t max_batch = 512; ///< Spans per body. So many that wait are sent at once.
  };

  /// With the usual settings.
  explicit OtlpHttpExporter(Transport transport) : OtlpHttpExporter(std::move(transport), Config{}) {}
  /// Starts the thread.
  OtlpHttpExporter(Transport transport, Config cfg) : transport_(std::move(transport)), cfg_(std::move(cfg)) {
    cfg_.max_batch = std::max<size_t>(cfg_.max_batch, 1);
    worker_ = Thread([this] { run(); });
  }
  ~OtlpHttpExporter() override { shutdown(); }
  OtlpHttpExporter(const OtlpHttpExporter &) = delete;
  OtlpHttpExporter &operator=(const OtlpHttpExporter &) = delete;

  /// The same as take_span(), with a copy.
  void export_span(const SpanData &span) override {
    try {
      take_span(SpanData(span));
    } catch (const std::bad_alloc &) { // for the copy
      dropped_.fetch_add(1, std::memory_order_relaxed);
    }
  }

  void take_span(SpanData &&span) override {
    bool enough = false;
    {
      const std::scoped_lock lock(mutex_);
      if (stop_ || queue_.size() >= cfg_.max_queue) {
        dropped_.fetch_add(1, std::memory_order_relaxed);
        return;
      }
      try {
        queue_.push_back(std::move(span));
      } catch (const std::bad_alloc &) { // whoever is traced is not to blame
        dropped_.fetch_add(1, std::memory_order_relaxed);
        return;
      }
      enough = queue_.size() == cfg_.max_batch;
    }
    if (enough) wake_.notify_one();
  }

  /** @brief Send all that waits, on this thread. What cannot be sent waits for the next time. */
  void flush() override {
    const std::scoped_lock sending(sending_);
    std::vector<SpanData> &spans = in_hand_;
    {
      const std::scoped_lock lock(mutex_);
      spans.swap(queue_); // which gets memory for as many, so that those who hand over spans need not wait for it
    }
    size_t sent = 0;
    try {
      while (sent < spans.size() && transport_) {
        const size_t n = std::min(cfg_.max_batch, spans.size() - sent);
        transport_(encode_otlp_traces_json(std::span(spans).subspan(sent, n), cfg_.service_name));
        sent += n;
      }
    } catch (...) {
      failures_.fetch_add(1, std::memory_order_relaxed);
    }
    if (sent == spans.size()) return spans.clear();
    // Back to the front, as many as there is room for.
    const std::scoped_lock lock(mutex_);
    const size_t room = cfg_.max_queue - std::min(cfg_.max_queue, queue_.size());
    const size_t back = stop_ ? 0 : std::min(room, spans.size() - sent);
    dropped_.fetch_add(spans.size() - sent - back, std::memory_order_relaxed);
    const auto from = spans.begin() + static_cast<std::ptrdiff_t>(sent);
    try {
      queue_.insert(queue_.begin(), std::make_move_iterator(from),
                    std::make_move_iterator(from + static_cast<std::ptrdiff_t>(back)));
    } catch (const std::bad_alloc &) {
      dropped_.fetch_add(back, std::memory_order_relaxed);
    }
    spans.clear();
  }

  /** @brief Stop the thread and try once more to send what waits. Later spans are dropped. */
  void shutdown() override {
    const std::scoped_lock once(shutting_down_);
    if (!worker_.joinable()) return;
    {
      const std::scoped_lock lock(mutex_);
      stop_ = true;
    }
    wake_.notify_one();
    worker_.join();
    flush();
  }

  /** @brief Spans that were lost. */
  [[nodiscard]] uint64_t dropped() const noexcept { return dropped_.load(std::memory_order_relaxed); }
  /** @brief How often the transport threw. */
  [[nodiscard]] uint64_t failures() const noexcept { return failures_.load(std::memory_order_relaxed); }

private:
  void run() {
    bool failed = false; // then the full time, however much waits
    std::unique_lock lock(mutex_);
    for (;;) {
      wake_.wait_for(lock, detail::at_most_an_hour(cfg_.flush_interval), [&] { return stop_ || (!failed && queue_.size() >= cfg_.max_batch); });
      if (stop_) return;
      const uint64_t before = failures_.load(std::memory_order_relaxed);
      lock.unlock();
      flush();
      lock.lock();
      failed = failures_.load(std::memory_order_relaxed) != before;
    }
  }

  Transport transport_;
  Config cfg_;
  std::mutex mutex_; ///< For `queue_` and `stop_`.
  std::condition_variable wake_;
  std::vector<SpanData> queue_;
  bool stop_ = false;
  std::mutex sending_; ///< One caller of the transport at a time.
  std::vector<SpanData> in_hand_; ///< Of that one. Empty in between.
  std::mutex shutting_down_;
  std::atomic<uint64_t> dropped_{0};
  std::atomic<uint64_t> failures_{0};
  Thread worker_;
};

} // namespace qbuem::tracing
