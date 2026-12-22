#include <qbuem/qbuem_stack.hpp>
#include <qbuem/core/thread.hpp>
#include <qbuem/http/parser.hpp>
#include <qbuem/middleware/static_files.hpp>

#include <arpa/inet.h>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstring>
#include <ctime>
#include <format>
#include <fcntl.h>
#include <poll.h>
#include <iostream>
#include <mutex>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <unistd.h>
#include <variant>

namespace qbuem {

// ─── Date header cache (RFC 7231 §7.1.1.2) ──────────────────────────────────
// Refreshed at most once per second; lock held only on update (rare path).
namespace {

std::atomic<std::time_t> g_date_ts{0};
char                      g_date_buf[48] = {}; // NOLINT(modernize-avoid-c-arrays)
std::mutex                g_date_mu;

// vDSO fast monotonic second — no syscall overhead on Linux (CLOCK_MONOTONIC_COARSE
// is served from the vDSO page without entering kernel mode on glibc 2.17+).
static inline std::time_t fast_now() noexcept {
#ifdef __linux__
  struct timespec ts{};
  clock_gettime(CLOCK_MONOTONIC_COARSE, &ts);
  // Monotonic time gives elapsed seconds; add wall-clock epoch offset cached once.
  // For the Date header we need wall-clock seconds, so fall back to CLOCK_REALTIME_COARSE.
  clock_gettime(CLOCK_REALTIME_COARSE, &ts);
  return static_cast<std::time_t>(ts.tv_sec);
#else
  return std::time(nullptr);
#endif
}

std::string_view cached_http_date() noexcept {
  std::time_t now = fast_now();
  if (g_date_ts.load(std::memory_order_relaxed) != now) {
    std::lock_guard lk(g_date_mu);
    if (g_date_ts.load(std::memory_order_relaxed) != now) {
      std::tm tm{};
      gmtime_r(&now, &tm);
      std::strftime(g_date_buf, sizeof(g_date_buf),
                    "%a, %d %b %Y %H:%M:%S GMT", &tm);
      g_date_ts.store(now, std::memory_order_release);
    }
  }
  return g_date_buf;
}

// ─── wait_writable ────────────────────────────────────────────────────────────
// Accepted client sockets are O_NONBLOCK, so write()/writev()/sendfile() return
// EAGAIN once the socket send buffer fills (slow client + large response). The
// old code treated EAGAIN as a hard error and broke out of the loop → a
// TRUNCATED response (SO_SNDTIMEO does nothing on a non-blocking socket). Wait
// for the socket to drain instead. The common case (response fits the send
// buffer) never hits EAGAIN and never calls this. A fully-stalled client times
// out here once and is dropped, bounding reactor occupancy.
inline constexpr int kWriteStallBudgetMs = 5000;
static bool wait_writable(int fd, int budget_ms) noexcept {
  struct pollfd pfd; // NOLINT(misc-include-cleaner)
  pfd.fd = fd;
  pfd.events = POLLOUT;
  pfd.revents = 0;
  int r = ::poll(&pfd, 1, budget_ms);
  return r > 0 && (pfd.revents & POLLOUT) != 0;
}

// ─── write_all ──────────────────────────────────────────────────────────────
void write_all(int fd, const std::string &data) {
  const char *ptr = data.data();
  ssize_t rem = static_cast<ssize_t>(data.size());
  while (rem > 0) {
    ssize_t n = write(fd, ptr, static_cast<size_t>(rem));
    if (n <= 0) {
      if (n < 0 && errno == EINTR)
        continue;
      if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
        if (wait_writable(fd, kWriteStallBudgetMs)) continue;
      }
      break; // hard error or stalled client → abandon (connection is closed)
    }
    ptr += n;
    rem -= n;
  }
}

// ─── send_file_body ──────────────────────────────────────────────────────────
// Zero-copy file-to-socket transfer using platform sendfile().
#ifdef __linux__
static void send_file_body(int sock_fd, std::string_view path, size_t size) noexcept {
  int file_fd = ::open(path.data(), O_RDONLY | O_CLOEXEC);
  if (file_fd < 0) return;
  off_t offset = 0;
  size_t remaining = size;
  while (remaining > 0) {
    ssize_t n = ::sendfile(sock_fd, file_fd, &offset,
                           std::min(remaining, static_cast<size_t>(0x7fff'ffff)));
    if (n <= 0) {
      if (n < 0 && errno == EINTR) continue;
      if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
        if (wait_writable(sock_fd, kWriteStallBudgetMs)) continue;
      }
      break;
    }
    remaining -= static_cast<size_t>(n);
  }
  ::close(file_fd);
}
#elif defined(__APPLE__)
// macOS sendfile(2) — different signature: off_t *len is both input+output.
static void send_file_body(int sock_fd, std::string_view path, size_t size) noexcept {
  int file_fd = ::open(path.data(), O_RDONLY | O_CLOEXEC);
  if (file_fd < 0) return;
  off_t offset    = 0;
  off_t remaining = static_cast<off_t>(size);
  while (remaining > 0) {
    off_t len = remaining;
    int r = ::sendfile(file_fd, sock_fd, offset, &len, nullptr, 0);
    if (len > 0) { offset += len; remaining -= len; }
    if (r < 0) {
      if (errno == EINTR) continue;
      if (errno == EAGAIN || errno == EWOULDBLOCK) {
        // Wait for the socket to drain instead of busy-spinning on EAGAIN.
        if (wait_writable(sock_fd, kWriteStallBudgetMs)) continue;
      }
      break;
    }
  }
  ::close(file_fd);
}
#endif

// ─── writev_response ─────────────────────────────────────────────────────────
// Send HTTP header + body in a single writev() syscall — no heap concat.
// Falls back to write_all for the body if writev() is short.
void writev_response(int fd, const std::string &hdr, std::string_view body) {
  struct iovec iov[2]; // NOLINT(modernize-avoid-c-arrays)
  iov[0].iov_base = const_cast<char *>(hdr.data());
  iov[0].iov_len  = hdr.size();
  iov[1].iov_base = const_cast<char *>(body.data());
  iov[1].iov_len  = body.size();

  int iov_cnt = body.empty() ? 1 : 2;
  ssize_t total = static_cast<ssize_t>(hdr.size() + body.size());
  ssize_t sent  = 0;
  int     idx   = 0;

  while (sent < total) {
    ssize_t n = writev(fd, iov + idx, iov_cnt - idx);
    if (n <= 0) {
      if (n < 0 && errno == EINTR) continue;
      if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
        if (wait_writable(fd, kWriteStallBudgetMs)) continue;
      }
      break;
    }
    sent += n;
    // Advance iovec pointers for partial writes
    ssize_t remaining = n;
    while (idx < iov_cnt && remaining > 0) {
      if (static_cast<ssize_t>(iov[idx].iov_len) <= remaining) {
        remaining -= static_cast<ssize_t>(iov[idx].iov_len);
        iov[idx].iov_len = 0;
        ++idx;
      } else {
        iov[idx].iov_base = static_cast<char *>(iov[idx].iov_base) + remaining;
        iov[idx].iov_len -= static_cast<size_t>(remaining);
        remaining = 0;
      }
    }
  }
}

// ─── Graceful shutdown ───────────────────────────────────────────────────────
static App *g_app_instance = nullptr;

static void on_shutdown_signal(int) {
  if (g_app_instance != nullptr)
    g_app_instance->stop();
}

// ─── Request backing storage ─────────────────────────────────────────────────
struct RequestStorage {
  std::string raw;          // wire bytes: request line, headers, plain body
  std::string chunked_body; // de-chunked body (Transfer-Encoding: chunked)
  std::unordered_map<std::string, std::string> params; // route :params
};

// ─── Per-connection keep-alive state ────────────────────────────────────────
// ConnCtx is heap-allocated per connection (shared_ptr).
// Hot fields (timer IDs, handled count, sent_100) are grouped first to fit
// within the first cache line (64 B).  The strings (buf, client_ip) are cold
// by comparison and allowed to fall into the second line.
struct ConnCtx {
  // ── Hot fields (accessed on every reactor wakeup) ── ~28 B ──────────────
  int  idle_timer_id  = -1;  // current idle timer (-1 = none)
  int  read_timer_id  = -1;  // per-request read timeout timer (-1 = none)
  int  handled        = 0;   // requests handled on this connection
  bool sent_100       = false; // already sent 100 Continue for current request
  bool busy           = false; // an async handler owns the connection
  bool parked         = false; // read interest dropped while busy
  bool detached       = false; // fd closed or handed off; do not touch it

  // ── Cold fields (written once on accept, read rarely) ────────────────────
  // Bytes received but not yet dispatched. A Request holds string_views into
  // this storage, so a dispatched request takes the whole object with it and the
  // connection continues on a fresh one (see App::serve_connection).
  std::shared_ptr<RequestStorage> rx = std::make_shared<RequestStorage>();
  std::string client_ip;     // remote peer address (dotted-decimal or IPv6)

  static constexpr int MAX_REQUESTS    = 100;
  static constexpr int IDLE_TIMEOUT_MS = 30'000; // 30 s
  // Max time to receive a complete request after the first byte arrives.
  // Closes Slowloris-style attack vectors (very slow header delivery).
  static constexpr int READ_TIMEOUT_MS = 10'000; // 10 s
};

// ─── fail_response ───────────────────────────────────────────────────────────
// Turn the exception being handled into a 500. Call from a catch block only.
static void fail_response(Response &res, const char *where) {
  try { throw; }
  catch (const std::exception &ex) {
    std::cerr << "[ERROR] " << where << " exception: " << ex.what() << "\n";
  } catch (...) {
    std::cerr << "[ERROR] " << where << " unknown exception\n";
  }
  if (res.is_streamed()) return; // the header is already on the wire
  res = Response{};
  res.status(500).body("Internal Server Error");
}

// ─── Async middleware chain runner ───────────────────────────────────────────
// Executes the slice mws[idx..end) as a coroutine with next() semantics.
// req_ptr / res_ptr are shared so each middleware can inspect the response
// after co_await next() returns (post-processing pattern).
// tail() is invoked once all middlewares have run; it executes the route handler
// and finalizes the response.
static Task<bool> run_mw_chain(
    const std::vector<AnyMiddleware> *mws, // pointer to app-owned vector (stable)
    size_t idx,
    std::shared_ptr<Request>  req_ptr,
    std::shared_ptr<Response> res_ptr,
    std::function<Task<void>(std::shared_ptr<Request>, std::shared_ptr<Response>)> tail)
{
  if (idx >= mws->size()) {
    co_await tail(req_ptr, res_ptr);
    co_return true;
  }

  const auto &mw = (*mws)[idx];
  if (std::holds_alternative<Middleware>(mw)) {
    bool proceed = false;
    try { proceed = std::get<Middleware>(mw)(*req_ptr, *res_ptr); }
    catch (...) { fail_response(*res_ptr, "middleware"); }
    if (!proceed) co_return false;
    co_return co_await run_mw_chain(mws, idx + 1, req_ptr, res_ptr, tail);
  } else {
    // AsyncMiddleware: provide next() as a coroutine that runs the rest of chain.
    // Capturing req_ptr/res_ptr by value keeps them alive across suspension.
    NextFn next_fn = [mws, idx, req_ptr, res_ptr, tail]() mutable -> Task<void> {
      co_await run_mw_chain(mws, idx + 1, req_ptr, res_ptr, tail);
    };
    try {
      auto task = std::get<AsyncMiddleware>(mw)(*req_ptr, *res_ptr, next_fn);
      task.capture_exceptions(); // foreign code: contain it here
      co_return co_await task;
    } catch (...) {
      fail_response(*res_ptr, "async middleware");
    }
    co_return false;
  }
}

} // namespace

// ─── App ─────────────────────────────────────────────────────────────────────
App::App(size_t thread_count) : dispatcher_(thread_count) {
  std::cout << "qbuem-stack v" << Version::string << " initializing ("
            << thread_count << " reactor threads)..." << std::endl;
}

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

Metrics App::snapshot_metrics() const {
  return {
      cnt_requests_.load(std::memory_order_relaxed),
      cnt_errors_.load(std::memory_order_relaxed),
      cnt_active_.load(std::memory_order_relaxed),
      cnt_bytes_sent_.load(std::memory_order_relaxed),
  };
}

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

// ─── App lifecycle ────────────────────────────────────────────────────────────

void App::stop(int drain_timeout_ms) {
  // Step 1: enter drain mode → readiness probe returns 503 immediately.
  draining_.store(true, std::memory_order_release);

  // Step 2: close all listen sockets so the kernel stops queueing new SYNs.
  // Reactor callbacks for the listen fds will return EBADF / POLLHUP and
  // auto-remove themselves from the event loop.
  for (int fd : listen_fds_) {
    ::shutdown(fd, SHUT_RDWR);
    ::close(fd);
  }
  listen_fds_.clear();

  if (drain_timeout_ms <= 0) {
    // Immediate shutdown — matches the original behaviour.
    dispatcher_.stop();
    return;
  }

  // Step 3: wait for active connections to drain naturally.
  // Poll with 10 ms granularity; reactors keep running so idle-timers fire.
  auto deadline = std::chrono::steady_clock::now() +
                  std::chrono::milliseconds(drain_timeout_ms);
  while (cnt_active_.load(std::memory_order_acquire) > 0 &&
         std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }

  // Step 4: stop reactor threads regardless of remaining active connections.
  dispatcher_.stop();
}

// ─── make_listen_socket ───────────────────────────────────────────────────────
// Creates, configures, binds and listens a single TCP socket for the given port.
// With SO_REUSEPORT every socket can share the same port; the kernel load-balances
// incoming connections across all sockets without lock contention (accept storm free).
static int make_listen_socket(int port, bool ipv6) noexcept {
  int af = ipv6 ? AF_INET6 : AF_INET;
  int fd  = ::socket(af, SOCK_STREAM, 0);
  if (fd < 0) return -1;

  int opt = 1;
  setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
#ifdef SO_REUSEPORT
  setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &opt, sizeof(opt));
#endif

#if defined(__linux__) && defined(TCP_FASTOPEN)
  int tfo_qlen = 128;
  setsockopt(fd, IPPROTO_TCP, TCP_FASTOPEN, &tfo_qlen, sizeof(tfo_qlen));
#endif

  if (ipv6) {
    int v6only = 0;
    setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &v6only, sizeof(v6only));
  }

#ifdef __linux__
  int defer_secs = 5;
  setsockopt(fd, IPPROTO_TCP, TCP_DEFER_ACCEPT, &defer_secs, sizeof(defer_secs));
#endif

  if (ipv6) {
    struct sockaddr_in6 a{};
    a.sin6_family = AF_INET6;
    a.sin6_addr   = in6addr_any;
    a.sin6_port   = htons(static_cast<uint16_t>(port));
    if (bind(fd, reinterpret_cast<struct sockaddr *>(&a), sizeof(a)) < 0) {
      ::close(fd); return -1;
    }
  } else {
    struct sockaddr_in a{};
    a.sin_family      = AF_INET;
    a.sin_addr.s_addr = INADDR_ANY;
    a.sin_port        = htons(static_cast<uint16_t>(port));
    if (bind(fd, reinterpret_cast<struct sockaddr *>(&a), sizeof(a)) < 0) {
      ::close(fd); return -1;
    }
  }

  if (::listen(fd, 1024) < 0) { ::close(fd); return -1; }
  fcntl(fd, F_SETFL, O_NONBLOCK);
  return fd;
}

// ─── App::serve_connection ───────────────────────────────────────────────────
// HTTP/1.x connection loop shared by the TCP and Unix-socket listeners.
//
// Invariants:
//   - One request is in flight per connection. While an async handler is
//     suspended the fd's read interest is dropped, so pipelined requests wait and
//     responses keep their order, and nothing closes the fd under the handler.
//   - A dispatched request owns its bytes (RequestStorage); later reads never
//     touch memory its string_views point to.
//   - Every close goes through close_conn, which cancels both timers first. A
//     timer that outlived the fd would close whichever connection reused it.
void App::serve_connection(Reactor *reactor, int client_fd,
                           std::string_view peer_ip, WsRouteServers *ws_map) {
  // Per-connection shared state (lives as long as any callback holds it).
  // Custom deleter: decrement active-connection counter when the last
  // reference is released (which happens after all callbacks for this
  // fd are removed from the reactor).
  cnt_active_.fetch_add(1, std::memory_order_relaxed);
  auto ctx = std::shared_ptr<ConnCtx>(new ConnCtx{},
      [this](ConnCtx *c) {
        cnt_active_.fetch_sub(1, std::memory_order_relaxed);
        delete c;
      });
  ctx->client_ip = std::string(peer_ip);

  auto cancel_idle = [ctx, reactor]() {
    if (ctx->idle_timer_id != -1) {
      reactor->unregister_timer(ctx->idle_timer_id);
      ctx->idle_timer_id = -1;
    }
  };
  auto cancel_read_timeout = [ctx, reactor]() {
    if (ctx->read_timer_id != -1) {
      reactor->unregister_timer(ctx->read_timer_id);
      ctx->read_timer_id = -1;
    }
  };
  auto cancel_timers = [cancel_idle, cancel_read_timeout]() {
    cancel_idle();
    cancel_read_timeout();
  };
  auto close_conn = [ctx, cancel_timers, reactor, client_fd]() {
    cancel_timers();
    ctx->detached = true;
    reactor->unregister_event(client_fd, EventType::Read);
    close(client_fd);
  };

  // arm_idle: cancel current idle timer and start a fresh one.
  // All callbacks for a given fd run on the same reactor thread,
  // so there are no data races on ctx.
  auto arm_idle = [ctx, reactor, cancel_idle, close_conn]() {
    cancel_idle();
    auto tres = reactor->register_timer(
        ConnCtx::IDLE_TIMEOUT_MS, [ctx, close_conn](int) {
          ctx->idle_timer_id = -1;
          close_conn();
        });
    if (tres) ctx->idle_timer_id = *tres;
  };

  // arm_read_timeout: start per-request read timer (not reset on partial
  // reads).  Fires if a full request is not received within READ_TIMEOUT_MS.
  auto arm_read_timeout = [ctx, reactor, client_fd, close_conn]() {
    if (ctx->read_timer_id != -1) return; // already armed
    auto tres = reactor->register_timer(
        ConnCtx::READ_TIMEOUT_MS, [ctx, client_fd, close_conn](int) {
          ctx->read_timer_id = -1;
          Response tout;
          tout.status(408)
              .header("Connection", "close")
              .body("Request Timeout");
          write_all(client_fd, tout.serialize());
          close_conn();
        });
    if (tres) ctx->read_timer_id = *tres;
  };

  // (fd, readable): readable = false re-examines already buffered bytes without
  // touching the socket (used when a suspended handler finishes).
  using OnReadable = std::function<void(int, bool)>;

  // Dispatch at most one buffered request. Returns true when the connection is
  // ready for the next one, false when it must wait, was closed or handed off.
  auto serve_one = [this, reactor, ctx, ws_map, arm_idle, arm_read_timeout,
                    cancel_read_timeout, cancel_timers, close_conn](
                       int cfd, const std::shared_ptr<OnReadable> &self) -> bool {
    if (ctx->rx->raw.empty()) {
      arm_idle();
      return false;
    }

    // Re-parse the accumulated buffer from the beginning each time.
    // This is simple and correct for typical request sizes.
    HttpParser parser;
    Request req;
    auto parsed = parser.parse(ctx->rx->raw, req);

    // ── Hard parse error ────────────────────────────────────────────────────
    if (!parsed) [[unlikely]] {
      int status = parser.error_status() != 0 ? parser.error_status() : 400;
      Response err;
      err.status(status)
         .header("Connection", "close")
         .header("Date", cached_http_date())
         .body(status == 413   ? "Payload Too Large"
               : status == 431 ? "Request Header Fields Too Large"
               : status == 501 ? "Not Implemented"
                               : "Bad Request");
      write_all(cfd, err.serialize());
      close_conn();
      return false;
    }

    // ── Incomplete — wait for more data ─────────────────────────────────────
    if (!parser.is_complete()) {
      if (parser.headers_complete() && !ctx->sent_100 &&
          ascii_iequals(req.header("Expect"), "100-continue")) {
        static constexpr char k100[] = // NOLINT(modernize-avoid-c-arrays)
            "HTTP/1.1 100 Continue\r\n\r\n";
        [[maybe_unused]] ssize_t r100 = write(cfd, k100, sizeof(k100) - 1);
        ctx->sent_100 = true;
      }
      arm_read_timeout();
      arm_idle();
      return false;
    }

    // Request is complete.  Cancel read timeout and reset state.
    cancel_read_timeout();
    ctx->sent_100 = false;

    // Record request start time for access log duration.
    auto req_start = std::chrono::steady_clock::now();

    ctx->handled++;
    cnt_requests_.fetch_add(1, std::memory_order_relaxed);

    // ── Path traversal guard ────────────────────────────────────────────────
    {
      std::string_view p = req.path();
      // Check for ../ and common percent-encoded variants
      bool bad = (p.find("/../") != std::string_view::npos ||
                  p.ends_with("/..")                       ||
                  p.find("%2e%2e") != std::string_view::npos ||
                  p.find("%2E%2E") != std::string_view::npos ||
                  p.find("%2e.") != std::string_view::npos  ||
                  p.find(".%2e") != std::string_view::npos);
      if (bad) {
        Response err;
        err.status(400).body("Bad Request");
        err.header("Date", cached_http_date());
        err.header("Connection", "close");
        write_all(cfd, err.serialize());
        close_conn();
        return false;
      }
    }

    // ── WebSocket upgrade (app.ws routes) ───────────────────────
    // If this is an Upgrade: websocket request to a registered ws()
    // path, hand the fd off to this reactor's WsServer for that route.
    // The WsServer performs the 101 handshake and re-registers its own
    // (non-blocking) read callback on this fd — overwriting this HTTP
    // callback. We cancel our timers and return without closing; the
    // ConnCtx deleter then decrements the active count as usual.
    if (ws_map != nullptr && !ws_map->empty()) {
      std::string_view up = req.header("Upgrade");
      bool is_ws = up.size() == 9;
      for (size_t k = 0; is_ws && k < 9; ++k)
        is_ws = std::tolower(static_cast<unsigned char>(up[k])) ==
                "websocket"[k];
      if (is_ws) {
        auto it = ws_map->find(std::string(req.path()));
        if (it != ws_map->end()) {
          cancel_timers();
          // Pin ctx (which owns ctx->rx, the backing store for req's
          // header string_views, incl. Sec-WebSocket-Key/Version) with a
          // local strong ref BEFORE unregister_event. On kqueue/epoll
          // unregister_event destroys THIS read-callback closure
          // synchronously, releasing its captured `ctx` shared_ptr; if
          // that was the last reference, ctx->rx is freed and every
          // string_view in `req` dangles before serve_connection reads
          // them (observed as a spurious 400 on macOS). The local ref
          // keeps ctx->rx alive through the handoff. The copy is
          // load-bearing precisely BECAUSE it is otherwise "unused": its
          // refcount is what pins ctx->rx — hence the NOLINT.
          auto ctx_pin = ctx; // NOLINT(performance-unnecessary-copy-initialization) lifetime pin across unregister_event
          // Cancel App's OWN read registration on this fd BEFORE handing
          // off. The reactor must not keep dispatching this (HTTP) read
          // callback on a fd the WsServer now owns: on io_uring the read
          // poll is oneshot-with-auto-resubmit, so a stale App callback
          // would fire again, read EAGAIN, and close(cfd) out from under
          // the WsServer (EBADF on its first write). serve_connection
          // re-registers its own read; on epoll/kqueue this is a clean
          // unregister-then-register instead of relying on overwrite.
          reactor->unregister_event(cfd, EventType::Read);
          ctx->detached = true;
          (void)it->second->serve_connection(cfd, req);
          return false; // WsServer now owns this fd + its read callback.
        }
      }
    }

    // Hand the received bytes over to this request; anything past it is the
    // start of the next pipelined request. (The WS handoff above reads headers
    // from ctx->rx, so this must come after it.)
    std::shared_ptr<RequestStorage> storage = ctx->rx;
    ctx->rx = std::make_shared<RequestStorage>();
    if (*parsed < storage->raw.size()) ctx->rx->raw.assign(storage->raw, *parsed);
    if (parser.is_chunked()) {
      storage->chunked_body = parser.take_chunked_body();
      req.set_body(storage->chunked_body);
    }

    // Expose the remote peer IP via Request::remote_addr().
    req.set_remote_addr(ctx->client_ip);

    // ── Keep-alive decision ─────────────────────────────────────────────────
    // HTTP/1.1 persists unless told to close; HTTP/1.0 closes unless asked to
    // persist (RFC 9112 §9.3).
    const std::string_view conn_hdr = req.header("Connection");
    const bool wants_keep_alive =
        !header_has_token(conn_hdr, "close") &&
        (!parser.is_http_1_0() || header_has_token(conn_hdr, "keep-alive"));
    const bool keep_alive =
        wants_keep_alive && ctx->handled < ConnCtx::MAX_REQUESTS;

                  // ── send_response: ETag / Range / Cork / write ───────────────
                  // Used by both sync and async paths.  All args by value so it's
                  // safe to capture into a coroutine frame.
                  auto send_response = [this, cfd, keep_alive, handled = ctx->handled,
                                        req_start](const Request &rq,
                                                   Response &r) mutable {
                    // Streaming handlers (Response::flush / SseStream::send_async) have
                    // already written the full chunked response to the socket. Account
                    // for the bytes and skip the normal header/body send entirely.
                    if (r.is_streamed()) {
                      cnt_bytes_sent_.fetch_add(r.streamed_bytes(), std::memory_order_relaxed);
                      return;
                    }
                    auto if_none_match = rq.header("If-None-Match");
                    auto resp_etag     = r.get_header("ETag");
                    if (!if_none_match.empty() && !resp_etag.empty()) {
                      if (if_none_match == "*" || if_none_match == resp_etag) {
                        Response nm;
                        nm.status(304)
                          .header("ETag",       resp_etag)
                          .header("Date",       cached_http_date())
                          .header("Connection", keep_alive ? "keep-alive" : "close");
    #ifdef __linux__
                        { int qa = 1; setsockopt(cfd, IPPROTO_TCP, TCP_QUICKACK, &qa, sizeof(qa)); }
    #endif
                        write_all(cfd, nm.serialize());
                        return;
                      }
                    }

                    auto range_hdr = rq.header("Range");
                    if (!range_hdr.empty() && r.status_code() == 200) {
                      std::string_view body = r.get_body();
                      size_t total = body.size();
                      if (range_hdr.substr(0, 6) == "bytes=") {
                        std::string_view spec = range_hdr.substr(6);
                        size_t dash = spec.find('-');
                        if (dash != std::string_view::npos) {
                          size_t first = 0, last = total - 1;
                          bool ok = true;
                          std::string first_str(spec.substr(0, dash));
                          std::string last_str(spec.substr(dash + 1));
                          try {
                            if (!first_str.empty()) first = std::stoul(first_str);
                            if (!last_str.empty())  last  = std::stoul(last_str);
                            else                    last  = total - 1;
                            if (first > last || first >= total) ok = false;
                            if (last >= total) last = total - 1;
                          } catch (...) { ok = false; }
                          if (ok) {
                            r.status(206)
                             .header("Content-Range",
                                     "bytes " + std::to_string(first) + "-" +
                                     std::to_string(last) + "/" +
                                     std::to_string(total))
                             .header("Accept-Ranges", "bytes")
                             .body(std::string(body.substr(first, last - first + 1)));
                          } else {
                            r.status(416)
                             .header("Content-Range", "bytes */" + std::to_string(total))
                             .body("Range Not Satisfiable");
                          }
                        }
                      }
                    } else if (range_hdr.empty() && r.status_code() == 200) {
                      r.header("Accept-Ranges", "bytes");
                    }

                    r.header("Date", cached_http_date());
                    r.header("Connection", keep_alive ? "keep-alive" : "close");
                    if (keep_alive) {
                      r.header("Keep-Alive",
                                "timeout=30, max=" +
                                    std::to_string(ConnCtx::MAX_REQUESTS - handled));
                    }
    #ifdef __linux__
                    { int cork = 1; setsockopt(cfd, IPPROTO_TCP, TCP_CORK, &cork, sizeof(cork)); }
    #endif
                    std::string hdr = r.serialize_header();
                    size_t bytes    = hdr.size();
                    std::string_view body_view = r.is_chunked() ? r.chunk_buf() : r.get_body();
                    if (r.has_sendfile()) {
                      bytes += r.sendfile_size();
                      write_all(cfd, hdr);
                      send_file_body(cfd, r.get_sendfile_path(), r.sendfile_size());
                    } else {
                      bytes += body_view.size();
                      writev_response(cfd, hdr, body_view);
                    }
                    // Append HTTP Trailers after last chunk (chunked encoding only).
                    if (r.is_chunked() && r.has_trailers()) {
                      std::string tr = r.encode_trailers();
                      bytes += tr.size();
                      write_all(cfd, tr);
                    }
    #ifdef __linux__
                    { int cork = 0; setsockopt(cfd, IPPROTO_TCP, TCP_CORK, &cork, sizeof(cork)); }
                    { int qa   = 1; setsockopt(cfd, IPPROTO_TCP, TCP_QUICKACK, &qa, sizeof(qa)); }
    #endif
                    cnt_bytes_sent_.fetch_add(bytes, std::memory_order_relaxed);
                    int sc = r.status_code();
                    if (sc >= 400) cnt_errors_.fetch_add(1, std::memory_order_relaxed);
                    if (structured_logger_ || logger_) {
                      auto dur = std::chrono::duration_cast<std::chrono::microseconds>(
                          std::chrono::steady_clock::now() - req_start).count();
                      const char *method_str =
                          rq.method() == Method::Get    ? "GET"    :
                          rq.method() == Method::Post   ? "POST"   :
                          rq.method() == Method::Put    ? "PUT"    :
                          rq.method() == Method::Delete ? "DELETE" :
                          rq.method() == Method::Patch  ? "PATCH"  :
                          rq.method() == Method::Head   ? "HEAD"   :
                          rq.method() == Method::Options? "OPTIONS": "UNKNOWN";
                      if (structured_logger_) {
                        StructuredLogRecord rec;
                        rec.method      = method_str;
                        rec.path        = rq.path();
                        rec.status      = sc;
                        rec.duration_us = dur;
                        rec.remote_addr = rq.remote_addr();
                        rec.request_id  = rq.header("X-Request-Id");
                        // Support both B3 tracing and W3C traceparent
                        rec.trace_id    = rq.header("X-B3-TraceId");
                        if (rec.trace_id.empty())
                          rec.trace_id = rq.header("traceparent");
                        structured_logger_(rec);
                      } else if (logger_) {
                        logger_(method_str, rq.path(), sc, dur);
                      }
                    }
                  };

    // ── Route dispatch ──────────────────────────────────────────────────────
    auto &params = storage->params; // Request::param() views point in here
    auto handler = router_.match(req.method(), req.path(), params);

    bool head_fallback = false;
    if (std::holds_alternative<std::monostate>(handler) &&
        req.method() == Method::Head) {
      handler = router_.match(Method::Get, req.path(), params);
      head_fallback = !std::holds_alternative<std::monostate>(handler);
    }
    for (auto const &[key, val] : params) req.set_param(key, val);

    const bool use_async_mw = router_.has_async_middlewares();
    const bool no_route     = std::holds_alternative<std::monostate>(handler);

    // Runs a synchronous handler, mapping exceptions to on_error() / 500.
    auto run_sync_handler = [eh = error_handler_](const Handler &h, const Request &rq,
                                                  Response &rs) {
      try {
        h(rq, rs);
      } catch (...) {
        auto ep = std::current_exception();
        rs = Response{};
        if (eh) {
          try { eh(ep, rq, rs); } catch (...) {}
        } else {
          fail_response(rs, "handler");
        }
      }
    };

    // ── SYNC PATH: also covers 404 / 405 and sync-middleware rejections ─────
    Response res;
    bool done = no_route && use_async_mw; // short-circuit before the coroutine
    if (!use_async_mw) {
      try {
        for (const auto &any_mw : router_.middlewares()) {
          // Safe: has_async_middlewares() is false here.
          if (!std::get<Middleware>(any_mw)(req, res)) {
            done = true;
            break;
          }
        }
      } catch (...) { // must not unwind into the reactor
        fail_response(res, "middleware");
        done = true;
      }
    }
    const bool rejected = done && !use_async_mw;
    if (no_route && !rejected) {
      const int status = router_.path_exists(req.path()) ? 405 : 404;
      res.status(status).body(status == 405 ? "Method Not Allowed" : "Not Found");
      done = true;
    }
    if (!done && !use_async_mw && std::holds_alternative<Handler>(handler)) {
      run_sync_handler(std::get<Handler>(handler), req, res);
      if (head_fallback) res.body("");
      done = true;
    }
    if (done) {
      send_response(req, res);
      if (!keep_alive) close_conn();
      return keep_alive;
    }

    // ── ASYNC PATH: async handler and/or async middlewares ──────────────────
    // finish() ends the request: close, or — if the handler really suspended —
    // take the fd back and serve whatever was pipelined meanwhile.
    auto finish = [ctx, reactor, cfd, keep_alive, close_conn, self]() {
      auto complete = [ctx, reactor, cfd, keep_alive, close_conn, self]() {
        ctx->busy = false;
        if (!keep_alive) { close_conn(); return; }
        if (!ctx->parked) return; // completed inline: the read loop continues
        ctx->parked = false;
        reactor->register_event(cfd, EventType::Read,
                                [self](int fd) { (*self)(fd, true); });
        (*self)(cfd, false);
      };
      // A handler may be resumed on a foreign thread; connection state belongs
      // to the owning reactor.
      if (Reactor::current() == reactor) complete();
      else reactor->post(std::move(complete));
    };

    // Runs the route handler; the innermost step of the middleware chain.
    std::function<Task<void>(std::shared_ptr<Request>, std::shared_ptr<Response>)>
        tail = [handler, head_fallback, cfd, run_sync_handler](
                   std::shared_ptr<Request>  rqp,        // NOLINT(performance-unnecessary-value-param)
                   std::shared_ptr<Response> rsp) -> Task<void> { // NOLINT(performance-unnecessary-value-param)
      if (std::holds_alternative<Handler>(handler)) {
        run_sync_handler(std::get<Handler>(handler), *rqp, *rsp);
      } else {
        rsp->set_stream_fd(cfd); // enable mid-handler streaming (SSE/chunk flush)
        try {
          auto task = std::get<AsyncHandler>(handler)(*rqp, *rsp);
          task.capture_exceptions(); // foreign code: contain it here
          co_await task;
        } catch (...) {
          fail_response(*rsp, "async handler");
        }
      }
      if (head_fallback) rsp->body("");
    };

    // All state is passed by value so the coroutine frame owns it.
    auto run_async = [](const std::vector<AnyMiddleware> *mws, // null = none
                        std::shared_ptr<Request>  rqp,
                        std::shared_ptr<Response> rsp,
                        [[maybe_unused]] std::shared_ptr<RequestStorage> bytes,
                        decltype(tail) run_tail, decltype(send_response) send,
                        decltype(finish) fin) -> Task<void> {
      // A middleware that stops the chain has filled in the response; it is sent
      // below exactly like a handler's.
      if (mws != nullptr) co_await run_mw_chain(mws, 0, rqp, rsp, run_tail);
      else                co_await run_tail(rqp, rsp);
      send(*rqp, *rsp);
      fin();
    };

    ctx->busy = true;
    auto task = run_async(use_async_mw ? &router_.middlewares() : nullptr,
                          std::make_shared<Request>(std::move(req)),
                          std::make_shared<Response>(std::move(res)),
                          std::move(storage), std::move(tail),
                          std::move(send_response), std::move(finish));
    (void)task.resume();
    task.detach();

    if (ctx->busy) {
      ctx->parked = true;
      reactor->unregister_event(cfd, EventType::Read);
      return false;
    }
    return keep_alive;
  };

  auto on_readable = std::make_shared<OnReadable>();
  *on_readable = [ctx, cancel_idle, close_conn, serve_one,
                  weak = std::weak_ptr<OnReadable>(on_readable)](int cfd,
                                                                 bool readable) {
    // Strong reference: closing the connection drops the reactor's copy.
    const auto self = weak.lock();
    if (!readable) {
      while (serve_one(cfd, self)) {}
      return;
    }
    // Drain the socket (edge-triggered reactors report readiness only once),
    // serving between reads so the buffer never outgrows one request.
    for (;;) {
      char tmp[8192]; // NOLINT(modernize-avoid-c-arrays)
      const ssize_t n = read(cfd, tmp, sizeof(tmp));
      if (n < 0 && errno == EINTR) continue;
      if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return;
      if (n <= 0) [[unlikely]] {
        close_conn();
        return;
      }
      ctx->rx->raw.append(tmp, static_cast<size_t>(n));
      cancel_idle(); // activity — serve_one re-arms it when it has to wait
      while (serve_one(cfd, self)) {}
      if (ctx->parked || ctx->detached) return;
    }
  };

  arm_idle(); // start idle timer before the first byte arrives
  reactor->register_event(client_fd, EventType::Read,
                          [on_readable](int fd) { (*on_readable)(fd, true); });
}

// ─── App::listen ─────────────────────────────────────────────────────────────
Result<void> App::listen(int port, bool ipv6) {
  start_time_ = std::chrono::steady_clock::now();
  draining_.store(false, std::memory_order_relaxed);
  // ── SIGTERM / SIGINT → graceful shutdown ──────────────────────────────────
  g_app_instance = this;
  std::signal(SIGTERM, on_shutdown_signal);
  std::signal(SIGINT,  on_shutdown_signal);
  // Writes to a peer-closed socket (HTTP chunk/SSE flush, WS frames) must fail with
  // EPIPE, not kill the process. macOS uses SO_NOSIGPIPE per-socket; Linux needs a
  // global ignore.
  std::signal(SIGPIPE, SIG_IGN);

  // ── SO_REUSEPORT per-reactor listening sockets ────────────────────────────
  // Create one listening socket per reactor thread.  The kernel distributes
  // incoming SYNs across all N sockets without a shared accept lock, eliminating
  // the "accept storm" / "thundering herd" problem seen with a single socket.
  // Each reactor thread calls accept() only on its own dedicated socket, so
  // there is zero inter-thread contention in the accept path.
  size_t N = dispatcher_.thread_count();
  std::vector<int> server_fds;
  server_fds.reserve(N);

  // ── Per-reactor WebSocket servers (shared-nothing) ────────────────────────
  // One WsServer per reactor per ws() route. Each reactor thread only ever
  // touches ws_servers_[its_index], so no locking is needed; a connection
  // accepted on reactor i is served by ws_servers_[i][path].
  if (!ws_routes_.empty()) {
    ws_servers_.clear();
    ws_servers_.resize(N);
    for (size_t i = 0; i < N; ++i)
      for (const auto &[rpath, rhandlers] : ws_routes_)
        ws_servers_[i].emplace(
            rpath, std::make_unique<WsServer<>>(rhandlers));
  }

  for (size_t i = 0; i < N; ++i) {
    int fd = make_listen_socket(port, ipv6);
    if (fd < 0) {
      for (int sfd : server_fds) ::close(sfd);
      return std::unexpected(std::make_error_code(std::errc::address_in_use));
    }
    server_fds.push_back(fd);
  }

  std::cout << "qbuem-stack v" << Version::string
            << " listening on http" << (ipv6 ? "://[::]:" : "://0.0.0.0:")
            << port << " (" << N << " reactors, SO_REUSEPORT)" << std::endl;

  // ── Accept loop — one accept-callback per reactor ─────────────────────────
  for (size_t i = 0; i < N; ++i) {
    auto listen_res = dispatcher_.register_listener_at(
        server_fds[i], i, [this, i](int lfd) {
        Reactor *reactor = Reactor::current();
        // This reactor's WebSocket route → server map (null if no ws() routes).
        auto *ws_map = ws_servers_.empty() ? nullptr : &ws_servers_[i];

        // Accept everything queued: edge-triggered reactors signal only once.
        for (;;) {
          // Drain mode: stop accepting new connections.
          if (draining_.load(std::memory_order_acquire)) return;
          struct sockaddr_storage client_addr{};
          socklen_t client_len = sizeof(client_addr);

          int client_fd =
              accept(lfd, reinterpret_cast<struct sockaddr *>(&client_addr),
                     &client_len);
          if (client_fd == -1) {
            if (errno == EINTR || errno == ECONNABORTED) continue;
            if (errno != EAGAIN && errno != EWOULDBLOCK)
              std::cerr << "[ERROR] accept: " << strerror(errno) << std::endl;
            return;
          }

          // Extract remote peer IP address for use in Request::remote_addr().
          char peer_ip[INET6_ADDRSTRLEN] = {}; // NOLINT(modernize-avoid-c-arrays)
          if (client_addr.ss_family == AF_INET6) {
            const auto *a6 = reinterpret_cast<const struct sockaddr_in6 *>(&client_addr);
            inet_ntop(AF_INET6, &a6->sin6_addr, peer_ip, sizeof(peer_ip));
          } else {
            const auto *a4 = reinterpret_cast<const struct sockaddr_in *>(&client_addr);
            inet_ntop(AF_INET, &a4->sin_addr, peer_ip, sizeof(peer_ip));
          }

          fcntl(client_fd, F_SETFL, O_NONBLOCK);

          // ── Connection limit guard ────────────────────────────────────────
          // If max_connections_ is set and active count has reached the limit,
          // send 503 Service Unavailable and close immediately.
          {
            uint64_t mx = max_connections_.load(std::memory_order_relaxed);
            if (mx > 0 && cnt_active_.load(std::memory_order_relaxed) >= mx) {
              static constexpr std::string_view kOverload =
                  "HTTP/1.1 503 Service Unavailable\r\n"
                  "Content-Type: application/json\r\n"
                  "Retry-After: 1\r\n"
                  "Content-Length: 37\r\n"
                  "Connection: close\r\n\r\n"
                  "{\"error\":\"too many connections\"}    ";
              // best-effort send (ignore partial write — connection closing anyway)
              [[maybe_unused]] auto _ =
                  ::write(client_fd, kOverload.data(), kOverload.size() - 4);
              ::close(client_fd);
              continue;
            }
          }

#ifdef SO_NOSIGPIPE
          // macOS: prevent SIGPIPE on write to closed socket.
          int nosig = 1;
          setsockopt(client_fd, SOL_SOCKET, SO_NOSIGPIPE, &nosig, sizeof(nosig));
#endif

          // Disable Nagle algorithm — send data immediately without waiting to
          // accumulate a full segment.  Critical for request-response latency.
          int nodelay = 1;
          setsockopt(client_fd, IPPROTO_TCP, TCP_NODELAY,
                     &nodelay, sizeof(nodelay));

#ifdef __linux__
          // TCP_QUICKACK: send ACKs immediately instead of waiting for delayed
          // ACK timer (40 ms).  Re-applied each time we write (kernel resets it).
          int quickack = 1;
          setsockopt(client_fd, IPPROTO_TCP, TCP_QUICKACK,
                     &quickack, sizeof(quickack));

#  ifdef SO_BUSY_POLL
          // SO_BUSY_POLL: busy-poll for up to N microseconds before blocking.
          // Reduces per-packet receive latency at the cost of slightly higher CPU
          // usage.  50 µs is a good balance for low-latency HTTP services.
          int busy_poll_us = 50;
          setsockopt(client_fd, SOL_SOCKET, SO_BUSY_POLL,
                     &busy_poll_us, sizeof(busy_poll_us));
#  endif
#endif

          // SO_SNDTIMEO: kernel-enforced write timeout.
          // Prevents slow clients from blocking a reactor thread indefinitely
          // when the send buffer fills up.  5 s is generous for LAN peers.
          {
            struct timeval tv{5, 0}; // 5 seconds
            setsockopt(client_fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
          }

          serve_connection(reactor, client_fd, peer_ip, ws_map);
        }
      }); // register_listener_at

    if (!listen_res) {
      for (int sfd : server_fds) ::close(sfd);
      return std::unexpected(listen_res.error());
    }
  } // for each reactor

  // Store listen fds so stop() can close them for drain mode.
  listen_fds_ = server_fds;

  dispatcher_.run();

  // Close any listen fds that stop() didn't already close.
  for (int sfd : listen_fds_) ::close(sfd);
  listen_fds_.clear();
  return {};
}

// ─── App::listen_unix ─────────────────────────────────────────────────────────

Result<void> App::listen_unix(std::string_view path) {
  // ── SIGTERM / SIGINT → graceful shutdown ──────────────────────────────────
  g_app_instance = this;
  std::signal(SIGTERM, on_shutdown_signal);
  std::signal(SIGINT,  on_shutdown_signal);
  // Writes to a peer-closed socket (HTTP chunk/SSE flush, WS frames) must fail with
  // EPIPE, not kill the process. macOS uses SO_NOSIGPIPE per-socket; Linux needs a
  // global ignore.
  std::signal(SIGPIPE, SIG_IGN);

  // ── Unix domain socket ────────────────────────────────────────────────────
  int server_fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
  if (server_fd == -1)
    return std::unexpected(
        std::make_error_code(std::errc::resource_unavailable_try_again));

  // Remove any stale socket file.
  ::unlink(std::string(path).c_str());

  struct sockaddr_un addr{};
  addr.sun_family = AF_UNIX;
  if (path.size() >= sizeof(addr.sun_path) - 1) {
    close(server_fd);
    return std::unexpected(std::make_error_code(std::errc::filename_too_long));
  }
  std::memcpy(addr.sun_path, path.data(), path.size());
  addr.sun_path[path.size()] = '\0';

  if (::bind(server_fd, reinterpret_cast<struct sockaddr *>(&addr),
             sizeof(addr)) < 0) {
    close(server_fd);
    return std::unexpected(std::make_error_code(std::errc::address_in_use));
  }

  if (::listen(server_fd, SOMAXCONN) < 0) {
    close(server_fd);
    return std::unexpected(std::make_error_code(std::errc::address_in_use));
  }

  fcntl(server_fd, F_SETFL, O_NONBLOCK); // the accept loop runs until EAGAIN

  std::cout << "Draco WAS listening on unix:" << path << "\n";

  std::string sock_path(path);

  // ── Accept loop (same structure as TCP listen, minus TCP socket options) ──
  auto listen_res = dispatcher_.register_listener(
      server_fd, [this](int lfd) {
        Reactor *reactor = Reactor::current();

        // Accept everything queued: edge-triggered reactors signal only once.
        for (;;) {
          // accept() on AF_UNIX — no sockaddr needed for peer address.
          int client_fd = ::accept(lfd, nullptr, nullptr);
          if (client_fd == -1) [[unlikely]] {
            if (errno == EINTR || errno == ECONNABORTED) continue;
            if (errno != EAGAIN && errno != EWOULDBLOCK)
              std::cerr << "[ERROR] accept(unix): " << strerror(errno) << "\n";
            return;
          }

          ::fcntl(client_fd, F_SETFL, O_NONBLOCK);
#ifdef SO_NOSIGPIPE
          int nosig = 1;
          setsockopt(client_fd, SOL_SOCKET, SO_NOSIGPIPE, &nosig, sizeof(nosig));
#endif

          serve_connection(reactor, client_fd, "unix", nullptr);
        }
      });
  if (!listen_res)
    return std::unexpected(listen_res.error());

  dispatcher_.run();

  close(server_fd);
  ::unlink(sock_path.c_str());
  return {};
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
  // Install signal handlers — delegate to stop().
  static StackController *g_ctrl = nullptr;
  g_ctrl = this;
  auto sig_handler = [](int) { if (g_ctrl != nullptr) g_ctrl->stop(); };
  std::signal(SIGTERM, sig_handler);
  std::signal(SIGINT,  sig_handler);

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
