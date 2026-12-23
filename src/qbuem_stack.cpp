#include <qbuem/qbuem_stack.hpp>
#include <qbuem/core/thread.hpp>
#include <qbuem/middleware/static_files.hpp>

#include <chrono>
#include <cstdio>
#include <ctime>
#include <format>
#include <iostream>
#include <string>
#include <utility>
#include <vector>

namespace qbuem {

// ─── App ─────────────────────────────────────────────────────────────────────
void App::use(Middleware mw) { router_.use(std::move(mw)); } // NOLINT(performance-unnecessary-value-param)
void App::use_async(AsyncMiddleware mw) { router_.use_async(std::move(mw)); }

void App::on_error(ErrorHandler handler) { error_handler_ = std::move(handler); } // NOLINT(performance-unnecessary-value-param)

void App::get(std::string_view path, HandlerVariant handler) { // NOLINT(performance-unnecessary-value-param)
  router_.add_route(Method::Get, path, std::move(handler));
}
void App::post(std::string_view path, HandlerVariant handler) { // NOLINT(performance-unnecessary-value-param)
  router_.add_route(Method::Post, path, std::move(handler));
}
void App::put(std::string_view path, HandlerVariant handler) { // NOLINT(performance-unnecessary-value-param)
  router_.add_route(Method::Put, path, std::move(handler));
}
void App::del(std::string_view path, HandlerVariant handler) { // NOLINT(performance-unnecessary-value-param)
  router_.add_route(Method::Delete, path, std::move(handler));
}
void App::patch(std::string_view path, HandlerVariant handler) { // NOLINT(performance-unnecessary-value-param)
  router_.add_route(Method::Patch, path, std::move(handler));
}
void App::head(std::string_view path, HandlerVariant handler) { // NOLINT(performance-unnecessary-value-param)
  router_.add_route(Method::Head, path, std::move(handler));
}
void App::options(std::string_view path, HandlerVariant handler) { // NOLINT(performance-unnecessary-value-param)
  router_.add_route(Method::Options, path, std::move(handler));
}
void App::stream(Method method, std::string_view path, AsyncHandler handler) {
  router_.add_route(method, path, HandlerVariant(StreamHandler{std::move(handler)}));
}
void App::ws(std::string_view path, WsHandlers<> handlers) { // NOLINT(performance-unnecessary-value-param)
  ws_routes_[std::string(path)] = std::move(handlers);
}
void App::serve_static(std::string_view url_prefix, std::string_view root_dir) {
  router_.add_prefix_route(
      Method::Get, url_prefix,
      Handler([prefix = std::string(url_prefix),
               root   = std::string(root_dir)](const Request &req,
                                               Response &res) {
        // The router stores the path suffix (after the prefix) in param "**".
        std::string rel = std::string(req.param("**"));

        // Normalize: ensure leading '/' is stripped.
        while (!rel.empty() && rel[0] == '/') rel = rel.substr(1);

        // Index file fallback for empty suffix.
        if (rel.empty()) rel = "index.html";

        // ── Local path traversal guard ──────────────────────────────
        // The server-level guard already caught %2e%2e before dispatch,
        // but apply a defence-in-depth check on the reconstructed path.
        if (rel.find("..") != std::string::npos) {
          res.status(400).body("Bad Request");
          return;
        }

        std::string fs_path = root + "/" + rel;
        middleware::serve_file(fs_path, res);
      }));
}

void App::health_check(std::string_view path) {
  router_.add_route(Method::Get, path,
    Handler([](const Request &, Response &res) {
      res.status(200)
         .header("Content-Type", "application/json")
         .body("{\"status\":\"ok\"}");
    }));
}

void App::health_check_detailed(std::string_view path) {
  router_.add_route(Method::Get, path,
    Handler([this](const Request &, Response &res) {
      auto m = snapshot_metrics();
      auto uptime = std::chrono::duration_cast<std::chrono::seconds>(
          std::chrono::steady_clock::now() - start_time_).count();
      std::string body = "{\"status\":\"ok\","
          "\"connections\":" + std::to_string(m.active_connections) + ","
          "\"uptime_s\":"    + std::to_string(uptime) + ","
          "\"requests_total\":" + std::to_string(m.requests_total) + "}";
      res.status(200).header("Content-Type", "application/json").body(body);
    }));
}

void App::liveness_endpoint(std::string_view path) {
  router_.add_route(Method::Get, path,
    Handler([](const Request &, Response &res) {
      res.status(200)
         .header("Content-Type", "application/json")
         .body("{\"alive\":true}");
    }));
}

void App::readiness_endpoint(std::string_view path) {
  router_.add_route(Method::Get, path,
    Handler([this](const Request &, Response &res) {
      if (draining_.load(std::memory_order_relaxed)) {
        res.status(503)
           .header("Content-Type", "application/json")
           .header("Retry-After", "5")
           .body("{\"ready\":false,\"reason\":\"draining\"}");
      } else {
        res.status(200)
           .header("Content-Type", "application/json")
           .body("{\"ready\":true}");
      }
    }));
}

// ─── Metrics ─────────────────────────────────────────────────────────────────

void App::metrics_endpoint(std::string_view path) {
  router_.add_route(
      Method::Get, path,
      Handler([this](const Request &, Response &res) {
        auto m = snapshot_metrics();
        std::string body =
            "qbuem_requests_total " + std::to_string(m.requests_total) + "\n" +
            "qbuem_errors_total " + std::to_string(m.errors_total) + "\n" +
            "qbuem_active_connections " +
            std::to_string(m.active_connections) + "\n" +
            "qbuem_bytes_sent " + std::to_string(m.bytes_sent) + "\n";
        res.status(200)
           .header("Content-Type", "text/plain; version=0.0.4; charset=utf-8")
           .body(body);
      }));
}

// ─── Access log ───────────────────────────────────────────────────────────────

void App::set_access_logger(
    std::function<void(std::string_view, std::string_view, int, long)> fn) {
  logger_ = std::move(fn);
}

void App::set_structured_logger(
    std::function<void(const StructuredLogRecord &)> fn) {
  structured_logger_ = std::move(fn);
}

void App::enable_structured_log() {
  structured_logger_ = [](const StructuredLogRecord &r) {
    std::time_t now = std::time(nullptr);
    std::tm tm{};
    gmtime_r(&now, &tm);
    char ts[32]; // NOLINT(modernize-avoid-c-arrays)
    std::strftime(ts, sizeof(ts), "%Y-%m-%dT%H:%M:%SZ", &tm);
    auto line = std::format(
        "{{\"ts\":\"{}\",\"method\":\"{}\",\"path\":\"{}\","
        "\"status\":{},\"duration_us\":{},"
        "\"remote_addr\":\"{}\",\"request_id\":\"{}\","
        "\"trace_id\":\"{}\"}}\n",
        ts, r.method, r.path, r.status, r.duration_us,
        r.remote_addr, r.request_id, r.trace_id);
    std::fputs(line.c_str(), stderr);
  };
}

void App::enable_access_log() {
  logger_ = [](std::string_view method, std::string_view path, int status,
               long duration_us) {
    // Format: [YYYY-MM-DDTHH:MM:SSZ] METHOD /path STATUS Xµs
    std::time_t now = std::time(nullptr);
    std::tm tm{};
    gmtime_r(&now, &tm);
    char ts[32]; // NOLINT(modernize-avoid-c-arrays)
    std::strftime(ts, sizeof(ts), "%Y-%m-%dT%H:%M:%SZ", &tm);
    auto line = std::format("[{}] {} {} {} {}µs\n",
                            ts, method, path, status, duration_us);
    std::fputs(line.c_str(), stderr);
  };
}

void App::enable_json_log() {
  logger_ = [](std::string_view method, std::string_view path, int status,
               long duration_us) {
    std::time_t now = std::time(nullptr);
    std::tm tm{};
    gmtime_r(&now, &tm);
    char ts[32]; // NOLINT(modernize-avoid-c-arrays)
    std::strftime(ts, sizeof(ts), "%Y-%m-%dT%H:%M:%SZ", &tm);
    auto line = std::format(
        "{{\"ts\":\"{}\",\"method\":\"{}\","
        "\"path\":\"{}\",\"status\":{},\"duration_us\":{}}}\n",
        ts, method, path, status, duration_us);
    std::fputs(line.c_str(), stderr);
  };
}

void App::set_max_connections(uint64_t max) {
  max_connections_.store(max, std::memory_order_relaxed);
}

// ─── StackController ──────────────────────────────────────────────────────────

void StackController::add(App &app, int port, bool ipv6) {
  entries_.push_back({&app, port, ipv6});
}

void StackController::stop() {
  if (stopping_.exchange(true, std::memory_order_relaxed))
    return;
  for (auto &e : entries_)
    e.app->stop();
}

void StackController::run() {
  // One app receives the signals, for all of them.
  bool first = true;
  for (auto &e : entries_) {
    e.app->handle_signals_ = std::exchange(first, false);
    e.app->on_signal_ = [this] { stop(); };
  }

  // Start each app in its own thread.
  std::vector<qbuem::Thread> threads;
  threads.reserve(entries_.size());
  for (auto &e : entries_) {
    threads.emplace_back([&e]() {
      if (auto r = e.app->listen(e.port, e.ipv6); !r) {
        std::cerr << "[StackController] listen(" << e.port
                  << ") failed: " << r.error().message() << "\n";
      }
    });
  }
  // qbuem::Thread auto-joins on destruction.
}

} // namespace qbuem
