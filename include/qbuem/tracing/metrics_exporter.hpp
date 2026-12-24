#pragma once

/**
 * @file qbuem/tracing/metrics_exporter.hpp
 * @brief Numbers about a program in the text format that Prometheus reads.
 * @defgroup qbuem_metrics_exporter Metrics
 * @ingroup qbuem_tracing
 *
 * @code
 * PrometheusTextExporter metrics;
 * metrics.counter("orders", 1, PrometheusTextExporter::label("shop", name));
 * app.get("/metrics", [&](const Request &, Response &res) {
 *   res.header("Content-Type", "text/plain; version=0.0.4").body(metrics.export_text());
 * });
 * @endcode
 * @{
 */

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <format>
#include <iterator>
#include <map>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace qbuem::tracing {

/** @brief Takes numbers. Labels are written `key="value",key2="value2"`. Any thread may call it. */
class IMetricsExporter {
public:
  virtual ~IMetricsExporter() = default;
  /** @brief Something is @p value now. */
  virtual void gauge(std::string_view name, double value, std::string_view labels = "") = 0;
  /** @brief Something happened @p delta times more. */
  virtual void counter(std::string_view name, double delta, std::string_view labels = "") = 0;
  /** @brief Something was @p value this time. */
  virtual void histogram(std::string_view name, double value, std::string_view labels = "") = 0;
  /** @brief Send what is waiting, if this kind sends. */
  virtual void flush() {}
};

/**
 * @brief Keeps numbers and writes them down when Prometheus asks.
 *
 * A mutex and two searches per number: count per request, not per byte. Every
 * combination of labels is kept for good, so labels must not contain ids or other text of
 * strangers without a limit.
 */
class PrometheusTextExporter final : public IMetricsExporter {
public:
  /** @param buckets Upper limits for histograms, rising. The default suits seconds. */
  explicit PrometheusTextExporter(std::vector<double> buckets = {.005, .01, .025, .05, .1, .25, .5, 1, 2.5, 5, 10})
      : buckets_(std::move(buckets)) {
    std::erase_if(buckets_, [](double b) { return !std::isfinite(b); }); // +Inf is always there
    std::ranges::sort(buckets_);
    buckets_.erase(std::unique(buckets_.begin(), buckets_.end()), buckets_.end());
  }

  void gauge(std::string_view name, double value, std::string_view labels = "") override {
    const std::scoped_lock lock(mutex_);
    if (Series *s = find(name, Type::Gauge, labels)) s->value = value;
  }

  /** @brief Is written as `name_total`. A negative @p delta is ignored: counters only rise. */
  void counter(std::string_view name, double delta, std::string_view labels = "") override {
    if (!(delta >= 0)) return;
    const std::scoped_lock lock(mutex_);
    if (Series *s = find(name, Type::Counter, labels)) s->value += delta;
  }

  void histogram(std::string_view name, double value, std::string_view labels = "") override {
    const std::scoped_lock lock(mutex_);
    Series *s = find(name, Type::Histogram, labels);
    if (s == nullptr) return;
    if (s->counts.empty()) s->counts.resize(buckets_.size() + 1);
    // NaN is in no bucket but the last.
    const auto at = std::isnan(value) ? buckets_.end() : std::ranges::lower_bound(buckets_, value);
    ++s->counts[static_cast<size_t>(at - buckets_.begin())];
    s->value += value;
  }

  /** @brief All numbers as text. They stay: Prometheus works with sums since the start. */
  [[nodiscard]] std::string export_text() const {
    const std::scoped_lock lock(mutex_);
    std::string out;
    for (const auto &[name, family] : families_) {
      std::format_to(std::back_inserter(out), "# TYPE {} {}\n", name,
                     family.type == Type::Gauge ? "gauge" : family.type == Type::Counter ? "counter" : "histogram");
      for (const auto &[labels, s] : family.series) {
        if (family.type != Type::Histogram) {
          line(out, name, "", labels, "", s.value);
          continue;
        }
        uint64_t sum = 0;
        for (size_t i = 0; i < s.counts.size(); ++i) {
          sum += s.counts[i];
          line(out, name, "_bucket", labels, "le=\"" + (i < buckets_.size() ? std::format("{}", buckets_[i]) : "+Inf") + '"',
               static_cast<double>(sum));
        }
        line(out, name, "_sum", labels, "", s.value);
        line(out, name, "_count", labels, "", static_cast<double>(sum));
      }
    }
    return out;
  }

  /** @brief Forget all numbers. */
  void reset() {
    const std::scoped_lock lock(mutex_);
    families_.clear();
  }

  /** @brief Numbers that were ignored since their name was already used for another kind. */
  [[nodiscard]] uint64_t conflicts() const {
    const std::scoped_lock lock(mutex_);
    return conflicts_;
  }

  /** @brief `key="value"` for @p value of any content. */
  [[nodiscard]] static std::string label(std::string_view key, std::string_view value) {
    std::string out = legal(key);
    out += "=\"";
    for (const char c : value) {
      if (c == '"' || c == '\\') out += '\\';
      if (c == '\n') out += "\\n";
      else out += c;
    }
    out += '"';
    return out;
  }

private:
  enum class Type : uint8_t { Gauge, Counter, Histogram };
  struct Series {
    double value = 0;             ///< Of a histogram the sum.
    std::vector<uint64_t> counts; ///< Per bucket and above the last one.
  };
  struct Family {
    Type type;
    std::map<std::string, Series, std::less<>> series; ///< By labels.
  };

  Series *find(std::string_view name, Type type, std::string_view labels) {
    std::string key = legal(name);
    if (type == Type::Counter && !key.ends_with("_total")) key += "_total";
    const auto [family, made] = families_.try_emplace(std::move(key), Family{type, {}});
    if (family->second.type != type) {
      ++conflicts_;
      return nullptr;
    }
    auto &series = family->second.series;
    const auto it = series.find(labels);
    return it != series.end() ? &it->second : &series.emplace(std::string(labels), Series{}).first->second;
  }

  static std::string legal(std::string_view name) {
    std::string out(name.empty() ? "_" : name);
    for (char &c : out) {
      const bool letter = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || c == ':';
      if (!letter && (c < '0' || c > '9')) c = '_';
    }
    if (out[0] >= '0' && out[0] <= '9') out.insert(0, 1, '_');
    return out;
  }

  static void line(std::string &out, std::string_view name, std::string_view end, std::string_view labels,
                   std::string_view more, double value) {
    out += name;
    out += end;
    if (!labels.empty() || !more.empty()) {
      out += '{';
      out += labels;
      if (!labels.empty() && !more.empty()) out += ',';
      out += more;
      out += '}';
    }
    if (std::isnan(value)) out += " NaN\n";
    else if (std::isinf(value)) out += value > 0 ? " +Inf\n" : " -Inf\n";
    else std::format_to(std::back_inserter(out), " {}\n", value);
  }

  std::vector<double> buckets_;
  mutable std::mutex mutex_;
  std::map<std::string, Family, std::less<>> families_;
  uint64_t conflicts_ = 0;
};

} // namespace qbuem::tracing

/** @} */
