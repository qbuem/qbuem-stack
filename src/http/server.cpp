// The HTTP/1.x server behind qbuem::App: listening, connections, shutdown.
//
// One coroutine per connection reads a request, runs its handler and writes the response, so
// requests of a connection are answered in order and nothing ever blocks the thread. Buffers and
// the Request and Response objects belong to an Exchange, which a connection borrows from its
// thread while there is something to do: an idle connection costs its coroutine and a timer.

#include <qbuem/qbuem_stack.hpp>

#include <qbuem/core/awaiters.hpp>
#include <qbuem/http/parser.hpp>

#include <algorithm>
#include <arpa/inet.h>
#include <array>
#include <cerrno>
#include <charconv>
#include <csignal>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <iostream>
#include <limits>
#include <memory>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <optional>
#include <string>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <unistd.h>
#include <utility>
#include <variant>
#include <vector>
#ifdef __linux__
#include <sys/sendfile.h>
#endif

namespace qbuem {

namespace {

constexpr size_t kFirstBuffer = 16 * 1024;
constexpr size_t kKeepBuffer = 64 * 1024;  // larger ones are freed after use
constexpr size_t kKeepExchanges = 64;      // per thread
constexpr size_t kCopyBody = 16 * 1024;    // up to this a body is sent in one piece with the header
constexpr size_t kFlushAt = 64 * 1024;     // answers to pipelined requests are sent together

constexpr int64_t kNever = std::numeric_limits<int64_t>::max();

int64_t coarse_ms() noexcept {
  timespec t{};
#if defined(__linux__)
  clock_gettime(CLOCK_MONOTONIC_COARSE, &t);
#elif defined(__APPLE__)
  clock_gettime(CLOCK_MONOTONIC_RAW_APPROX, &t);
#else
  clock_gettime(CLOCK_MONOTONIC, &t);
#endif
  return static_cast<int64_t>(t.tv_sec) * 1000 + t.tv_nsec / 1'000'000;
}

std::error_code last_error() noexcept { return {errno, std::system_category()}; }

class InputBuffer {
public:
  [[nodiscard]] std::string_view data() const noexcept { return {bytes_.get() + begin_, end_ - begin_}; }
  [[nodiscard]] bool empty() const noexcept { return begin_ == end_; }
  [[nodiscard]] size_t capacity() const noexcept { return capacity_; }
  [[nodiscard]] size_t room() const noexcept { return capacity_ - end_; }
  [[nodiscard]] char *tail() noexcept { return bytes_.get() + end_; }
  void filled(size_t n) noexcept { end_ += n; }

  void consume(size_t n) noexcept {
    begin_ += n;
    if (begin_ == end_) begin_ = end_ = 0;
  }

  /// Make room to read into. Moves the bytes: views into them end here.
  void reserve() {
    if (room() >= kFirstBuffer / 4) return;
    const size_t used = end_ - begin_;
    const size_t want = std::max(kFirstBuffer, used * 2);
    if (want > capacity_) {
      auto larger = std::make_unique_for_overwrite<char[]>(want); // NOLINT(modernize-avoid-c-arrays)
      if (used != 0) std::memcpy(larger.get(), bytes_.get() + begin_, used);
      bytes_ = std::move(larger);
      capacity_ = want;
    } else {
      std::memmove(bytes_.get(), bytes_.get() + begin_, used);
    }
    begin_ = 0;
    end_ = used;
  }

private:
  std::unique_ptr<char[]> bytes_; // NOLINT(modernize-avoid-c-arrays)
  size_t capacity_ = 0;
  size_t begin_ = 0;
  size_t end_ = 0;
};

class OwnedFd {
public:
  OwnedFd() noexcept = default;
  explicit OwnedFd(int fd) noexcept : fd_(fd) {}
  OwnedFd(OwnedFd &&o) noexcept : fd_(std::exchange(o.fd_, -1)) {}
  OwnedFd &operator=(OwnedFd &&o) noexcept {
    std::swap(fd_, o.fd_);
    return *this;
  }
  OwnedFd(const OwnedFd &) = delete;
  OwnedFd &operator=(const OwnedFd &) = delete;
  ~OwnedFd() {
    if (fd_ >= 0) ::close(fd_);
  }
  [[nodiscard]] int get() const noexcept { return fd_; }
  int release() noexcept { return std::exchange(fd_, -1); }

private:
  int fd_ = -1;
};

/// The bytes of a file that follow the header, if the body is a file.
struct FileBody {
  OwnedFd fd;
  off_t at = 0;
  size_t left = 0;
};

struct Exchange {
  InputBuffer in;
  std::string out;
  HttpParser parser;
  Request req;
  Response res;
};

// `Range: bytes=...` with one range (RFC 9110 §14). Several, or nonsense, mean the whole body.
struct ByteRange {
  enum class Kind : uint8_t { None, Part, Unsatisfiable } kind = Kind::None;
  uint64_t first = 0;
  uint64_t size = 0;
};

ByteRange parse_range(std::string_view header, uint64_t total) noexcept {
  if (header.size() < 6 || !ascii_iequals(header.substr(0, 6), "bytes=")) return {};
  const std::string_view spec = trim_ows(header.substr(6));
  const size_t dash = spec.find('-');
  if (dash == std::string_view::npos) return {};
  const auto number = [](std::string_view s) -> std::optional<uint64_t> {
    uint64_t n = 0;
    const auto [end, ec] = std::from_chars(s.data(), s.data() + s.size(), n);
    if (s.empty() || end != s.data() + s.size() || ec != std::errc{}) return std::nullopt;
    return n;
  };
  const std::string_view from = spec.substr(0, dash);
  const std::string_view to = spec.substr(dash + 1);
  if (from.empty()) { // the last n bytes
    const auto n = number(to);
    if (!n) return {};
    if (*n == 0 || total == 0) return {.kind = ByteRange::Kind::Unsatisfiable};
    const uint64_t size = std::min(*n, total);
    return {.kind = ByteRange::Kind::Part, .first = total - size, .size = size};
  }
  const auto first = number(from);
  const auto last = to.empty() ? std::optional<uint64_t>(std::numeric_limits<uint64_t>::max()) : number(to);
  if (!first || !last || *last < *first) return {};
  if (*first >= total) return {.kind = ByteRange::Kind::Unsatisfiable};
  return {.kind = ByteRange::Kind::Part, .first = *first, .size = std::min(*last, total - 1) - *first + 1};
}

// If-None-Match (RFC 9110 §13.1.2): a list, compared without regard to weakness.
bool etag_matches(std::string_view list, std::string_view etag) noexcept {
  const auto strip = [](std::string_view s) { return s.starts_with("W/") ? s.substr(2) : s; };
  etag = strip(etag);
  while (!list.empty()) {
    const size_t comma = std::min(list.find(','), list.size());
    const std::string_view one = trim_ows(list.substr(0, comma));
    if (one == "*" || strip(one) == etag) return true;
    list.remove_prefix(std::min(comma + 1, list.size()));
  }
  return false;
}

bool climbs_out(std::string_view path) noexcept {
  if (path.find("..") == std::string_view::npos && path.find('%') == std::string_view::npos) return false;
  if (path.find("/../") != std::string_view::npos || path.ends_with("/..")) return true;
  // Percent-encoded dots, alone or next to a plain one.
  for (size_t at = path.find("%2"); at != std::string_view::npos; at = path.find("%2", at + 1)) {
    const std::string_view rest = path.substr(at + 2);
    if (rest.empty() || (rest[0] != 'e' && rest[0] != 'E')) continue;
    const std::string_view after = rest.substr(1);
    if (after.starts_with('.') || (at > 0 && path[at - 1] == '.') || after.starts_with("%2e") ||
        after.starts_with("%2E"))
      return true;
  }
  return false;
}

std::string_view method_name(Method m) noexcept {
  switch (m) {
  case Method::Get: return "GET";
  case Method::Post: return "POST";
  case Method::Put: return "PUT";
  case Method::Delete: return "DELETE";
  case Method::Patch: return "PATCH";
  case Method::Head: return "HEAD";
  case Method::Options: return "OPTIONS";
  default: return "UNKNOWN";
  }
}

/// Turn the exception being handled into a 500. Call from a catch block only.
void fail_response(Response &res, const char *where) {
  try {
    throw;
  } catch (const std::exception &e) {
    std::cerr << "[ERROR] " << where << " exception: " << e.what() << "\n";
  } catch (...) {
    std::cerr << "[ERROR] " << where << " unknown exception\n";
  }
  if (res.is_streamed()) return; // the header is already on the wire
  res.clear();
  res.status(500).body("Internal Server Error");
}

/// Go on in the loop of `reactor`: a handler may have been resumed elsewhere.
struct ContinueOn {
  Reactor *reactor;
  [[nodiscard]] bool await_ready() const noexcept { return Reactor::current() == reactor; }
  void await_suspend(std::coroutine_handle<> h) const {
    reactor->post([h] { h.resume(); });
  }
  void await_resume() const noexcept {}
};

/// One writer, readers anywhere.
struct Counter {
  std::atomic<uint64_t> value{0};
  void add(uint64_t n) noexcept {
    value.store(value.load(std::memory_order_relaxed) + n, std::memory_order_relaxed);
  }
};

struct Peer {
  sockaddr_storage addr{};
  socklen_t size = 0;

  // An IPv4 client of an IPv6 socket is shown as IPv4.
  std::string_view text(std::array<char, INET6_ADDRSTRLEN> &out) const noexcept {
    const void *raw = nullptr;
    int family = addr.ss_family;
    if (family == AF_INET) {
      raw = &reinterpret_cast<const sockaddr_in *>(&addr)->sin_addr;
    } else if (family == AF_INET6) {
      const in6_addr &a = reinterpret_cast<const sockaddr_in6 *>(&addr)->sin6_addr;
      raw = &a;
      if (IN6_IS_ADDR_V4MAPPED(&a)) {
        raw = reinterpret_cast<const char *>(&a) + 12;
        family = AF_INET;
      }
    } else {
      return "unix";
    }
    const char *s = ::inet_ntop(family, raw, out.data(), static_cast<socklen_t>(out.size()));
    return s != nullptr ? s : "";
  }
};

} // namespace

// ─── What a thread has ───────────────────────────────────────────────────────

struct App::Worker {
  struct Connection;

  Worker(App &a, Reactor *r) : app(a), reactor(r) {}

  App &app;
  Reactor *reactor;
  int listen_fd = -1;
  bool draining = false;
  bool share = false; // hand accepted sockets to all threads in turn
  size_t next_thread = 0;
  Connection *connections = nullptr;
  std::vector<std::unique_ptr<Exchange>> spare;
  std::unordered_map<std::string, std::unique_ptr<WsServer<>>> ws;

  alignas(64) Counter requests;
  Counter errors;
  Counter bytes;

  std::unique_ptr<Exchange> borrow() {
    if (spare.empty()) {
      auto x = std::make_unique<Exchange>();
      x->parser = HttpParser(app.max_body_size_);
      return x;
    }
    auto x = std::move(spare.back());
    spare.pop_back();
    return x;
  }

  void give_back(std::unique_ptr<Exchange> x) {
    if (!x || spare.size() >= kKeepExchanges || x->in.capacity() > kKeepBuffer) return;
    if (x->out.capacity() > 2 * kKeepBuffer) return;
    x->in.consume(x->in.data().size());
    x->out.clear();
    x->parser.reset();
    x->res.clear();
    spare.push_back(std::move(x));
  }

  /// "Date: ...\r\n", made once a second.
  std::string_view date() {
    timespec now{};
#ifdef __linux__
    clock_gettime(CLOCK_REALTIME_COARSE, &now);
#else
    now.tv_sec = std::time(nullptr);
#endif
    if (now.tv_sec != date_second_) {
      date_second_ = now.tv_sec;
      std::tm tm{};
      gmtime_r(&now.tv_sec, &tm);
      date_size_ = std::strftime(date_.data(), date_.size(), "Date: %a, %d %b %Y %H:%M:%S GMT\r\n", &tm);
    }
    return {date_.data(), date_size_};
  }

  void accept_all();
  void adopt(int fd, const Peer &peer);
  void refuse(int fd) const;
  void drain();
  void wait_for_websockets();
  void close_connections();
  [[nodiscard]] bool only_handlers_left() const noexcept;

  Task<void> run_handler(const HandlerVariant &handler, Exchange &x);
  void run_sync_handler(const Handler &handler, Exchange &x);
  Task<bool> run_chain(size_t index, const HandlerVariant &handler, Exchange &x);

private:
  time_t date_second_ = -1;
  size_t date_size_ = 0;
  std::array<char, 64> date_{};
};

// ─── A connection ────────────────────────────────────────────────────────────

struct App::Worker::Connection : ResponseStream {
  enum class Phase : uint8_t { Idle, Reading, Handling, Writing };

  Connection(Worker &worker, int socket) noexcept : w(worker), fd(socket), next(worker.connections) {
    if (next != nullptr) next->previous = this;
    w.connections = this;
    w.app.cnt_active_.fetch_add(1, std::memory_order_relaxed);
    w.app.alive_.fetch_add(1, std::memory_order_relaxed);
  }

  ~Connection() {
    if (timer >= 0) (void)w.reactor->unregister_timer(timer);
    if (fd >= 0) {
      (void)w.reactor->unregister_event(fd, EventType::Read);
      ::close(fd);
    }
    w.give_back(std::move(x));
    (next != nullptr ? next->previous : previous) = previous;
    if (previous != nullptr) previous->next = next;
    else w.connections = next;
    w.app.cnt_active_.fetch_sub(1, std::memory_order_relaxed);
    w.app.one_less_alive();
  }

  Connection(const Connection &) = delete;
  Connection &operator=(const Connection &) = delete;

  /// Serve the connection to its end. The coroutine owns itself.
  static Task<void> serve(Worker &worker, int fd, Peer peer) {
    Connection c(worker, fd);
    try {
      auto task = c.loop(peer);
      task.capture_exceptions();
      co_await task;
    } catch (const std::exception &e) { // out of memory, or a handler's doing
      std::cerr << "[ERROR] connection: " << e.what() << "\n";
    }
    if (Reactor::current() != worker.reactor) co_await ContinueOn{worker.reactor};
  }

  Worker &w;
  int fd;
  Phase phase = Phase::Idle;
  bool read_timed_out = false;
  int timer = -1;
  int64_t timer_at = 0;
  int64_t deadline = kNever;
  uint64_t sent = 0;           // bytes written so far
  uint64_t sent_at_check = 0;
  StreamState io;
  Connection *next;
  Connection *previous = nullptr;
  std::unique_ptr<Exchange> x;

private:
  struct ReadOp {
    Connection *c;
    // Memory for the bytes is taken when there are some, not while waiting for them.
    ssize_t operator()(int socket) const {
      const bool borrowed = c->x == nullptr;
      if (borrowed) c->x = c->w.borrow();
      InputBuffer &in = c->x->in;
      in.reserve();
      const ssize_t n = ::recv(socket, in.tail(), std::min(in.room(), c->read_size()), MSG_DONTWAIT);
      if (n > 0) in.filled(static_cast<size_t>(n));
      const int error = errno;
      if (n <= 0 && borrowed) c->w.give_back(std::move(c->x));
      errno = error;
      return n;
    }
  };

  /// What the next read asks for: a shorter one has emptied the socket.
  [[nodiscard]] size_t read_size() const noexcept { return x != nullptr ? x->in.room() : kFirstBuffer; }

  /// Read and forget.
  struct DiscardOp {
    static constexpr size_t kSize = 4096;
    ssize_t operator()(int socket) const noexcept {
      static thread_local std::array<char, kSize> sink;
      return ::recv(socket, sink.data(), sink.size(), MSG_DONTWAIT);
    }
  };

  // ── Deadlines ──────────────────────────────────────────────────────────────
  // One timer per connection. Setting a later deadline only writes it down; the timer finds out
  // when it fires. So a busy connection does not touch the timer wheel.

  void set_deadline(int64_t from_now) {
    deadline = coarse_ms() + from_now;
    if (timer < 0 || deadline < timer_at) start_timer(from_now);
  }

  void start_timer(int64_t from_now) {
    if (timer >= 0) (void)w.reactor->unregister_timer(timer);
    timer_at = coarse_ms() + from_now;
    const auto t = w.reactor->register_timer(static_cast<int>(from_now), [this](int) { on_timer(); });
    timer = t ? *t : -1;
  }

  void on_timer() {
    timer = -1;
    const int64_t now = coarse_ms();
    if (phase == Phase::Handling) return; // the next set_deadline() starts it again
    if (phase == Phase::Writing && sent != sent_at_check) {
      sent_at_check = sent; // slow, but alive
      deadline = now + w.app.timeouts_.write;
    }
    if (now < deadline) {
      start_timer(deadline - now + 1);
      return;
    }
    // The coroutine is waiting for the socket. End that, and it sees the rest.
    read_timed_out = phase == Phase::Reading;
    ::shutdown(fd, read_timed_out ? SHUT_RD : SHUT_RDWR);
  }

  // ── Sending ────────────────────────────────────────────────────────────────

  struct SendOp {
    Connection *c;
    std::string_view head;
    std::string_view body;
    int flags;
    ssize_t operator()(int socket) noexcept {
      while (!head.empty() || !body.empty()) {
        std::array<iovec, 2> parts{iovec{const_cast<char *>(head.data()), head.size()}, // NOLINT
                                   iovec{const_cast<char *>(body.data()), body.size()}}; // NOLINT
        msghdr m{};
        m.msg_iov = head.empty() ? &parts[1] : parts.data();
        m.msg_iovlen = head.empty() || body.empty() ? 1 : 2;
        const ssize_t n = ::sendmsg(socket, &m, MSG_DONTWAIT | detail::kNoSignal | flags);
        if (n < 0) return -1;
        const size_t of_head = std::min(static_cast<size_t>(n), head.size());
        head.remove_prefix(of_head);
        body.remove_prefix(static_cast<size_t>(n) - of_head);
        c->sent += static_cast<uint64_t>(n);
      }
      return 0;
    }
  };

  struct SendFileOp {
    Connection *c;
    FileBody *file;
    ssize_t operator()(int socket) noexcept {
      while (file->left > 0) {
        const size_t want = std::min<size_t>(file->left, 1U << 30U);
#ifdef __linux__
        const ssize_t n = ::sendfile(socket, file->fd.get(), &file->at, want);
        const size_t done = n > 0 ? static_cast<size_t>(n) : 0;
#else
        off_t length = static_cast<off_t>(want);
        ssize_t n = ::sendfile(file->fd.get(), socket, file->at, &length, nullptr, 0);
        const auto done = static_cast<size_t>(length); // also set when it fails with EAGAIN
        file->at += length;
        if (n == 0) n = static_cast<ssize_t>(done);
#endif
        file->left -= done;
        c->sent += done;
        if (n < 0) return -1;
        if (n == 0) { // the file has become shorter: what was announced cannot be sent
          errno = EIO;
          return -1;
        }
      }
      return 0;
    }
  };

  /// Send what `x->out` holds, and `body` after it. In the common case, without a coroutine.
  bool send_now(std::string_view body, int flags, bool &ok) {
    SendOp op{this, x->out, body, flags};
    ssize_t r = 0;
    do r = op(fd);
    while (r < 0 && errno == EINTR);
    if (r < 0 && detail::would_block(errno)) {
      left_head_ = op.head;
      left_body_ = op.body;
      return false;
    }
    ok = r == 0;
    x->out.clear();
    return true;
  }

  Task<bool> send_rest(int flags) {
    phase = Phase::Writing;
    sent_at_check = sent;
    set_deadline(w.app.timeouts_.write);
    const IoResult r = co_await async_try<EventType::Write>(fd, SendOp{this, left_head_, left_body_, flags});
    x->out.clear();
    co_return r.value == 0;
  }

  /// Response::flush(), called by the handler.
  Task<bool> send(std::string_view bytes) override {
    if (Reactor::current() != w.reactor) co_await ContinueOn{w.reactor};
    phase = Phase::Writing;
    sent_at_check = sent;
    set_deadline(w.app.timeouts_.write);
    const IoResult r = co_await async_try<EventType::Write>(fd, SendOp{this, bytes, {}, 0});
    phase = Phase::Handling;
    co_return r.value == 0;
  }

  Task<bool> send_file(FileBody &file) {
    phase = Phase::Writing;
    sent_at_check = sent;
    set_deadline(w.app.timeouts_.write);
    const IoResult r = co_await async_try<EventType::Write>(fd, SendFileOp{this, &file});
    co_return r.value == 0;
  }

  // ── Requests ───────────────────────────────────────────────────────────────

  Task<void> loop(const Peer &peer);
  Task<bool> run_async(const HandlerVariant *handler, bool keep_alive);
  void respond(std::string_view &body, FileBody &file, bool &keep_alive, bool http_1_0);
  void refuse_request(int status);
  void log(std::chrono::steady_clock::time_point start) const;
  bool upgrade(const Peer &peer, size_t size);

  enum class Next : uint8_t { Respond, Run, Close };
  Next start_request(const Peer &peer, std::string_view peer_ip, size_t size, bool &keep_alive,
                     const HandlerVariant *&handler);

  std::string_view left_head_;
  std::string_view left_body_;
};

// Append the response in `x->res` to `x->out`. A body too large to copy is left in `body` or
// `file`.
void App::Worker::Connection::respond(std::string_view &body, FileBody &file, bool &keep_alive, bool http_1_0) {
  const Request &req = x->req;
  Response &res = x->res;
  const bool head = req.method() == Method::Head;
  const bool get = head || req.method() == Method::Get;

  if (res.has_sendfile() && res.may_have_body()) {
    struct stat st{};
    file.fd = OwnedFd(::open(res.get_sendfile_path().c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK));
    if (file.fd.get() < 0 || ::fstat(file.fd.get(), &st) != 0 || !S_ISREG(st.st_mode)) {
      file = FileBody{};
      res.clear();
      res.status(404).body("Not Found");
    } else {
      file.left = static_cast<size_t>(st.st_size); // what is there now, not what it was
    }
  }
  if (!res.chunk_buf().empty() && !res.is_chunked()) res.end_chunks(); // the handler forgot to

  uint64_t total = file.fd.get() >= 0 ? file.left : res.get_body().size();
  std::string_view part = res.get_body();
  const std::string_view etag = res.get_header("ETag");

  if (get && res.status_code() == 200) {
    if (const std::string_view known = req.header("If-None-Match");
        !known.empty() && !etag.empty() && etag_matches(known, etag)) {
      res.status(304);
    } else if (const std::string_view range = req.header("Range");
               !range.empty() && !res.is_chunked() && res.get_header("Content-Encoding").empty()) {
      const std::string_view condition = req.header("If-Range");
      const bool same = condition.empty() || (condition == etag && !etag.starts_with("W/")) ||
                        condition == res.get_header("Last-Modified");
      const ByteRange r = same ? parse_range(range, total) : ByteRange{};
      if (r.kind == ByteRange::Kind::Part) {
        res.status(206).header("Content-Range", "bytes " + std::to_string(r.first) + "-" +
                                                    std::to_string(r.first + r.size - 1) + "/" +
                                                    std::to_string(total));
        file.at = static_cast<off_t>(r.first);
        file.left = file.fd.get() >= 0 ? r.size : 0;
        if (file.fd.get() < 0) part = part.substr(r.first, r.size);
        total = r.size;
      } else if (r.kind == ByteRange::Kind::Unsatisfiable) {
        res.status(416).header("Content-Range", "bytes */" + std::to_string(total));
        res.body("Range Not Satisfiable");
        file = FileBody{};
        part = res.get_body();
        total = part.size();
      }
    }
  }
  if (file.fd.get() >= 0 && res.get_header("Accept-Ranges").empty()) res.header("Accept-Ranges", "bytes");

  std::array<char, 128> buffer; // NOLINT(cppcoreguidelines-pro-type-member-init)
  size_t used = 0;
  const auto extra = [&](std::string_view s) {
    std::memcpy(buffer.data() + used, s.data(), s.size());
    used += s.size();
  };
  if (res.get_header("Date").empty()) extra(w.date());
  if (const std::string_view own = res.get_header("Connection"); !own.empty()) {
    if (header_has_token(own, "close")) keep_alive = false;
  } else if (!keep_alive) {
    extra("Connection: close\r\n");
  } else if (http_1_0) {
    extra("Connection: keep-alive\r\n");
  }
  res.append_header(x->out, static_cast<int64_t>(total), {buffer.data(), used});

  if (head || !res.may_have_body()) {
    file = FileBody{};
  } else if (res.is_chunked()) {
    x->out += res.chunk_buf();
    x->out += res.encode_trailers();
  } else if (file.fd.get() < 0) {
    if (part.size() <= kCopyBody) x->out += part;
    else body = part;
  }
}

void App::Worker::Connection::refuse_request(int status) {
  Response &res = x->res;
  res.clear();
  res.status(status).header("Connection", "close").body(reason_phrase(status));
  res.append_header(x->out, static_cast<int64_t>(res.get_body().size()), w.date());
  x->out += res.get_body();
  w.errors.add(1);
}

void App::Worker::Connection::log(std::chrono::steady_clock::time_point start) const {
  const Request &req = x->req;
  const auto us = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start);
  const int status = x->res.status_code();
  if (w.app.structured_logger_) {
    StructuredLogRecord r;
    r.method = method_name(req.method());
    r.path = req.path();
    r.status = status;
    r.duration_us = us.count();
    r.remote_addr = req.remote_addr();
    r.request_id = req.header("X-Request-Id");
    r.trace_id = req.header("X-B3-TraceId");
    if (r.trace_id.empty()) r.trace_id = req.header("traceparent");
    w.app.structured_logger_(r);
  } else {
    w.app.logger_(method_name(req.method()), req.path(), status, us.count());
  }
}

/// Hand the socket to the WebSocket server of the path. False if this is not such a request.
bool App::Worker::Connection::upgrade(const Peer &peer, size_t size) {
  if (w.ws.empty() || !header_has_token(x->req.header("Upgrade"), "websocket")) return false;
  const auto it = w.ws.find(std::string(x->req.path()));
  if (it == w.ws.end()) return false;
  bool ok = true;
  if (!x->out.empty() && (!send_now({}, 0, ok) || !ok)) return true; // cannot keep the order: close
  (void)w.reactor->unregister_event(fd, EventType::Read);
  (void)it->second->serve_connection(std::exchange(fd, -1), x->req, SocketAddr::from_sockaddr(peer.addr),
                                     x->in.data().substr(size));
  return true;
}

/// Middlewares and handler, if one of them may suspend. False if the connection is to be closed.
Task<bool> App::Worker::Connection::run_async(const HandlerVariant *handler, bool keep_alive) {
  phase = Phase::Handling;
  if (x->req.method() != Method::Head && !x->parser.is_http_1_0()) {
    // The handler may send the header itself, with Response::flush().
    x->res.header("Date", w.date().substr(6, 29)).set_stream(this);
    if (!keep_alive) x->res.header("Connection", "close");
  }
  if (w.app.router_.has_async_middlewares()) (void)co_await w.run_chain(0, *handler, *x);
  else co_await w.run_handler(*handler, *x);
  if (Reactor::current() != w.reactor) co_await ContinueOn{w.reactor};

  Response &res = x->res;
  if (!res.is_streamed()) co_return true;
  if (!res.is_stream_ended() && res.is_stream_open()) co_await res.flush_end();
  w.bytes.add(res.streamed_bytes());
  co_return res.is_stream_ended();
}

/// Everything about a request that cannot suspend. After `Run`, `handler` is still to be run.
App::Worker::Connection::Next
App::Worker::Connection::start_request(const Peer &peer, std::string_view peer_ip, size_t size, bool &keep_alive,
                                       const HandlerVariant *&handler) {
  Request &req = x->req;
  Response &res = x->res;
  req.set_remote_addr(peer_ip);
  res.set_framed(!x->parser.is_http_1_0());
  w.requests.add(1);
  phase = Phase::Handling;

  if (climbs_out(req.path())) {
    refuse_request(400);
    keep_alive = false;
    return Next::Close;
  }
  const std::string_view connection = req.header("Connection");
  keep_alive = !w.draining && !header_has_token(connection, "close") &&
               (!x->parser.is_http_1_0() || header_has_token(connection, "keep-alive"));
  if (!connection.empty() && upgrade(peer, size)) {
    keep_alive = false;
    return Next::Close;
  }

  const Router &router = w.app.router_;
  RouteParams params;
  handler = router.find(req.method(), req.path(), params);
  if (handler == nullptr && req.method() == Method::Head) handler = router.find(Method::Get, req.path(), params);
  if (handler != nullptr)
    for (const auto &[name, value] : params) req.set_param(name, value);

  const bool async = router.has_async_middlewares();
  if (!async) {
    try {
      for (const auto &mw : router.middlewares())
        if (!std::get<Middleware>(mw)(req, res)) return Next::Respond; // its response, then
    } catch (...) {
      fail_response(res, "middleware");
      return Next::Respond;
    }
  }
  if (handler == nullptr) {
    if (const std::string allowed = router.allowed_methods(req.path()); allowed.empty())
      res.status(404).body("Not Found");
    else
      res.status(405).header("Allow", allowed).body("Method Not Allowed");
    return Next::Respond;
  }
  if (async || !std::holds_alternative<Handler>(*handler)) return Next::Run;
  w.run_sync_handler(std::get<Handler>(*handler), *x);
  return Next::Respond;
}

Task<void> App::Worker::Connection::loop(const Peer &peer) {
  std::array<char, INET6_ADDRSTRLEN> address{};
  const std::string_view peer_ip = peer.text(address);
  bool answered_expect = false;
  bool keep_alive = true;
  const auto flush = [this](bool &ok, std::string_view body = {}, int flags = 0) {
    return send_now(body, flags, ok);
  };

  set_deadline(w.app.timeouts_.idle);
  while (keep_alive) {
    // ── Read ─────────────────────────────────────────────────────────────────
    if (x != nullptr) x->in.reserve();
    const auto got = co_await StreamIo<EventType::Read, ReadOp>(fd, ReadOp{this}, read_size(), io);
    if (!got || *got == 0) {
      if (read_timed_out && x != nullptr) {
        refuse_request(408);
        bool ok = false;
        (void)flush(ok);
      }
      co_return;
    }

    // ── Answer all requests that are complete ────────────────────────────────
    while (keep_alive && !x->in.empty()) {
      const auto size = x->parser.parse(x->in.data(), x->req);
      if (!size) {
        refuse_request(x->parser.error_status());
        keep_alive = false;
        break;
      }
      if (*size == 0) {
        if (!answered_expect && x->parser.headers_complete() &&
            ascii_iequals(x->req.header("Expect"), "100-continue")) {
          x->out += "HTTP/1.1 100 Continue\r\n\r\n";
          answered_expect = true;
        }
        break;
      }

      const auto start = w.app.logger_ || w.app.structured_logger_ ? std::chrono::steady_clock::now()
                                                                   : std::chrono::steady_clock::time_point{};
      answered_expect = false;
      const HandlerVariant *handler = nullptr;
      const Next next_step = start_request(peer, peer_ip, *size, keep_alive, handler);
      if (next_step == Next::Close) {
        if (fd < 0) co_return; // it is a WebSocket now
        break;
      }
      if (next_step == Next::Run) {
        // It may take long: what is ready goes out first.
        if (!x->out.empty()) {
          bool ok = true;
          if (!flush(ok)) ok = co_await send_rest(0);
          if (!ok) co_return;
        }
        if (!co_await run_async(handler, keep_alive)) co_return;
      }

      // ── Respond ────────────────────────────────────────────────────────────
      Response &res = x->res;
      if (!res.is_streamed()) {
        std::string_view body;
        FileBody file;
        const size_t before = x->out.size();
        respond(body, file, keep_alive, x->parser.is_http_1_0());
        w.bytes.add(x->out.size() - before + body.size() + file.left);
        if (!body.empty() || file.left > 0) {
#ifdef MSG_MORE
          const int flags = file.left > 0 ? MSG_MORE : 0;
#else
          const int flags = 0;
#endif
          bool ok = true;
          if (!flush(ok, body, flags)) ok = co_await send_rest(flags);
          if (ok && file.left > 0) ok = co_await send_file(file);
          if (!ok) co_return;
        }
      }
      if (res.status_code() >= 400) w.errors.add(1);
      if (w.app.logger_ || w.app.structured_logger_) log(start);

      x->in.consume(*size);
      x->parser.reset();
      res.clear();
      if (x->out.size() >= kFlushAt) {
        bool ok = true;
        if (!flush(ok)) ok = co_await send_rest(0);
        if (!ok) co_return;
      }
    }

    if (!x->out.empty()) {
      bool ok = true;
      if (!flush(ok)) ok = co_await send_rest(0);
      if (!ok) co_return;
    }
    if (!keep_alive || (w.draining && x->in.empty())) break;
    if (x->in.empty()) {
      w.give_back(std::move(x));
      phase = Phase::Idle;
      set_deadline(w.app.timeouts_.idle);
    } else if (phase != Phase::Reading) {
      phase = Phase::Reading;
      set_deadline(w.app.timeouts_.read);
    }
  }

  // Closing with unread input makes the kernel send a reset, which can destroy the response
  // before the client has read it. So say that this was all, and read on for a moment.
  w.give_back(std::move(x));
  ::shutdown(fd, SHUT_WR);
  phase = Phase::Idle;
  set_deadline(1000);
  for (int i = 0; i < 64 && !w.draining; ++i) {
    const auto n = co_await StreamIo<EventType::Read, DiscardOp>(fd, {}, DiscardOp::kSize, io);
    if (!n || *n == 0) break;
  }
}

// ─── Handlers ────────────────────────────────────────────────────────────────

void App::Worker::run_sync_handler(const Handler &handler, Exchange &x) {
  try {
    handler(x.req, x.res);
  } catch (...) {
    if (!app.error_handler_) {
      fail_response(x.res, "handler");
      return;
    }
    x.res.clear();
    try {
      app.error_handler_(std::current_exception(), x.req, x.res);
    } catch (...) {
      fail_response(x.res, "error handler");
    }
  }
}

Task<void> App::Worker::run_handler(const HandlerVariant &handler, Exchange &x) {
  if (const auto *sync = std::get_if<Handler>(&handler)) {
    run_sync_handler(*sync, x);
    co_return;
  }
  std::exception_ptr error;
  try {
    auto task = std::get<AsyncHandler>(handler)(x.req, x.res);
    task.capture_exceptions(); // foreign code: contain it here
    co_await task;
  } catch (...) {
    error = std::current_exception();
    if (!app.error_handler_ || x.res.is_streamed()) fail_response(x.res, "async handler");
  }
  if (error && app.error_handler_ && !x.res.is_streamed()) {
    x.res.clear();
    try {
      app.error_handler_(error, x.req, x.res);
    } catch (...) {
      fail_response(x.res, "error handler");
    }
  }
}

// Runs the middlewares from `index` on, then the handler. False if a middleware has stopped it.
Task<bool> App::Worker::run_chain(size_t index, const HandlerVariant &handler, Exchange &x) {
  const auto &all = app.router_.middlewares();
  for (; index < all.size(); ++index) {
    if (const auto *sync = std::get_if<Middleware>(&all[index])) {
      try {
        if (!(*sync)(x.req, x.res)) co_return false;
      } catch (...) {
        fail_response(x.res, "middleware");
        co_return false;
      }
      continue;
    }
    // next() runs what is left. It is only valid while this middleware runs.
    struct Rest {
      Worker *worker;
      size_t index;
      const HandlerVariant *handler;
      Exchange *x;
    } rest{this, index + 1, &handler, &x};
    try {
      auto task = std::get<AsyncMiddleware>(all[index])(x.req, x.res, [r = &rest]() -> Task<void> {
        return [](const Rest *left) -> Task<void> {
          (void)co_await left->worker->run_chain(left->index, *left->handler, *left->x);
        }(r);
      });
      task.capture_exceptions(); // foreign code: contain it here
      co_return co_await task;
    } catch (...) {
      fail_response(x.res, "async middleware");
    }
    co_return false;
  }
  co_await run_handler(handler, x);
  co_return true;
}

// ─── Accepting ───────────────────────────────────────────────────────────────

void App::Worker::refuse(int fd) const {
  static constexpr std::string_view kAnswer = "HTTP/1.1 503 Service Unavailable\r\n"
                                              "Content-Type: application/json\r\n"
                                              "Retry-After: 1\r\n"
                                              "Content-Length: 32\r\n"
                                              "Connection: close\r\n\r\n"
                                              "{\"error\":\"too many connections\"}";
  (void)!::send(fd, kAnswer.data(), kAnswer.size(), MSG_DONTWAIT | detail::kNoSignal);
  ::close(fd);
}

void App::Worker::accept_all() {
  while (!draining) {
    Peer peer;
    peer.size = sizeof(peer.addr);
#ifdef __linux__
    const int fd = ::accept4(listen_fd, reinterpret_cast<sockaddr *>(&peer.addr), &peer.size,
                             SOCK_NONBLOCK | SOCK_CLOEXEC);
#else
    const int fd = ::accept(listen_fd, reinterpret_cast<sockaddr *>(&peer.addr), &peer.size);
    if (fd >= 0) {
      ::fcntl(fd, F_SETFL, O_NONBLOCK);
      ::fcntl(fd, F_SETFD, FD_CLOEXEC);
    }
#endif
    if (fd < 0) {
      if (errno == EINTR || errno == ECONNABORTED || errno == EPROTO) continue;
      if (detail::would_block(errno)) return;
      // Out of descriptors or memory. The clients stay in the queue, and nobody would tell us
      // about them again: look for ourselves.
      std::cerr << "[ERROR] accept: " << std::strerror(errno) << "\n";
      (void)reactor->register_timer(100, [this](int) { accept_all(); });
      return;
    }
    const uint64_t limit = app.max_connections_.load(std::memory_order_relaxed);
    if (limit > 0 && app.cnt_active_.load(std::memory_order_relaxed) >= limit) {
      refuse(fd);
      continue;
    }
    if (share && (next_thread = (next_thread + 1) % app.workers_.size()) != 0) {
      Worker *other = app.workers_[next_thread].get();
      other->reactor->post([other, fd] { other->adopt(fd, {}); });
      continue;
    }
    adopt(fd, peer);
  }
}

void App::Worker::adopt(int fd, const Peer &peer) {
  if (draining) {
    ::close(fd);
    return;
  }
  auto task = Connection::serve(*this, fd, peer);
  const auto handle = task.handle;
  task.detach();
  handle.resume();
}

// ─── Shutdown ────────────────────────────────────────────────────────────────

// `alive_` counts the connections, and one for every thread that has not begun to drain.
void App::one_less_alive() {
  if (alive_.fetch_sub(1, std::memory_order_acq_rel) == 1) dispatcher_.stop();
}

void App::Worker::drain() {
  if (draining) return;
  draining = true;
  if (listen_fd >= 0) {
    (void)reactor->unregister_event(listen_fd, EventType::Read);
    ::close(std::exchange(listen_fd, -1));
  }
  close_connections();
  for (auto &[path, server] : ws) server->close_all();
  wait_for_websockets();
}

void App::Worker::wait_for_websockets() {
  const bool open = std::ranges::any_of(ws, [](const auto &s) { return s.second->connection_count() > 0; });
  if (open && reactor->register_timer(5, [this](int) { wait_for_websockets(); })) return;
  app.one_less_alive();
}

// End those that wait for a request. The others end after their response.
void App::Worker::close_connections() {
  for (Connection *c = connections; c != nullptr; c = c->next)
    if (c->phase == Connection::Phase::Idle) ::shutdown(c->fd, SHUT_RDWR);
}

bool App::Worker::only_handlers_left() const noexcept {
  for (const Connection *c = connections; c != nullptr; c = c->next)
    if (c->phase != Connection::Phase::Handling) return false;
  return true;
}

void App::stop(int drain_timeout_ms) {
  draining_.store(true, std::memory_order_release);
  if (drain_timeout_ms <= 0) {
    dispatcher_.stop();
    return;
  }
  for (size_t i = 0; i < dispatcher_.thread_count(); ++i)
    dispatcher_.post_to(i, [w = workers_[i].get()] { w->drain(); });
  dispatcher_.post_to(0, [this, drain_timeout_ms] {
    if (stop_timer_ >= 0) return; // the first one counts
    const auto t = workers_[0]->reactor->register_timer(drain_timeout_ms, [this](int) {
      stop_timer_ = -1;
      dispatcher_.stop();
    });
    if (t) stop_timer_ = *t;
    else dispatcher_.stop();
  });
}

// ─── Listening ───────────────────────────────────────────────────────────────

namespace {

Result<int> listen_tcp(uint16_t port, bool ipv6) {
#ifdef __linux__
  OwnedFd fd(::socket(ipv6 ? AF_INET6 : AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
#else
  OwnedFd fd(::socket(ipv6 ? AF_INET6 : AF_INET, SOCK_STREAM, 0));
#endif
  if (fd.get() < 0) return std::unexpected(last_error());
#ifndef __linux__
  ::fcntl(fd.get(), F_SETFL, O_NONBLOCK);
  ::fcntl(fd.get(), F_SETFD, FD_CLOEXEC);
#endif
  const auto set = [&](int level, int name, int value) {
    return ::setsockopt(fd.get(), level, name, &value, sizeof(value));
  };
  set(SOL_SOCKET, SO_REUSEADDR, 1);
  if (set(SOL_SOCKET, SO_REUSEPORT, 1) != 0) return std::unexpected(last_error());
  // Accepted sockets inherit it, which saves a call for each.
  set(IPPROTO_TCP, TCP_NODELAY, 1);
#ifdef __linux__
  set(IPPROTO_TCP, TCP_FASTOPEN, 128);
  set(IPPROTO_TCP, TCP_DEFER_ACCEPT, 5); // a connection is reported with its first bytes
#endif

  sockaddr_storage addr{};
  socklen_t size = 0;
  if (ipv6) {
    set(IPPROTO_IPV6, IPV6_V6ONLY, 0);
    auto &a = reinterpret_cast<sockaddr_in6 &>(addr);
    a.sin6_family = AF_INET6;
    a.sin6_addr = in6addr_any;
    a.sin6_port = htons(port);
    size = sizeof(a);
  } else {
    auto &a = reinterpret_cast<sockaddr_in &>(addr);
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = INADDR_ANY;
    a.sin_port = htons(port);
    size = sizeof(a);
  }
  if (::bind(fd.get(), reinterpret_cast<const sockaddr *>(&addr), size) != 0 ||
      ::listen(fd.get(), SOMAXCONN) != 0)
    return std::unexpected(last_error());
  return fd.release();
}

uint16_t port_of(int fd) noexcept {
  sockaddr_storage a{};
  socklen_t size = sizeof(a);
  if (::getsockname(fd, reinterpret_cast<sockaddr *>(&a), &size) != 0) return 0;
  return ntohs(a.ss_family == AF_INET6 ? reinterpret_cast<const sockaddr_in6 &>(a).sin6_port
                                       : reinterpret_cast<const sockaddr_in &>(a).sin_port);
}

} // namespace

App::App(size_t thread_count, ReactorKind kind) : dispatcher_(thread_count, kind) {
  for (size_t i = 0; i < dispatcher_.thread_count(); ++i)
    workers_.push_back(std::make_unique<Worker>(*this, dispatcher_.get_worker_reactor(static_cast<int>(i))));
}

App::~App() = default;

Result<void> App::listen(int port, bool ipv6) {
  if (port < 0 || port > 65535) return std::unexpected(std::make_error_code(std::errc::invalid_argument));
  std::vector<int> fds;
  for (size_t i = 0; i < dispatcher_.thread_count(); ++i) {
    const auto fd = listen_tcp(static_cast<uint16_t>(port), ipv6);
    if (!fd) {
      for (const int f : fds) ::close(f);
      return std::unexpected(fd.error());
    }
    fds.push_back(*fd);
    port = port_of(*fd); // the kernel's choice for 0 goes for all threads
  }
  port_.store(static_cast<uint16_t>(port), std::memory_order_release);
  std::cout << "qbuem-stack v" << Version::string << " listening on http" << (ipv6 ? "://[::]:" : "://0.0.0.0:")
            << port << " (" << fds.size() << " threads)" << std::endl;
  return serve(fds);
}

Result<void> App::listen_unix(std::string_view path) {
  sockaddr_un addr{};
  addr.sun_family = AF_UNIX;
  if (path.empty() || path.size() >= sizeof(addr.sun_path))
    return std::unexpected(std::make_error_code(std::errc::filename_too_long));
  std::memcpy(addr.sun_path, path.data(), path.size());

  OwnedFd fd(::socket(AF_UNIX, SOCK_STREAM, 0));
  if (fd.get() < 0) return std::unexpected(last_error());
  ::fcntl(fd.get(), F_SETFL, O_NONBLOCK);
  ::fcntl(fd.get(), F_SETFD, FD_CLOEXEC);

  const std::string name(path);
  struct stat st{};
  if (::lstat(name.c_str(), &st) == 0) {
    // Left over from an earlier run. Anything else is not ours to delete.
    if (!S_ISSOCK(st.st_mode)) return std::unexpected(std::make_error_code(std::errc::file_exists));
    ::unlink(name.c_str());
  }
  if (::bind(fd.get(), reinterpret_cast<const sockaddr *>(&addr), sizeof(addr)) != 0 ||
      ::listen(fd.get(), SOMAXCONN) != 0)
    return std::unexpected(last_error());
  std::cout << "qbuem-stack v" << Version::string << " listening on unix:" << name << std::endl;

  // A socket file cannot be bound twice like a port: one thread accepts for all.
  auto r = serve({fd.release()});
  ::unlink(name.c_str());
  return r;
}

Result<void> App::serve(const std::vector<int> &fds) {
  start_time_ = std::chrono::steady_clock::now();
  draining_.store(false, std::memory_order_relaxed);
  // Not every way to write to a socket whose peer is gone has a flag for it: sendfile() has none.
  std::signal(SIGPIPE, SIG_IGN);

  alive_.store(workers_.size(), std::memory_order_relaxed);
  for (size_t i = 0; i < workers_.size(); ++i) {
    Worker &w = *workers_[i];
    w.draining = false;
    w.share = fds.size() < workers_.size();
    w.listen_fd = i < fds.size() ? fds[i] : -1;
    (void)w.date(); // the first conversion of a time reads a file
    for (const auto &[path, handlers] : ws_routes_) w.ws.emplace(path, std::make_unique<WsServer<>>(handlers));
  }
  Reactor *first = workers_.front()->reactor;
  std::vector<int> signals;
  if (handle_signals_) {
    // The first signal lets requests finish. The second does not.
    for (const int s : {SIGTERM, SIGINT})
      if (first->register_signal(s, [this](int) {
            if (draining_.load(std::memory_order_acquire)) dispatcher_.stop();
            else if (on_signal_) on_signal_();
            else stop();
          }))
        signals.push_back(s);
  }

  Result<void> result;
  for (auto &w : workers_) {
    if (w->listen_fd < 0) continue;
    result = w->reactor->register_event(w->listen_fd, EventType::Read, [p = w.get()](int) { p->accept_all(); });
    if (!result) break;
  }
  if (result) dispatcher_.run();

  // The threads have ended. Close what is left; only handlers that still wait for something
  // stay as they are, because what they wait for may yet touch them.
  for (const int s : signals) (void)first->unregister_signal(s);
  if (stop_timer_ >= 0) (void)first->unregister_timer(std::exchange(stop_timer_, -1));
  Reactor *const outer = Reactor::current();
  for (auto &w : workers_) {
    Reactor::set_current(w->reactor);
    w->draining = true;
    if (w->listen_fd >= 0) {
      (void)w->reactor->unregister_event(w->listen_fd, EventType::Read);
      ::close(std::exchange(w->listen_fd, -1));
    }
    w->ws.clear();
    for (int round = 0; round < 100 && !w->only_handlers_left(); ++round) {
      for (auto *c = w->connections; c != nullptr; c = c->next) ::shutdown(c->fd, SHUT_RDWR);
      (void)w->reactor->poll(0);
    }
  }
  Reactor::set_current(outer);
  return result;
}

Metrics App::snapshot_metrics() const {
  Metrics m{cnt_requests_.load(std::memory_order_relaxed), cnt_errors_.load(std::memory_order_relaxed),
            cnt_active_.load(std::memory_order_relaxed), cnt_bytes_sent_.load(std::memory_order_relaxed)};
  for (const auto &w : workers_) {
    m.requests_total += w->requests.value.load(std::memory_order_relaxed);
    m.errors_total += w->errors.value.load(std::memory_order_relaxed);
    m.bytes_sent += w->bytes.value.load(std::memory_order_relaxed);
  }
  return m;
}

} // namespace qbuem
