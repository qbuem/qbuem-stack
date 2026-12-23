#pragma once

/**
 * @file qbuem/tracing/span.hpp
 * @brief One piece of work in a trace: when it began, how it ended, what is known about it.
 * @defgroup qbuem_tracing_span Span
 * @ingroup qbuem_tracing
 *
 * @code
 * Span span = tracer.start_span("parse", "ingest", "parse");
 * span.set_attribute("queue", "orders");
 * if (!ok) span.set_status(SpanStatus::Error, "no such order");
 * // handed to the exporter when it goes out of scope
 * @endcode
 * @{
 */

#include <qbuem/tracing/trace_context.hpp>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace qbuem::tracing {

class Tracer;

enum class SpanStatus {
  Ok,    ///< Worked.
  Error, ///< Failed, see `SpanData::error_message`.
  Unset, ///< Nobody said.
};

/** @brief Which side of a call the span is. The numbers are those of OTLP. */
enum class SpanKind : uint8_t { Internal = 1, Server = 2, Client = 3, Producer = 4, Consumer = 5 };

/** @brief All that is known about a span. */
struct SpanData {
  /** @brief Most attributes of a span. */
  static constexpr size_t kMaxAttributes = 16;

  struct Attribute {
    std::string key;
    std::string value;
  };

  TraceId trace_id;
  SpanId span_id;
  SpanId parent_span_id; ///< Not valid for the first span of a trace.
  SpanKind kind = SpanKind::Internal;
  SpanStatus status = SpanStatus::Unset;

  std::string name;
  std::string pipeline_name;
  std::string action_name;
  std::string error_message;

  std::chrono::system_clock::time_point start_time;
  /// The start plus the time that passed, even if the clock of the system was changed meanwhile.
  std::chrono::system_clock::time_point end_time;

  std::vector<Attribute> attributes;
  uint32_t dropped_attributes = 0; ///< Those beyond `kMaxAttributes`.

  /** @brief Add an attribute or replace the one of the same key. An empty key is ignored. */
  void set_attribute(std::string_view key, std::string_view value) {
    if (key.empty()) return;
    for (auto &a : attributes) {
      if (a.key == key) {
        a.value = value;
        return;
      }
    }
    if (attributes.size() == kMaxAttributes) {
      ++dropped_attributes;
      return;
    }
    if (attributes.empty()) attributes.reserve(4);
    attributes.push_back({std::string(key), std::string(value)});
  }
};

/**
 * @brief A span that is going on. Ends when it is destroyed, or with `end()`.
 *
 * If nobody records it, setting things on it does nothing; its `context()` is valid all the same.
 * One thread at a time may use it. The tracer must outlive it.
 */
class Span {
public:
  /** @param tracer Gets @p data in the end. nullptr: nobody does. */
  Span(SpanData data, Tracer *tracer) : Span(std::move(data), tracer, tracer != nullptr ? 1 : 0) {}
  /** @param flags For `context()`. */
  Span(SpanData data, Tracer *tracer, uint8_t flags)
      : data_(std::move(data)), tracer_(tracer), flags_(flags) {
    if (tracer != nullptr) begun_ = std::chrono::steady_clock::now();
  }

  Span(Span &&o) noexcept
      : data_(std::move(o.data_)), tracer_(std::exchange(o.tracer_, nullptr)), begun_(o.begun_), flags_(o.flags_) {}
  /// Ends the span that was here before.
  Span &operator=(Span &&o) noexcept {
    if (this != &o) {
      end();
      data_ = std::move(o.data_);
      tracer_ = std::exchange(o.tracer_, nullptr);
      begun_ = o.begun_;
      flags_ = o.flags_;
    }
    return *this;
  }
  Span(const Span &) = delete;
  Span &operator=(const Span &) = delete;
  ~Span() { end(); }

  /** @brief Hand the span to the exporter now. Does nothing the second time. */
  void end() noexcept;

  /** @brief Will the span be exported? If not, there is no need to work out attributes. */
  [[nodiscard]] bool recording() const noexcept { return tracer_ != nullptr; }

  void set_status(SpanStatus s, std::string_view message = {}) {
    if (!recording()) return;
    data_.status = s;
    if (!message.empty()) data_.error_message = message;
  }
  void set_attribute(std::string_view key, std::string_view value) {
    if (recording()) data_.set_attribute(key, value);
  }
  void set_kind(SpanKind kind) noexcept { data_.kind = kind; }

  /** @brief To start children with, here or in another service. */
  [[nodiscard]] TraceContext context() const noexcept { return {data_.trace_id, data_.span_id, flags_}; }

  /** @brief What is known so far. Without names if the span is not recorded. */
  [[nodiscard]] const SpanData &data() const noexcept { return data_; }

private:
  SpanData data_;
  Tracer *tracer_;
  std::chrono::steady_clock::time_point begun_;
  uint8_t flags_; ///< For the context, also after the end.
};

} // namespace qbuem::tracing

/** @} */
