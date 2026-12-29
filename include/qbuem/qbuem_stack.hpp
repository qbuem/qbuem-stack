#pragma once

#include <qbuem/common.hpp>
#include <qbuem/core/async_logger.hpp>
#include <qbuem/core/logger.hpp>
#include <qbuem/core/dispatcher.hpp>
#include <qbuem/http/parser.hpp>
#include <qbuem/http/router.hpp>
#include <qbuem/server/ws_server.hpp>
#include <qbuem/version.hpp>

// Unified DB abstraction — zero-dep interfaces (concrete drivers are app-level)
#include <qbuem/db/value.hpp>
#include <qbuem/db/driver.hpp>
#include <qbuem/db/connection_pool.hpp>
#include <qbuem/db/smart_cache.hpp>

// Channels between processes
#include <qbuem/shm/shm_broadcast.hpp>
#include <qbuem/shm/shm_byte_channel.hpp>
#include <qbuem/shm/shm_call.hpp>
#include <qbuem/shm/shm_channel.hpp>
#include <qbuem/shm/shm_bus.hpp>

// Security — zero-dep JWT (parse + pipeline action) + RSA verify primitive
#include <qbuem/security/jwt_action.hpp>
#include <qbuem/crypto/rsa.hpp>

// HTTP middleware — SaaS-ready surface: bearer auth (HS256/RS256 JWT + JWKS),
// per-tenant quota, rate limit, CORS, security headers, request-id.
#include <qbuem/middleware/token_auth.hpp>
#include <qbuem/middleware/jwt_verifier.hpp>
#include <qbuem/middleware/rs256_verifier.hpp>
#include <qbuem/middleware/quota.hpp>
#include <qbuem/middleware/rate_limit.hpp>
#include <qbuem/middleware/cors.hpp>
#include <qbuem/middleware/security.hpp>
#include <qbuem/middleware/request_id.hpp>

// Networking
#include <qbuem/core/cancel.hpp>
#include <qbuem/net/dns.hpp>
#include <qbuem/net/rudp_socket.hpp>
#include <qbuem/net/udp_socket.hpp>
#include <qbuem/net/unix_socket.hpp>

// HTTP client, templates
#include <qbuem/http/fetch.hpp>
#include <qbuem/http/template_engine.hpp>

// Pipeline extras (core pipeline lives under qbuem/pipeline/*)
#include <qbuem/pipeline/backpressure_monitor.hpp>
#include <qbuem/pipeline/dynamic_router.hpp>

// Erasure coding
#include <qbuem/buf/simd_erasure.hpp>

// Observability — in-process lifecycle tracing + trace-correlated logging +
// OTLP/JSON span export (off-process, to an OpenTelemetry collector)
#include <qbuem/tracing/lifecycle_tracer.hpp>
#include <qbuem/tracing/trace_logger.hpp>
#include <qbuem/tracing/otlp_exporter.hpp>

// Settings and Secret<T>
#include <qbuem/config/config_manager.hpp>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

namespace qbuem {

/** @brief After how long `App` gives up on a client, in milliseconds. */
struct HttpTimeouts {
  int idle  = 30'000; ///< Without a request.
  int read  = 10'000; ///< For a whole request, from its first byte. The answer is 408.
  int write = 10'000; ///< Without taking any byte of a response.
};

/**
 * @brief Snapshot of application metrics.
 *
 * All counters are atomic; a snapshot is consistent per-field but not
 * globally atomic across fields.
 */
struct Metrics {
  uint64_t requests_total     = 0; ///< Total HTTP requests handled.
  uint64_t errors_total       = 0; ///< Requests that resulted in 4xx/5xx.
  uint64_t active_connections = 0; ///< Currently open connections.
  uint64_t bytes_sent         = 0; ///< Total response bytes written to sockets.
};

/**
 * @brief Main application class of a server.
 */
// App is a cold singleton — constructed once at startup, never on a hot path —
// so its struct padding has no performance impact. Suppress the opt-in padding
// analyzer here (it still guards hot, frequently-allocated structs elsewhere);
// reordering these 13 members across sections would risk constructor init-order
// bugs for zero real benefit.
// NOLINTNEXTLINE(clang-analyzer-optin.performance.Padding)
class App {
public:
  /**
   * @brief Construct a new App object.
   * @param thread_count Number of reactor threads. Defaults to hardware
   * concurrency.
   * @param kind What to wait with, see `make_reactor()`.
   */
  explicit App(size_t thread_count = std::thread::hardware_concurrency(),
               ReactorKind kind = ReactorKind::Default);

  /** @brief `listen()` must have returned. */
  ~App();
  App(const App &) = delete;
  App &operator=(const App &) = delete;

  /** @brief Register a global synchronous middleware. */
  void use(Middleware mw);

  /**
   * @brief Register a middleware for a path and all below it: "/account" also for "/account/orders".
   *
   * It cannot be avoided by writing the path in another way, such as "/%61ccount" or "//ACCOUNT". All middlewares run
   * in the order in which they were registered.
   *
   *   app.use("/account", middleware::bearer_auth(verifier));
   */
  void use(std::string_view path, Middleware mw);

  /**
   * @brief Register a global next()-based async middleware.
   *
   * Calling `co_await next()` inside the middleware executes the rest of the chain.
   * If next() is not called, the chain is halted and false must be co_returned.
   *
   * Example:
   *   app.use_async([](const qbuem::Request& req, qbuem::Response& res,
   *                    qbuem::NextFn next) -> qbuem::Task<bool> {
   *     // Pre-processing logic
   *     co_await next();
   *     // Post-processing logic (after response is finalized)
   *     co_return true;
   *   });
   */
  void use_async(AsyncMiddleware mw);
  /** @brief The same for a path and all below it, see `use()`. */
  void use_async(std::string_view path, AsyncMiddleware mw);

  /**
   * @brief Register a global error handler.
   *
   * Called when a sync handler throws an exception.  If not set, a generic
   * 500 response is sent.  Only one error handler can be registered; the
   * last call to on_error() wins.
   *
   * Example:
   *   app.on_error([](std::exception_ptr ep, const qbuem::Request& req,
   *                   qbuem::Response& res) {
   *     try { std::rethrow_exception(ep); }
   *     catch (const std::runtime_error& e) {
   *       res.status(500)
   *          .header("Content-Type", "application/json")
   *          .body(std::string("{\"error\":\"") + e.what() + "\"}");
   *     }
   *   });
   */
  void on_error(ErrorHandler handler);

  /** @brief Register a GET route. */
  void get(std::string_view path, HandlerVariant handler);
  /// The same with a function, see make_handler().
  template <std::invocable<const Request &, Response &> Fn>
  void get(std::string_view path, Fn &&fn) {
    get(path, make_handler(std::forward<Fn>(fn)));
  }

  /** @brief Register a POST route. */
  void post(std::string_view path, HandlerVariant handler);
  /// The same with a function, see make_handler().
  template <std::invocable<const Request &, Response &> Fn>
  void post(std::string_view path, Fn &&fn) {
    post(path, make_handler(std::forward<Fn>(fn)));
  }

  /** @brief Register a PUT route. */
  void put(std::string_view path, HandlerVariant handler);
  /// The same with a function, see make_handler().
  template <std::invocable<const Request &, Response &> Fn>
  void put(std::string_view path, Fn &&fn) {
    put(path, make_handler(std::forward<Fn>(fn)));
  }

  /**
   * @brief Register a DELETE route.
   * Named del() to avoid collision with the C keyword \c delete.
   */
  void del(std::string_view path, HandlerVariant handler);
  /// The same with a function, see make_handler().
  template <std::invocable<const Request &, Response &> Fn>
  void del(std::string_view path, Fn &&fn) {
    del(path, make_handler(std::forward<Fn>(fn)));
  }

  /** @brief Register a PATCH route. */
  void patch(std::string_view path, HandlerVariant handler);
  /// The same with a function, see make_handler().
  template <std::invocable<const Request &, Response &> Fn>
  void patch(std::string_view path, Fn &&fn) {
    patch(path, make_handler(std::forward<Fn>(fn)));
  }

  /**
   * @brief Register a HEAD route.
   *
   * If no explicit HEAD handler is registered but a GET handler exists for the
   * same path, the server automatically serves HEAD using the GET handler and strips
   * the response body before sending.
   */
  void head(std::string_view path, HandlerVariant handler);
  /// The same with a function, see make_handler().
  template <std::invocable<const Request &, Response &> Fn>
  void head(std::string_view path, Fn &&fn) {
    head(path, make_handler(std::forward<Fn>(fn)));
  }

  /**
   * @brief Register an OPTIONS route (CORS preflight etc.).
   */
  void options(std::string_view path, HandlerVariant handler);
  /// The same with a function, see make_handler().
  template <std::invocable<const Request &, Response &> Fn>
  void options(std::string_view path, Fn &&fn) {
    options(path, make_handler(std::forward<Fn>(fn)));
  }

  /**
   * @brief Register a handler that reads the body with `co_await req.read()` while it arrives.
   *
   * For uploads of any size and streams of messages: `set_max_body_size()` does not apply. The
   * client may be silent for as long as the idle timeout. If the handler returns without having
   * read everything, an HTTP/1 connection is closed after the response.
   */
  void stream(Method method, std::string_view path, AsyncHandler handler);

  /**
   * @brief Serve static files from a filesystem directory.
   *
   * Registers a GET handler that serves all files under @p url_prefix by
   * mapping the request path suffix to a file inside @p root_dir.
   *
   * Features:
   *   - MIME type auto-detection from file extension
   *   - Strong ETag (size, time of the last change, inode) and Last-Modified → 304
   *   - Names are decoded: /static/my%20file.txt is "my file.txt"
   *   - Paths with a part "..", in any spelling, are refused. Symbolic links are followed.
   *   - Names that begin with a dot, such as .env and .git, are not found, except /.well-known/.
   *
   * Example:
   *   app.serve_static("/static", "./public");
   *   // GET /static/js/app.js → reads ./public/js/app.js
   *
   * @param url_prefix  URL path prefix, e.g., "/static".
   * @param root_dir    Filesystem root directory, e.g., "./public".
   */
  void serve_static(std::string_view url_prefix, std::string_view root_dir);

  /**
   * @brief Register a high-level WebSocket endpoint on this App.
   *
   * Serves WebSocket on the **same port** as the HTTP routes — no hand-wiring of
   * the upgrade handshake. When a request to @p path carries `Upgrade: websocket`,
   * the connection is upgraded and driven by a non-blocking `WsServer`
   * (`WsConnection` lifecycle: `on_open` / `on_message` / `on_close` / `on_error`,
   * back-pressured `send_text`/`send_binary`, heartbeat, fragmentation reassembly).
   *
   * @code
   * app.ws("/ws", {
   *   .on_open    = [](auto conn){ conn->send_text("welcome"); },
   *   .on_message = [](auto conn, qbuem::WsMessage m){ conn->send_text(m.text()); },
   *   .on_close   = [](auto conn, uint16_t code){ },
   * });
   * @endcode
   *
   * @note **Threading model.** App is multi-reactor (one per core).
   *   Each WS connection is served on the reactor thread that accepted it, and
   *   each reactor owns its own `WsServer` instance for the route — so callbacks
   *   are race-free, but rooms/broadcast are **per-reactor**. For whole-server
   *   broadcast across all connections, run the App single-reactor
   *   (`App{1}`) or use a standalone `WsServer` directly. Per-connection
   *   send and typed per-connection context are not exposed here — use a
   *   standalone `WsServer<Ctx>` when you need those.
   * @note Must be called before `listen()`.
   *
   * @param path     Exact request path to upgrade (e.g. "/ws").
   * @param handlers Lifecycle callbacks (default per-connection context).
   */
  void ws(std::string_view path, WsHandlers<> handlers);

  /**
   * @brief Register a built-in health check endpoint.
   *
   * Responds with HTTP 200 and `{"status":"ok"}` (Content-Type: application/json).
   * Defaults to GET /health if no path is given.
   *
   * Example: app.health_check();           // GET /health
   *          app.health_check("/_ping");    // GET /_ping
   */
  void health_check(std::string_view path = "/health");

  /**
   * @brief Register a detailed health check endpoint.
   *
   * Returns JSON with active connections and uptime:
   *   {"status":"ok","connections":N,"uptime_s":T,"requests_total":N}
   *
   * @param path  URL path (default: "/health/detail").
   */
  void health_check_detailed(std::string_view path = "/health/detail");

  /**
   * @brief Register a Kubernetes liveness probe endpoint.
   *
   * Returns 200 while the process is alive (always succeeds unless killed).
   * Kubernetes uses this to decide whether to restart the container.
   *
   * @param path  URL path (default: "/live").
   */
  void liveness_endpoint(std::string_view path = "/live");

  /**
   * @brief Register a Kubernetes readiness probe endpoint.
   *
   * Returns 200 when the server is ready to accept traffic, 503 during drain.
   * Kubernetes stops routing traffic to the pod when this returns non-2xx.
   *
   * @param path  URL path (default: "/ready").
   */
  void readiness_endpoint(std::string_view path = "/ready");

  /**
   * @brief Set a custom access-log callback.
   *
   * Called after each response is sent (from the reactor thread — keep it fast
   * or hand off to a ring buffer).
   *
   * Parameters: method, path, HTTP status code, duration in microseconds.
   *
   * Example:
   *   app.set_access_logger([](std::string_view method, std::string_view path,
   *                            int status, long us) {
   *     if (status >= 500) failures.add(method, path, us);
   *   });
   */
  void set_access_logger(
      std::function<void(std::string_view method, std::string_view path,
                         int status, long duration_us)> fn);

  /**
   * @brief Write a line for every request to stderr:
   *        `[2026-01-31T23:59:59.123Z] GET /path 200 57µs`
   *
   * A thread of its own does that, see `AsyncLogger`: the reactors never wait for stderr.
   */
  void enable_access_log();

  /** @brief The same with a JSON object per line: `ts`, `method`, `path`, `status`, `duration_us`. */
  void enable_json_log();

  /** @brief What a structured logger receives: a request, the client's address and the ids it has sent. */
  using StructuredLogRecord = AccessRecord;

  /**
   * @brief Set a structured access logger.
   *
   * Called after each response is sent.  All fields in StructuredLogRecord
   * are populated from the request/response context.
   *
   * Example:
   *   app.set_structured_logger([](const qbuem::App::StructuredLogRecord& r) {
   *     if (r.duration_us > 10'000) slow.add(r.path, r.trace_id);
   *   });
   */
  void set_structured_logger(
      std::function<void(const StructuredLogRecord &)> fn);

  /**
   * @brief Like enable_json_log(), and with `remote_addr`, `request_id` and `trace_id` where there
   *        are any.
   */
  void enable_structured_log();

  /**
   * @brief Set maximum number of concurrent connections.
   *
   * When the limit is reached, new connections are accepted and immediately
   * closed after sending a 503 Service Unavailable response with a
   * Retry-After: 1 header.
   *
   * Default: 0 (unlimited).
   *
   * @param max  Maximum simultaneous open connections.
   */
  void set_max_connections(uint64_t max);

  /** @brief Largest request body; beyond it the answer is 413. Default: 1 MiB. Set before `listen()`. */
  void set_max_body_size(size_t bytes) noexcept { max_body_size_ = bytes; }

  /**
   * @brief Whether connections that begin with the HTTP/2 preface are served. Default: yes.
   *
   * Without TLS a client has to know ("prior knowledge", `curl --http2-prior-knowledge`). With it
   * the proxy in front chooses. Routes, middlewares and responses are the same as for HTTP/1.
   */
  void set_http2(bool on) noexcept { http2_ = on; }

  /** @brief Change the timeouts. Before `listen()`. */
  void set_timeouts(const HttpTimeouts &t) noexcept { timeouts_ = t; }

  /**
   * @brief Whether `listen()` takes over SIGTERM and SIGINT while it runs. Default: yes.
   *
   * The first signal calls `stop()`, the second ends the server without waiting.
   */
  void set_signal_handling(bool on) noexcept { handle_signals_ = on; }

  /**
   * @brief Whether other servers may be at the same TCP port. Default: no, and `listen()` gives `address_in_use`.
   *
   * For a new version that begins before the old one ends: both need this. Linux spreads the connections over them,
   * and lets only programs of the same user in. macOS gives all connections to one of them. Before `listen()`.
   */
  void set_port_sharing(bool on) noexcept { shares_port_ = on; }

  /** @brief The TCP port, while `listen()` listens, otherwise 0. Of interest with `listen(0)`. */
  [[nodiscard]] uint16_t port() const noexcept { return port_.load(std::memory_order_acquire); }

  /**
   * @brief Register a GET /metrics endpoint returning a text snapshot.
   *
   * Returns Prometheus-compatible plain-text exposition:
   *   qbuem_requests_total N
   *   qbuem_errors_total N
   *   qbuem_active_connections N
   *   qbuem_bytes_sent N
   *
   * @param path  URL path (default: "/metrics").
   */
  void metrics_endpoint(std::string_view path = "/metrics");

  /** @brief Return a snapshot of current application metrics. */
  [[nodiscard]] Metrics snapshot_metrics() const;

  /**
   * @brief Start listening on a port (blocks until stop() is called).
   *
   * Linux: every thread has its own socket (SO_REUSEPORT), and the kernel spreads the connections. Elsewhere one
   * thread accepts, and gives them to all in turn.
   * If another server is at this port the error is `address_in_use`, see `set_port_sharing()`.
   * SIGTERM and SIGINT call `stop()`, see `set_signal_handling()`.
   *
   * @param port   TCP port to bind, 0 to have one chosen: see `port()`.
   * @param ipv6   true: IPv6 and IPv4. An error if the machine has no IPv6. false: only IPv4.
   */
  [[nodiscard]] Result<void> listen(int port, bool ipv6 = false);

  /**
   * @brief Listen on a Unix Domain Socket path (AF_UNIX SOCK_STREAM).
   *
   * Useful for local IPC (reverse proxy, containers) without TCP overhead.
   * The file is removed at the end. If there is one that nobody listens to any more it is replaced;
   * if another server does, or it is no socket, the error is `address_in_use`.
   *
   * Example:
   *   app.listen_unix("/tmp/myapp.sock");
   *
   * @param path  Filesystem path for the Unix socket (max ~104 chars, OS limit).
   */
  [[nodiscard]] Result<void> listen_unix(std::string_view path);

  /**
   * @brief Request graceful shutdown (drain mode).
   *
   * Returns at once; `listen()` returns when it is done. From any thread, also from a handler,
   * but not from a signal handler: `listen()` has its own.
   *
   *   1. The readiness probe answers 503, and no more connections are accepted.
   *   2. Connections without a request are closed, the others after their response. WebSockets
   *      get a Close frame.
   *   3. When all are closed, or after @p drain_timeout_ms, the threads end.
   *
   * A handler that is still suspended then is abandoned: it never goes on, and its memory is
   * not freed, because what it waits for may refer to it. (Unless there is another `listen()`: then
   * it does go on.) One that waits for long, such as for events, should end when `stopping()` says so.
   *
   * Between two calls of `listen()`, or before the first, it is for the next one, which returns at once.
   *
   * @param drain_timeout_ms Longest time to wait. 0: do not wait at all.
   */
  void stop(int drain_timeout_ms = 5000);

  /**
   * @brief Tells handlers that wait for long that the server is about to end.
   *
   *     while (auto event = co_await with_stop(events->recv(), app.stopping())) { ... }
   *
   * Requested by `stop()` and by the first signal. Ask in each request: after `stop()`, the next
   * `listen()` has another one. From any thread.
   */
  [[nodiscard]] std::stop_token stopping() const {
    const std::scoped_lock lock(stopping_mutex_);
    return stopping_.get_token();
  }

  /// `Reactor::set_busy_poll()` for all threads: lower latency for CPUs that are always busy.
  void set_busy_poll(std::chrono::nanoseconds limit) noexcept { dispatcher_.set_busy_poll(limit); }
  /// `Dispatcher::set_realtime()` for its threads, before `listen()`: low latency also on a machine that is busy otherwise.
  void set_realtime(const RealTime &need) noexcept { dispatcher_.set_realtime(need); }

  // ── Internal atomic counters (updated by reactor threads) ────────────────
  // Placed on separate 64-byte cache lines to prevent false sharing across cores.
  /// Bytes between the counters.
  static constexpr size_t kCacheLine = 64;
  /// For the App itself.
  alignas(kCacheLine) std::atomic<uint64_t> cnt_requests_{0};
  /// For the App itself.
  alignas(kCacheLine) std::atomic<uint64_t> cnt_errors_{0};
  /// For the App itself.
  alignas(kCacheLine) std::atomic<uint64_t> cnt_active_{0};
  /// For the App itself.
  alignas(kCacheLine) std::atomic<uint64_t> cnt_bytes_sent_{0};

private:
  friend class StackController;
  struct Worker; // what one thread has, see src/http/server.cpp

  void begin_run();
  void end_run();
  void forget_stop_in_advance();
  Result<void> serve(const std::vector<int> &listen_fds, const std::string &where);
  Result<void> serve_until_stopped(size_t sockets, const std::string &where, std::vector<int> &signals);
  void ask_to_drain(uint64_t run, int drain_timeout_ms);
  void one_less_alive();

  // The dispatcher runs what is still posted when it is destroyed, so it goes first.
  std::vector<std::unique_ptr<Worker>> workers_;
  std::atomic<uint64_t> run_{1};   // the number of this listen(), or of the next if there is none now
  std::atomic<uint64_t> alive_{0}; // connections, and threads that still accept
  Dispatcher dispatcher_;
  Router     router_;

  // Registered with ws(). Each thread has its own WsServer for each of them.
  std::unordered_map<std::string, WsHandlers<>> ws_routes_;

  // Access logger callback (null = disabled).
  std::function<void(std::string_view, std::string_view, int, long)> logger_;

  // Structured logger callback (null = disabled). Takes priority over logger_.
  std::function<void(const StructuredLogRecord &)> structured_logger_;

  // Error handler callback (null = default 500 response).
  ErrorHandler error_handler_;

  // Drain flag: set on SIGTERM/SIGINT; readiness probe returns 503 when true.
  std::atomic<bool> draining_{false};

  mutable std::mutex stopping_mutex_; // for the next three
  std::stop_source stopping_;         // listen() replaces it
  uint64_t stopped_run_ = 0;          // the last that stop() was for
  bool ending_ = false;               // the threads have ended, but listen() has not returned

  // Max concurrent connections (0 = unlimited).
  std::atomic<uint64_t> max_connections_{0};

  size_t max_body_size_ = HttpParser::MAX_BODY_SIZE;
  bool http2_ = true;
  HttpTimeouts timeouts_;
  bool handle_signals_ = true;
  bool shares_port_ = false;
  std::function<void()> on_signal_; // instead of stop(), for StackController
  std::atomic<uint16_t> port_{0};
  int stop_timer_ = -1;            // of the first thread

  // Server start time (set on listen()/listen_unix()).
  std::chrono::steady_clock::time_point start_time_{std::chrono::steady_clock::now()};
};

// ─── StackController ─────────────────────────────────────────────────────────
/**
 * @brief Global lifecycle controller for the program.
 *
 * StackController owns one or more App instances and provides centralized
 * startup, graceful shutdown, and signal handling.
 *
 * Usage:
 *   StackController ctrl;
 *   ctrl.add(app1, 8080);
 *   ctrl.add(app2, 8081);
 *   ctrl.run();           // blocks; handles SIGTERM/SIGINT automatically
 */
class StackController {
public:
  StackController() = default;
  ~StackController() = default;

  StackController(const StackController &) = delete;
  StackController &operator=(const StackController &) = delete;

  /**
   * @brief Register an App to listen on a port.
   *
   * @param app   Reference to the App (must outlive StackController::run()).
   * @param port  TCP port to bind.
   * @param ipv6  Enable IPv6 dual-stack.
   */
  void add(App &app, int port, bool ipv6 = false);

  /**
   * @brief Start all registered apps and block until all are stopped.
   *
   * Each App listens on its port in a thread of its own. SIGTERM and SIGINT call `stop()`, unless all the
   * Apps have `set_signal_handling(false)`. Can be called again afterwards.
   * @returns The first error of an App that cannot listen. The others are stopped then.
   */
  Result<void> run();

  /**
   * @brief Request graceful shutdown of all apps.
   *
   * From any thread, but not from a signal handler: `run()` has its own. Before `run()`, that returns at once.
   */
  void stop();

private:
  struct Entry {
    App *app = nullptr;
    int  port = 0;
    bool ipv6 = false;
    bool ended = false; ///< In this run().
  };

  std::vector<Entry> entries_;
  std::mutex         mutex_; ///< For `ended` and the next one.
  bool               stopping_ = false;
};

} // namespace qbuem
