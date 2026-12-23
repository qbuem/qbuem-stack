#include "http/fields.hpp"

#include <qbuem/qbuem_stack.hpp>
#include <qbuem/core/async_logger.hpp>
#include <qbuem/core/thread.hpp>
#include <qbuem/middleware/static_files.hpp>

#include <chrono>
#include <cstdio>
#include <format>
#include <memory>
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
        std::string_view rel = req.param("**");
        while (rel.starts_with('/')) rel.remove_prefix(1);
        if (rel.empty()) rel = "index.html";
        // The server has refused paths that climb out before; this does not rely on it.
        if (http_fields::climbs_out(rel)) {
          res.status(400).body("Bad Request");
          return;
        }
        std::string path;
        path.reserve(root.size() + 1 + rel.size());
        path.append(root) += '/';
        for (size_t i = 0; i < rel.size(); ++i) { // not url_decode(): '+' is a character like others here
          const int high = rel[i] == '%' && i + 2 < rel.size() ? detail::hex_digit(rel[i + 1]) : -1;
          const int low = high >= 0 ? detail::hex_digit(rel[i + 2]) : -1;
          if (low >= 0) i += 2;
          path += low >= 0 ? static_cast<char>(high * 16 + low) : rel[i];
        }
        middleware::serve_file(path, res);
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

// The logs that are built in are written by a thread, which ends with the last copy of the callback.
static std::shared_ptr<AsyncLogger> stderr_log(LogFormat format) {
  auto log = std::make_shared<AsyncLogger>(4096, stderr, format);
  log->start();
  return log;
}

void App::enable_structured_log() {
  structured_logger_ = [log = stderr_log(LogFormat::Json)](const StructuredLogRecord &r) { log->log(r); };
}

void App::enable_access_log() {
  logger_ = [log = stderr_log(LogFormat::Text)](std::string_view m, std::string_view p, int s, long us) {
    log->log(m, p, s, us);
  };
}

void App::enable_json_log() {
  logger_ = [log = stderr_log(LogFormat::Json)](std::string_view m, std::string_view p, int s, long us) {
    log->log(m, p, s, us);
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
        std::fprintf(stderr, "qbuem: listening on port %d failed: %s\n", e.port, r.error().message().c_str());
      }
    });
  }
  // qbuem::Thread auto-joins on destruction.
}

} // namespace qbuem
