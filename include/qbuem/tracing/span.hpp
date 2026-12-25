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

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

namespace qbuem::tracing {

class Tracer;

/// How it went.
enum class SpanStatus {
  Ok,    ///< Worked.
  Error, ///< Failed, see `SpanData::error_message`.
  Unset, ///< Nobody said.
};

/** @brief Which side of a call the span is. The numbers are those of OTLP. */
enum class SpanKind : uint8_t { Internal = 1, Server = 2, Client = 3, Producer = 4, Consumer = 5 };

/**
 * @brief Names and values in the order in which they were set, all in one piece of memory.
 *
 * `for (const auto &[key, value] : attributes)`, `attributes[0].value`.
 */
class SpanAttributes {
public:
  /// A name and its value.
  struct Attribute {
    std::string_view key;   ///< Valid until something is set.
    std::string_view value; ///< Valid until something is set.
  };

  /// Goes through them in their order.
  class Iterator {
  public:
    using value_type = Attribute;
    /// For the standard library.
    using difference_type = std::ptrdiff_t;
    Iterator() = default;
    /// For SpanAttributes.
    explicit Iterator(const char *at) noexcept : at_(at) {}
    /// The attribute it is at.
    Attribute operator*() const noexcept {
      const Sizes n = sizes(at_);
      return {{at_ + sizeof(Sizes), n.key}, {at_ + sizeof(Sizes) + n.key, n.value}};
    }
    /// The next one.
    Iterator &operator++() noexcept {
      const Sizes n = sizes(at_);
      at_ += sizeof(Sizes) + n.key + n.value;
      return *this;
    }
    /// The next one.
    Iterator operator++(int) noexcept {
      const Iterator old = *this;
      ++*this;
      return old;
    }
    bool operator==(const Iterator &) const noexcept = default;

  private:
    const char *at_ = nullptr;
  };

  SpanAttributes() = default;
  /// For `{{"key", "value"}}`.
  SpanAttributes(std::initializer_list<Attribute> all) {
    for (const auto &[key, value] : all) set(key, value);
  }
  SpanAttributes(const SpanAttributes &) = default;
  SpanAttributes &operator=(const SpanAttributes &) = default;
  SpanAttributes(SpanAttributes &&o) noexcept : bytes_(std::move(o.bytes_)), count_(std::exchange(o.count_, 0)) { o.bytes_.clear(); }
  SpanAttributes &operator=(SpanAttributes &&o) noexcept {
    if (this != &o) {
      bytes_ = std::move(o.bytes_);
      count_ = std::exchange(o.count_, 0);
      o.bytes_.clear();
    }
    return *this;
  }
  ~SpanAttributes() = default;

  /// How many there are.
  [[nodiscard]] size_t size() const noexcept { return count_; }
  /// Is there none?
  [[nodiscard]] bool empty() const noexcept { return count_ == 0; }
  [[nodiscard]] Iterator begin() const noexcept { return Iterator(bytes_.data()); }
  [[nodiscard]] Iterator end() const noexcept { return Iterator(bytes_.data() + bytes_.size()); }
  /** @param i Less than `size()`. Looks at those before it. */
  [[nodiscard]] Attribute operator[](size_t i) const noexcept {
    Iterator at = begin();
    for (; i > 0; --i) ++at;
    return *at;
  }

  /** @brief Replace the value of @p key. False if there is no such key. */
  bool replace(std::string_view key, std::string_view value) {
    for (const Attribute a : *this) {
      if (a.key != key) continue;
      const auto at = static_cast<size_t>(a.value.data() - bytes_.data());
      const Sizes n = sizes_of(key, value);
      bytes_.replace(at, a.value.size(), value); // may throw, or move the bytes
      std::memcpy(bytes_.data() + at - key.size() - sizeof(n), &n, sizeof(n));
      return true;
    }
    return false;
  }
  /** @brief Add @p key, or replace its value. */
  void set(std::string_view key, std::string_view value) {
    if (replace(key, value)) return;
    const Sizes n = sizes_of(key, value);
    const size_t size = bytes_.size() + sizeof(n) + key.size() + value.size();
    const auto add = [&](std::string &to) { to.append(reinterpret_cast<const char *>(&n), sizeof(n)).append(key).append(value); };
    if (size <= bytes_.capacity()) {
      add(bytes_);
    } else { // the old bytes stay until the end: key and value may be some of them
      std::string more;
      more.reserve(std::max({size, kFirst, 2 * bytes_.capacity()}));
      add(more.append(bytes_));
      bytes_ = std::move(more);
    }
    ++count_;
  }

private:
  struct Sizes {
    uint32_t key;
    uint32_t value;
  };
  static constexpr size_t kFirst = 180; // for the attributes of a request
  static Sizes sizes(const char *at) noexcept {
    Sizes n; // NOLINT(cppcoreguidelines-pro-type-member-init)
    std::memcpy(&n, at, sizeof(n));
    return n;
  }
  static Sizes sizes_of(std::string_view key, std::string_view value) {
    if (key.size() > UINT32_MAX || value.size() > UINT32_MAX) throw std::length_error("attribute of a span");
    return {static_cast<uint32_t>(key.size()), static_cast<uint32_t>(value.size())};
  }

  std::string bytes_; // for each: Sizes, the key, the value
  size_t count_ = 0;
};

/** @brief All that is known about a span. */
struct SpanData {
  /** @brief Most attributes of a span. */
  static constexpr size_t kMaxAttributes = 16;

  /// A name and its value.
  using Attribute = SpanAttributes::Attribute;

  /// The trace it belongs to.
  TraceId trace_id;
  /// Its own id.
  SpanId span_id;
  SpanId parent_span_id; ///< Not valid for the first span of a trace.
  SpanKind kind = SpanKind::Internal; ///< Which side of a call it is.
  SpanStatus status = SpanStatus::Unset; ///< How it went.

  /// What was done.
  std::string name;
  /// In which pipeline.
  std::string pipeline_name;
  /// In which stage.
  std::string action_name;
  /// What went wrong, for `SpanStatus::Error`.
  std::string error_message;

  /// When it began, by the clock of the system.
  std::chrono::system_clock::time_point start_time;
  /// The start plus the time that passed, even if the clock of the system was changed meanwhile.
  std::chrono::system_clock::time_point end_time;

  /// Whatever else there is to say.
  SpanAttributes attributes;
  uint32_t dropped_attributes = 0; ///< Those beyond `kMaxAttributes`.

  /** @brief Add an attribute or replace the one of the same key. An empty key is ignored. */
  void set_attribute(std::string_view key, std::string_view value) {
    if (key.empty()) return;
    if (attributes.size() < kMaxAttributes) attributes.set(key, value);
    else if (!attributes.replace(key, value)) ++dropped_attributes;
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

  /// How it went. An empty message leaves the earlier one.
  void set_status(SpanStatus s, std::string_view message = {}) {
    if (!recording()) return;
    data_.status = s;
    if (!message.empty()) data_.error_message = message;
  }
  /// See SpanData::set_attribute().
  void set_attribute(std::string_view key, std::string_view value) {
    if (recording()) data_.set_attribute(key, value);
  }
  /// Which side of a call it is.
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
