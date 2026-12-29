#pragma once

/**
 * @file qbuem/pipeline/health.hpp
 * @brief Pipeline health monitoring — PipelineHealth, ActionHealth, PipelineVersion
 * @defgroup qbuem_pipeline_health Pipeline Health
 * @ingroup qbuem_pipeline
 *
 * Tracks real-time health of pipelines and individual actions, and exports topology.
 *
 * ## Health hierarchy
 * ```
 * PipelineHealth          <- pipeline-level aggregate
 *   └─ ActionHealth[]     <- per-action detailed metrics
 * ```
 *
 * ## Versioning
 * Use `PipelineVersion` + `set_version()` / `compatible_with()` to manage schema changes safely.
 *
 * ## Topology export
 * `GraphTopologyExporter::to_json()` for JSON. `PipelineGraph` itself has `to_dot()` for Graphviz and `to_mermaid()`.
 * @{
 */

#include <qbuem/pipeline/observability.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <format>
#include <functional>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace qbuem {

namespace detail {
/// So that names can be looked up without making a string.
struct NameHash {
  using is_transparent = void;
  size_t operator()(std::string_view s) const noexcept { return std::hash<std::string_view>{}(s); }
};
/// With quotes.
inline std::string quoted_json(std::string_view s) {
  std::string out = "\"";
  for (const char c : s) {
    if (c == '"' || c == '\\') (out += '\\') += c;
    else if (static_cast<unsigned char>(c) < 0x20) out += std::format("\\u{:04x}", static_cast<unsigned>(c));
    else out += c;
  }
  return out += '"';
}
} // namespace detail

// ---------------------------------------------------------------------------
// PipelineVersion
// ---------------------------------------------------------------------------

/**
 * @brief Semantic versioning (major.minor.patch).
 *
 * `compatible_with(other)` treats matching major versions as compatible.
 */
struct PipelineVersion {
  /// Changes when others have to be changed.
  uint32_t major{0};
  /// Changes with new functions.
  uint32_t minor{0};
  /// Changes with corrections.
  uint32_t patch{0};

  /// @brief Return version string (e.g. "1.2.3").
  [[nodiscard]] std::string to_string() const {
    return std::format("{}.{}.{}", major, minor, patch);
  }

  /// @brief Compatible if the major version matches.
  [[nodiscard]] bool compatible_with(const PipelineVersion &other) const noexcept {
    return major == other.major;
  }

  auto operator<=>(const PipelineVersion &) const = default;
};

// ---------------------------------------------------------------------------
// ActionHealth
// ---------------------------------------------------------------------------

/**
 * @brief Real-time health metrics for a single action.
 */
struct ActionHealth {
  /// The stage.
  std::string name;

  // Circuit breaker state: "CLOSED" / "OPEN" / "HALF_OPEN"
  /// "CLOSED", "OPEN" or "HALF_OPEN".
  std::string circuit_state{"CLOSED"};

  // Error rate over the last 1 minute (0.0 – 1.0)
  /// Share of errors, 0 to 1.
  double error_rate_1m{0.0};

  // p99 latency (µs)
  /// The latency that 99 of 100 items do not exceed, in microseconds.
  uint64_t p99_us{0};

  // Number of items currently queued
  /// Items that wait.
  size_t queue_depth{0};

  // Total items processed
  /// Items so far.
  uint64_t items_processed{0};

  /// @brief Serialize to a JSON string.
  [[nodiscard]] std::string to_json() const {
    return std::format(
        "{{\"name\":{},\"circuit_state\":{},"
        "\"error_rate_1m\":{},\"p99_us\":{},\"queue_depth\":{},"
        "\"items_processed\":{}}}",
        detail::quoted_json(name), detail::quoted_json(circuit_state), error_rate_1m, p99_us, queue_depth, items_processed);
  }
};

// ---------------------------------------------------------------------------
// PipelineHealth
// ---------------------------------------------------------------------------

/**
 * @brief Overall pipeline health status.
 */
enum class HealthStatus { HEALTHY, DEGRADED, UNHEALTHY };

/// The name as in the code.
inline std::string_view to_string(HealthStatus s) noexcept {
  switch (s) {
    case HealthStatus::HEALTHY:   return "HEALTHY";
    case HealthStatus::DEGRADED:  return "DEGRADED";
    case HealthStatus::UNHEALTHY: return "UNHEALTHY";
  }
  return "UNKNOWN";
}

/**
 * @brief Pipeline-level health aggregate.
 */
struct PipelineHealth {
  /// The pipeline.
  std::string    name;
  /// See recompute().
  HealthStatus   status{HealthStatus::HEALTHY};
  /// Its stages.
  std::vector<ActionHealth> actions{};

  // Recompute pipeline status from action states.
  /// Set `status`: unhealthy if the circuit breakers of all stages are open, degraded if some are.
  void recompute() {
    size_t open_count = 0;
    for (const auto &a : actions) {
      if (a.circuit_state == "OPEN")   ++open_count;
    }
    if (open_count == 0)
      status = HealthStatus::HEALTHY;
    else if (open_count < actions.size())
      status = HealthStatus::DEGRADED;
    else
      status = HealthStatus::UNHEALTHY;
  }

  /// @brief Serialize to a JSON string.
  [[nodiscard]] std::string to_json() const {
    std::string actions_json;
    for (size_t i = 0; i < actions.size(); ++i) {
      if (i) actions_json += ',';
      actions_json += actions[i].to_json();
    }
    return std::format("{{\"name\":{},\"status\":\"{}\",\"actions\":[{}]}}",
                       detail::quoted_json(name), to_string(status), actions_json);
  }
};

// ---------------------------------------------------------------------------
// HealthRegistry
// ---------------------------------------------------------------------------

/**
 * @brief Registry of pipeline health states.
 *
 * Manages a pipeline-name → PipelineHealth mapping.
 * Thread-safe.
 */
class HealthRegistry {
public:
  /// @brief Global singleton instance.
  static HealthRegistry &global() {
    static HealthRegistry instance;
    return instance;
  }

  /// @brief Register or update a pipeline health record.
  void update(PipelineHealth health) {
    std::unique_lock lock(mtx_);
    map_[health.name] = std::move(health);
  }

  /// @brief Look up a pipeline health record.
  [[nodiscard]] std::optional<PipelineHealth> get(std::string_view name) const {
    std::shared_lock lock(mtx_);
    auto it = map_.find(name);
    if (it == map_.end()) return std::nullopt;
    return it->second;
  }

  /// @brief Serialize all registered pipelines as a JSON array.
  [[nodiscard]] std::string all_json() const {
    std::shared_lock lock(mtx_);
    std::string result = "[";
    bool first = true;
    for (const auto &[_, h] : map_) {
      if (!first) result += ',';
      result += h.to_json();
      first = false;
    }
    result += ']';
    return result;
  }

private:
  mutable std::shared_mutex mtx_;
  std::unordered_map<std::string, PipelineHealth, detail::NameHash, std::equal_to<>> map_;
};

// ---------------------------------------------------------------------------
// PipelineVersionRegistry
// ---------------------------------------------------------------------------

/**
 * @brief Pipeline version registry.
 *
 * Register versions with `set_version(pipeline_name, version)` and check
 * compatibility with `compatible_with(name, version)`.
 */
class PipelineVersionRegistry {
public:
  /// The one of the program.
  static PipelineVersionRegistry &global() {
    static PipelineVersionRegistry instance;
    return instance;
  }

  /// Set the version of a pipeline.
  void set_version(std::string_view name, PipelineVersion ver) {
    std::unique_lock lock(mtx_);
    versions_[std::string(name)] = ver;
  }

  /// The version of a pipeline, if somebody has set it.
  [[nodiscard]] std::optional<PipelineVersion> get(std::string_view name) const {
    std::shared_lock lock(mtx_);
    auto it = versions_.find(name);
    if (it == versions_.end()) return std::nullopt;
    return it->second;
  }

  /// Has the pipeline a version, with the major version that is needed?
  [[nodiscard]] bool compatible_with(std::string_view name,
                                     const PipelineVersion &required) const {
    auto ver = get(name);
    return ver && ver->compatible_with(required);
  }

private:
  mutable std::shared_mutex mtx_;
  std::unordered_map<std::string, PipelineVersion, detail::NameHash, std::equal_to<>> versions_;
};

// ---------------------------------------------------------------------------
// GraphTopologyExporter — to_json() for PipelineGraph
// ---------------------------------------------------------------------------

/// The nodes and edges of a PipelineGraph as JSON: `{"nodes":["a","b"],"edges":[["a","b"]]}`.
struct GraphTopologyExporter {
  /// The JSON.
  template <typename Graph>
  static std::string to_json(const Graph &graph) {
    std::string nodes;
    std::string edges;
    graph.for_each_node([&](std::string_view name, bool, bool) {
      nodes += (nodes.empty() ? "" : ",") + detail::quoted_json(name);
    });
    graph.for_each_edge([&](std::string_view from, std::string_view to, bool) {
      edges += (edges.empty() ? "[" : ",[") + detail::quoted_json(from) + "," + detail::quoted_json(to) + "]";
    });
    return "{\"nodes\":[" + nodes + "],\"edges\":[" + edges + "]}";
  }
};

} // namespace qbuem

/** @} */
