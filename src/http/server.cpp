// The HTTP server behind qbuem::App: listening, connections, shutdown.
//
// HTTP/2 connections begin like the others and go over to App::Worker::Http2 when their first
// bytes are the preface.
//
// One coroutine per connection reads a request, runs its handler and writes the response, so
// requests of a connection are answered in order and nothing ever blocks the thread. Buffers and
// the Request and Response objects belong to an Exchange, which a connection borrows from its
// thread while there is something to do: an idle connection costs its coroutine and a timer.

#include "fields.hpp"

#include <qbuem/core/socket_calls.hpp>
#include <qbuem/qbuem_stack.hpp>
#include <qbuem/net/socket_compat.hpp>

#include <qbuem/core/awaiters.hpp>
#include <qbuem/http/http2.hpp>
#include <qbuem/http/parser.hpp>

#include <algorithm>
#include <arpa/inet.h>
#include <array>
#include <cerrno>
#include <csignal>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <limits>
#include <memory>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <optional>
#include <string>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <unistd.h>
#include <utility>
#include <variant>
#include <vector>
#ifdef __linux__
#include <sys/sendfile.h>
#endif

namespace qbuem {

using namespace http_fields;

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

  void append(std::string_view s) {
    reserve(s.size());
    if (!s.empty()) std::memcpy(tail(), s.data(), s.size());
    filled(s.size());
  }

  /// Make room to read into. Moves the bytes: views into them end here.
  void reserve(size_t wanted = kFirstBuffer / 4) {
    if (room() >= wanted) return;
    const size_t used = end_ - begin_;
    const size_t want = std::max({kFirstBuffer, used * 2, used + wanted});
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

/// What middlewares and handlers get to see.
struct Message {
  Request req;
  Response res;
  WsServer<> *ws = nullptr; ///< The request wants to become a WebSocket of this server.
  bool accepted = false;    ///< The middlewares have let it.
  std::optional<Step<void>> ahead; ///< What is left of middlewares and handler, after run_ahead().
};

struct Exchange : Message {
  InputBuffer in;
  std::string out;
  HttpParser parser;
};

/// The body of an HTTP/1 request whose handler reads it as it arrives.
struct Upload {
  static constexpr size_t kBuffer = 64 * 1024;

  HttpBodyReader reader;
  std::string_view rest;      ///< Received, but not looked at.
  bool expects_100 = false;   ///< The client waits for a word before it sends.
  bool failed = false;        ///< No more will come: a wrong body, a broken connection or a timeout.
  std::unique_ptr<char[]> buffer; // NOLINT(modernize-avoid-c-arrays)
};

/// Turn the exception being handled into a 500. Call from a catch block only.
void fail_response(Response &res, const char *where) {
  try {
    throw;
  } catch (const std::exception &e) {
    std::fprintf(stderr, "[ERROR] %s exception: %s\n", where, e.what());
  } catch (...) {
    std::fprintf(stderr, "[ERROR] %s unknown exception\n", where);
  }
  if (res.is_streamed()) { // the header is already on the wire
    res.set_stream(nullptr); // so break off: a proper end would make it look complete
    return;
  }
  res.clear();
  res.status(500).body("Internal Server Error");
}

/// Go on in the loop of `reactor`: a handler may have been resumed elsewhere.
class ContinueOn : private Reactor::Soon { // without memory: from the other thread there is no way to end well
public:
  explicit ContinueOn(Reactor *r) noexcept : reactor_(r) {}
  [[nodiscard]] bool await_ready() const noexcept { return Reactor::current() == reactor_; }
  void await_suspend(std::coroutine_handle<> h) {
    handle_ = h;
    this->run_ = [](Reactor::Soon *s) { static_cast<ContinueOn *>(s)->handle_.resume(); };
    reactor_->run_soon_from_any(this);
  }
  void await_resume() const noexcept {}

private:
  Reactor *reactor_;
  std::coroutine_handle<> handle_;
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
  struct Http2;
  struct Call;

  Worker(App &a, Reactor *r);
  Worker(const Worker &) = delete;
  Worker &operator=(const Worker &) = delete;
  ~Worker();

  App &app;
  Reactor *reactor;
  int listen_fd = -1;
  bool accepts_later = false; // out of descriptors, or others have waited for long: a timer or `again` looks again
  struct Again : Reactor::Soon {
    explicit Again(Worker *w) noexcept : worker(w) {
      this->run_ = [](Reactor::Soon *s) { static_cast<Again *>(s)->worker->accept_later(); };
    }
    Worker *worker;
  } again{this};
  void accept_later();
  bool draining = false;
  bool share = false; // hand accepted sockets to all threads in turn
  size_t next_thread = 0;
  Connection *connections = nullptr;
  std::vector<std::unique_ptr<Exchange>> spare;
  std::vector<std::unique_ptr<Call>> spare_calls; // the same for HTTP/2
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

  std::unique_ptr<Call> borrow_call();
  void give_back_call(std::unique_ptr<Call> call);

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
  void drain(uint64_t run);
  void wait_for_websockets(uint64_t run);
  void close_connections();
  [[nodiscard]] bool only_handlers_left() const noexcept;

  const HandlerVariant *find_handler(Request &req) const;
  /// Middlewares and handler, as far as they cannot suspend. True if there is an answer, false if
  /// run_all() is needed.
  bool run_now(const HandlerVariant *handler, Message &x);
  /// Everything that may suspend, begun. Nothing is thrown.
  Step<void> run_all(const HandlerVariant *handler, Message &x);
  Step<void> run_handler(const HandlerVariant *handler, Message &x);
  Task<void> finish_handler(Step<void> handler, Message &x);
  /// run_all(). True if there is an answer, false if `x.ahead` has to be awaited for it.
  bool run_ahead(const HandlerVariant *handler, Message &x);
  static Step<void> start_handler(const HandlerVariant &handler, Message &x);
  void handler_failed(Message &x) const;
  void no_handler(Message &x) const;
  void run_sync_handler(const Handler &handler, Message &x);
  Step<bool> run_chain(size_t index, const HandlerVariant *handler, Message &x);

  struct Body {
    std::string_view text; ///< Nothing if it is a file.
    uint64_t size = 0;
  };
  /// Conditional and range requests, files. After this the header of the response is final.
  static Body settle(Message &x, FileBody &file);
  void log(const Message &x, std::chrono::steady_clock::time_point start) const;
  [[nodiscard]] std::chrono::steady_clock::time_point log_start() const {
    return app.logger_ || app.structured_logger_ ? std::chrono::steady_clock::now()
                                                 : std::chrono::steady_clock::time_point{};
  }

private:
  time_t date_second_ = -1;
  size_t date_size_ = 0;
  std::array<char, 64> date_{};
};

// ─── A connection ────────────────────────────────────────────────────────────

struct App::Worker::Connection : ResponseStream, RequestStream {
  enum class Phase : uint8_t { Idle, Reading, Handling, Body, Writing };

  Connection(Worker &worker, int socket) noexcept : w(worker), fd(socket), next(worker.connections) {
    if (next != nullptr) next->previous = this;
    w.connections = this;
    w.app.cnt_active_.fetch_add(1, std::memory_order_relaxed);
    w.app.alive_.fetch_add(1, std::memory_order_relaxed);
  }

  ~Connection() override {
    if (timer >= 0) (void)w.reactor->unregister_timer(timer);
    if (fd >= 0) {
      (void)w.reactor->unregister_event(fd, EventType::Read);
      ::close(fd);
    }
    w.give_back(std::exchange(x, nullptr));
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
      std::fprintf(stderr, "[ERROR] connection: %s\n", e.what());
    }
    if (Reactor::current() != worker.reactor) co_await ContinueOn{worker.reactor};
  }

  Worker &w;
  int fd;
  Phase phase = Phase::Idle;
  bool refused = false; // the request took too long: whatever comes now is ignored
  int timer = -1;
  int64_t timer_at = 0;
  int64_t deadline = kNever;
  uint64_t sent = 0;           // bytes written so far
  uint64_t sent_at_check = 0;
  StreamState io;
  Connection *next;
  Connection *previous = nullptr;
  std::unique_ptr<Exchange> x;
  Http2 *h2 = nullptr;
  std::unique_ptr<Upload> upload;

private:
  friend struct Http2;
  struct ReadOp {
    Connection *c;
    // Memory for the bytes is taken when there are some, not while waiting for them.
    ssize_t operator()(int socket) const {
      const bool borrowed = c->x == nullptr;
      if (borrowed) c->x = c->w.borrow();
      InputBuffer &in = c->x->in;
      in.reserve();
      const ssize_t n = detail::recv_now(socket, in.tail(), std::min(in.room(), c->read_size()));
      if (n > 0) in.filled(static_cast<size_t>(n));
      const int error = errno;
      if (n <= 0 && borrowed) c->w.give_back(std::move(c->x));
      errno = error;
      return n;
    }
  };

  /// What the next read asks for: a shorter one has emptied the socket.
  [[nodiscard]] size_t read_size() const noexcept { return x != nullptr ? x->in.room() : kFirstBuffer; }

  struct ReadBodyOp {
    char *to;
    size_t room;
    ssize_t operator()(int socket) const noexcept { return detail::recv_now(socket, to, room); }
  };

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
    if (!t) detail::shut(fd); // no memory: better no connection than one without a limit
  }

  void on_timer() {
    timer = -1;
    try {
      check_deadline();
    } catch (...) { // no memory, not even to say so. It must not stay without a timer
      detail::report_exception();
      detail::shut(fd);
    }
  }
  void check_deadline() {
    if (h2 != nullptr) {
      h2_tick();
      return;
    }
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
    if (phase == Phase::Body) { // the handler gets to know, and may still answer
      upload->failed = true;
      ::shutdown(fd, SHUT_RD);
      return;
    }
    if (phase == Phase::Reading && !refused) {
      // The coroutine goes on reading, for nothing: closing while the client still sends would
      // make the kernel destroy the answer.
      refused = true;
      refuse_request(408);
      bool ok = false;
      if (!send_now({}, 0, ok)) x->out.clear();
      ::shutdown(fd, SHUT_WR);
      phase = Phase::Idle;
      set_deadline(1000);
      return;
    }
    detail::shut(fd); // the coroutine is waiting for the socket, and sees that
  }

  // ── Sending ────────────────────────────────────────────────────────────────

  struct SendOp {
    Connection *c;
    std::string_view head;
    std::string_view body;
    int flags;
    ssize_t operator()(int socket) noexcept {
      const detail::Stopwatch turn;
      while (!head.empty() || !body.empty()) {
        ssize_t n = 0;
        const int how = MSG_DONTWAIT | detail::kNoSignal | flags;
        if (head.empty() || body.empty()) { // a call that is a little cheaper
          const std::string_view one = head.empty() ? body : head;
          n = detail::send_now(socket, one.data(), std::min(one.size(), detail::kMaxAtOnce), how);
        } else {
          std::array<iovec, 2> parts{iovec{const_cast<char *>(head.data()), head.size()}, // NOLINT
                                     iovec{const_cast<char *>(body.data()), std::min(body.size(), detail::kMaxAtOnce)}}; // NOLINT
          msghdr m{};
          m.msg_iov = parts.data();
          m.msg_iovlen = parts.size();
          n = ::sendmsg(socket, &m, how);
        }
        if (n < 0) return -1;
        const size_t of_head = std::min(static_cast<size_t>(n), head.size());
        head.remove_prefix(of_head);
        body.remove_prefix(static_cast<size_t>(n) - of_head);
        c->sent += static_cast<uint64_t>(n);
        if ((!head.empty() || !body.empty()) && turn.is_over()) return detail::kOthersFirst;
      }
      return 0;
    }
  };

  struct SendFileOp {
    Connection *c;
    FileBody *file;
    ssize_t operator()(int socket) noexcept {
      const detail::Stopwatch turn;
      while (file->left > 0) {
        const size_t want = std::min(file->left, detail::kMaxAtOnce);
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
        if (file->left > 0 && turn.is_over()) return detail::kOthersFirst;
      }
      return 0;
    }
  };

  /// Send what `x->out` holds, and `body` after it. In the common case, without a coroutine.
  bool send_now(std::string_view body, int flags, bool &ok) {
    SendOp op{this, x->out, body, flags};
    ssize_t r = 0;
    do r = op(fd);
    while (r == -1 && errno == EINTR);
    if (r == detail::kOthersFirst || (r < 0 && detail::would_block(errno))) {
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
  Step<bool> send(Part part) override {
    if (Reactor::current() != w.reactor) return send_later(part.bytes);
    SendOp op{this, part.bytes, {}, 0};
    ssize_t r = 0;
    do r = op(fd);
    while (r == -1 && errno == EINTR);
    if (r == detail::kOthersFirst || (r < 0 && detail::would_block(errno))) return send_later(op.head);
    if (r == 0 && detail::io_turn_is_over()) return send_later({}); // a handler that sends without end, to a fast client
    ++detail::t_immediate_io;
    return r == 0;
  }
  Task<bool> send_later(std::string_view bytes) {
    if (Reactor::current() != w.reactor) co_await ContinueOn{w.reactor};
    phase = Phase::Writing;
    sent_at_check = sent;
    set_deadline(w.app.timeouts_.write);
    const IoResult r = co_await async_try<EventType::Write>(fd, SendOp{this, bytes, {}, 0});
    phase = Phase::Handling;
    co_return r.value == 0;
  }

  /// Request::read(), called by a handler that has not waited for the body.
  Step<std::string_view> read() override {
    if (Reactor::current() == w.reactor && !upload->failed && (upload->reader.is_complete() || !detail::io_turn_is_over())) {
      ++detail::t_immediate_io;
      std::string_view part;
      if (upload->reader.next(upload->rest, part) != 0) upload->failed = true;
      else if (!part.empty() || upload->reader.is_complete()) return part;
    }
    return read_later();
  }
  Task<std::string_view> read_later() {
    if (Reactor::current() != w.reactor) co_await ContinueOn{w.reactor};
    else if (detail::io_turn_is_over()) co_await detail::NextTurn{}; // many small parts may have come at once
    Upload &u = *upload;
    while (!u.failed) {
      std::string_view part;
      if (u.reader.next(u.rest, part) != 0) break;
      if (!part.empty() || u.reader.is_complete()) co_return part;

      if (std::exchange(u.expects_100, false) && u.rest.empty() && !x->res.is_streamed()) {
        x->out += "HTTP/1.1 100 Continue\r\n\r\n";
        bool ok = true;
        if (!send_now({}, 0, ok)) ok = co_await send_rest(0);
        if (!ok) break;
      }
      if (u.buffer == nullptr) u.buffer = std::make_unique_for_overwrite<char[]>(Upload::kBuffer); // NOLINT(modernize-avoid-c-arrays)
      const size_t kept = u.rest.size(); // a line that is not complete
      if (kept != 0) std::memmove(u.buffer.get(), u.rest.data(), kept);
      u.rest = {u.buffer.get(), kept};
      phase = Phase::Body;
      set_deadline(w.app.timeouts_.idle);
      const size_t room = Upload::kBuffer - kept;
      const auto got = co_await StreamIo<EventType::Read, ReadBodyOp>(fd, ReadBodyOp{u.buffer.get() + kept, room}, room, io);
      phase = Phase::Handling;
      if (u.failed || !got || *got == 0) break;
      u.rest = {u.buffer.get(), kept + *got};
    }
    u.failed = true;
    co_return {};
  }

  [[nodiscard]] bool is_complete() const noexcept override { return upload == nullptr || upload->reader.is_complete(); }

  Task<bool> send_file(FileBody &file) {
    phase = Phase::Writing;
    sent_at_check = sent;
    set_deadline(w.app.timeouts_.write);
    const IoResult r = co_await async_try<EventType::Write>(fd, SendFileOp{this, &file});
    co_return r.value == 0;
  }

  // ── Requests ───────────────────────────────────────────────────────────────

  Task<void> loop(const Peer &peer);
  void begin_async(bool keep_alive);
  Task<bool> finish_async();
  void respond(std::string_view &body, FileBody &file, bool &keep_alive, bool http_1_0);
  void refuse_request(int status);
  Task<bool> serve_http2(std::string_view peer_ip);
  void h2_tick();
  void start_upload(bool expects_100);
  bool end_upload();
  [[nodiscard]] WsServer<> *wants_websocket() const;
  void upgrade(const Peer &peer, size_t size);

  enum class Next : uint8_t { Respond, Run, Close };
  Next start_request(std::string_view peer_ip, bool &keep_alive, const HandlerVariant *&handler);

  std::string_view left_head_;
  std::string_view left_body_;
};

App::Worker::Body App::Worker::settle(Message &x, FileBody &file) {
  const Request &req = x.req;
  Response &res = x.res;
  const bool get = req.method() == Method::Head || req.method() == Method::Get;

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
  return {.text = file.fd.get() >= 0 ? std::string_view{} : part, .size = total};
}

// Append the response in `x->res` to `x->out`. A body too large to copy is left in `body` or
// `file`.
void App::Worker::Connection::respond(std::string_view &body, FileBody &file, bool &keep_alive, bool http_1_0) {
  Response &res = x->res;
  const bool head = x->req.method() == Method::Head;
  const Body settled = settle(*x, file);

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
  res.append_header(x->out, static_cast<int64_t>(settled.size), {buffer.data(), used});

  if (head || !res.may_have_body()) {
    file = FileBody{};
  } else if (res.is_chunked()) {
    x->out += res.chunk_buf();
    x->out += res.encode_trailers();
  } else if (file.fd.get() < 0) {
    if (settled.text.size() <= kCopyBody) x->out += settled.text;
    else body = settled.text;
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

void App::Worker::log(const Message &x, std::chrono::steady_clock::time_point start) const {
  if (!app.logger_ && !app.structured_logger_) return;
  const Request &req = x.req;
  const auto us = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start);
  const int status = x.res.status_code();
  if (app.structured_logger_) {
    StructuredLogRecord r;
    r.method = method_to_string(req.method());
    r.path = req.path();
    r.status = status;
    r.duration_us = us.count();
    r.remote_addr = req.remote_addr();
    r.request_id = req.attribute("X-Request-Id"); // from request_id(), which checks what comes in
    if (r.request_id.empty()) r.request_id = req.header("X-Request-Id");
    r.trace_id = req.header("X-B3-TraceId");
    if (r.trace_id.empty()) r.trace_id = req.header("traceparent");
    (void)detail::guarded([&] { app.structured_logger_(r); });
  } else {
    (void)detail::guarded([&] { app.logger_(method_to_string(req.method()), req.path(), status, us.count()); });
  }
}

/// If the request, which is not complete, is for a handler that does not wait for that, get ready.
void App::Worker::Connection::start_upload(bool expects_100) {
  const HttpParser &parser = x->parser;
  RouteParams params;
  const HandlerVariant *handler = w.app.router_.find(x->req.method(), x->req.path(), params);
  if (handler == nullptr || !std::holds_alternative<StreamHandler>(*handler) || !x->req.header("Upgrade").empty())
    return;
  upload = std::make_unique<Upload>();
  upload->reader = parser.body_reader();
  upload->rest = x->in.data().substr(parser.head_size());
  upload->expects_100 = expects_100;
  x->req.set_stream(this);
}

/// After the response. What follows the body goes to where requests are read. False if the body
/// has not been received to its end: then no other request can follow.
bool App::Worker::Connection::end_upload() {
  const auto u = std::move(upload);
  if (!u->reader.is_complete()) return false;
  const std::string_view in = x->in.data();
  if (u->buffer == nullptr) {
    x->in.consume(in.size() - u->rest.size());
  } else {
    x->in.consume(in.size());
    x->in.append(u->rest);
  }
  return true;
}

/// The WebSocket server the request is for, if it is for one.
WsServer<> *App::Worker::Connection::wants_websocket() const {
  if (w.ws.empty() || !header_has_token(x->req.header("Upgrade"), "websocket")) return nullptr;
  const auto it = w.ws.find(std::string(x->req.path()));
  return it != w.ws.end() ? it->second.get() : nullptr;
}

/// Hand the socket to that server. Afterwards the connection has none and ends.
void App::Worker::Connection::upgrade(const Peer &peer, size_t size) {
  bool ok = true;
  if (!x->out.empty() && (!send_now({}, 0, ok) || !ok)) return; // cannot keep the order: close
  (void)w.reactor->unregister_event(fd, EventType::Read);
  (void)x->ws->serve_connection(std::exchange(fd, -1), x->req, SocketAddr::from_sockaddr(peer.addr),
                                x->in.data().substr(size));
}

void App::Worker::Connection::begin_async(bool keep_alive) {
  phase = Phase::Handling;
  if (x->req.method() != Method::Head && !x->parser.is_http_1_0()) {
    // The handler may send the header itself, with Response::flush().
    x->res.header("Date", w.date().substr(6, 29)).set_stream(this);
    if (!keep_alive) x->res.header("Connection", "close");
  }
}

/// Middlewares and handler, unless they are done, and the end of the response. False if the connection is to be closed.
Task<bool> App::Worker::Connection::finish_async() {
  if (x->ahead) {
    Step<void> rest = std::move(*x->ahead);
    x->ahead.reset();
    co_await rest;
  }
  if (Reactor::current() != w.reactor) co_await ContinueOn{w.reactor};

  Response &res = x->res;
  if (!res.is_streamed()) co_return true;
  if (!res.is_stream_ended() && res.is_stream_open()) co_await res.flush_end();
  w.bytes.add(res.streamed_bytes());
  co_return res.is_stream_ended();
}

/// Everything about a request that cannot suspend. After `Run`, `handler` is still to be run.
App::Worker::Connection::Next
App::Worker::Connection::start_request(std::string_view peer_ip, bool &keep_alive, const HandlerVariant *&handler) {
  Request &req = x->req;
  req.set_remote_addr(peer_ip);
  x->res.set_framed(!x->parser.is_http_1_0());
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
  x->ws = connection.empty() ? nullptr : wants_websocket();
  x->accepted = false;

  handler = w.find_handler(req);
  return w.run_now(handler, *x) ? Next::Respond : Next::Run;
}

Task<void> App::Worker::Connection::loop(const Peer &peer) {
  std::array<char, INET6_ADDRSTRLEN> address{};
  const std::string_view peer_ip = peer.text(address);
  bool keep_alive = true;
  bool fresh = true; // nothing is known about the protocol yet
  bool header_seen = false; // of the request that is arriving
  const auto flush = [this](bool &ok, std::string_view body = {}, int flags = 0) {
    return send_now(body, flags, ok);
  };

  set_deadline(w.app.timeouts_.idle);
  while (keep_alive) {
    // ── Read ─────────────────────────────────────────────────────────────────
    if (x != nullptr) x->in.reserve();
    const auto got = co_await StreamIo<EventType::Read, ReadOp>(fd, ReadOp{this}, read_size(), io);
    if (!got || *got == 0) co_return;
    if (refused) {
      x->in.consume(x->in.data().size());
      continue;
    }

    if (fresh && w.app.http2_) {
      const std::string_view begin = x->in.data().substr(0, Http2Session::kPreface.size());
      if (Http2Session::kPreface.starts_with(begin)) {
        if (begin.size() == Http2Session::kPreface.size()) {
          if (!co_await serve_http2(peer_ip)) co_return;
          break;
        }
        if (phase != Phase::Reading) {
          phase = Phase::Reading;
          set_deadline(w.app.timeouts_.read);
        }
        continue;
      }
    }
    fresh = false;

    // ── Answer all requests that are complete ────────────────────────────────
    for (detail::Stopwatch turn; keep_alive && !x->in.empty();) {
      const auto size = x->parser.parse(x->in.data(), x->req);
      // Once, when the header has just been read: later its bytes may have moved.
      if (!header_seen && (x->parser.headers_complete() || (!size && x->parser.error_status() == 413))) {
        header_seen = true;
        if (!size || *size == 0) {
          const bool expects = ascii_iequals(x->req.header("Expect"), "100-continue");
          if (w.app.router_.has_stream_handlers()) start_upload(expects);
          if (upload == nullptr && size && expects) x->out += "HTTP/1.1 100 Continue\r\n\r\n";
        }
      }
      if (upload == nullptr) {
        if (!size) {
          refuse_request(x->parser.error_status());
          keep_alive = false;
          break;
        }
        if (*size == 0) break;
      }

      const auto start = w.log_start();
      const HandlerVariant *handler = nullptr;
      const Next next_step = start_request(peer_ip, keep_alive, handler);
      if (next_step == Next::Close) break;
      if (next_step == Next::Run) {
        // It may take long: what is ready goes out first.
        if (!x->out.empty()) {
          bool ok = true;
          if (!flush(ok)) ok = co_await send_rest(0);
          if (!ok) co_return;
        }
        begin_async(keep_alive);
        const bool done = w.run_ahead(handler, *x);
        if ((!done || x->res.is_streamed()) && !co_await finish_async()) co_return;
      }
      if (upload != nullptr) { // the handler may have stopped before the end, which may be here
        std::string_view part;
        while (!upload->failed && !upload->reader.is_complete())
          if (upload->reader.next(upload->rest, part) != 0 || (part.empty() && !upload->reader.is_complete())) break;
        if (!upload->reader.is_complete()) keep_alive = false;
      }
      if (x->accepted && x->res.status_code() == 101) {
        if (x->res.is_streamed()) co_return; // a middleware has sent something else
        w.log(*x, start);
        upgrade(peer, *size);
        co_return;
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
      w.log(*x, start);

      header_seen = false;
      if (upload == nullptr) x->in.consume(*size);
      else if (!end_upload()) x->in.consume(x->in.data().size());
      x->parser.reset();
      res.clear();
      const bool others_first = keep_alive && !x->in.empty() && turn.is_over(); // many requests may have come at once
      if (x->out.size() >= kFlushAt || (others_first && !x->out.empty())) {
        bool ok = true;
        if (!flush(ok)) ok = co_await send_rest(0);
        if (!ok) co_return;
      }
      if (others_first) {
        phase = Phase::Handling;
        co_await detail::NextTurn{};
        turn.restart();
      }
    }

    if (!x->out.empty()) {
      bool ok = true;
      if (!flush(ok)) ok = co_await send_rest(0);
      if (!ok) co_return;
    }
    if (!keep_alive || (w.draining && x->in.empty())) break;
    if (x->in.empty()) {
      w.give_back(std::exchange(x, nullptr));
      phase = Phase::Idle;
      set_deadline(w.app.timeouts_.idle);
    } else if (phase != Phase::Reading) {
      phase = Phase::Reading;
      set_deadline(w.app.timeouts_.read);
    }
  }

  // Closing with unread input makes the kernel send a reset, which can destroy the response
  // before the client has read it. So say that this was all, and read on for a moment.
  w.give_back(std::exchange(x, nullptr));
  ::shutdown(fd, SHUT_WR);
  phase = Phase::Idle;
  set_deadline(1000);
  for (int i = 0; i < 64 && !w.draining; ++i) {
    const auto n = co_await StreamIo<EventType::Read, DiscardOp>(fd, {}, DiscardOp::kSize, io);
    if (!n || *n == 0) break;
  }
}

// ─── HTTP/2 ──────────────────────────────────────────────────────────────────

/// A request and its response, with HTTP/2.
struct App::Worker::Call final : Message, ResponseStream, RequestStream {
  Http2 *link = nullptr;
  Http2Stream *stream = nullptr;
  const HandlerVariant *handler = nullptr;
  std::string body;                 // what has arrived and was not read
  std::string part;                 // what the handler reads, or a part of the file that is sent
  FileBody file;
  std::coroutine_handle<> reader;
  std::coroutine_handle<> writer;
  std::atomic<bool> gone = false;   // the stream is closed
  bool streaming = false;           // the handler reads the body itself
  bool waiting = false;             // in Http2::to_start
  bool running = false;             // in a coroutine
  bool answered = false;            // the rest of the request is of no interest
  int64_t read_by = 0;
  uint64_t sent = 0;                // at the last tick
  int64_t stuck_since = 0;
  std::chrono::steady_clock::time_point start;

  struct WaitToRead {
    Call *call;
    [[nodiscard]] bool await_ready() const noexcept {
      return !call->body.empty() || call->stream->complete || call->stream->closed;
    }
    void await_suspend(std::coroutine_handle<> h) noexcept { call->reader = handle = h; }
    void await_resume() noexcept { handle = nullptr; }
    ~WaitToRead() {
      if (handle) call->reader = nullptr; // the handler gave up waiting
    }
    std::coroutine_handle<> handle{};
  };
  struct WaitToWrite {
    Call *call;
    [[nodiscard]] bool await_ready() const noexcept { return !call->stream->is_sending(); }
    void await_suspend(std::coroutine_handle<> h) noexcept { call->writer = handle = h; }
    void await_resume() noexcept { handle = nullptr; }
    ~WaitToWrite() {
      if (handle) call->writer = nullptr;
    }
    std::coroutine_handle<> handle{};
  };

  Step<std::string_view> read() override;
  Task<std::string_view> read_later();
  std::string_view take_part();
  [[nodiscard]] bool is_complete() const noexcept override { return stream->complete && body.empty(); }
  [[nodiscard]] bool has_arrived() const noexcept override;
  Step<bool> send(Part p) override;
  [[nodiscard]] bool is_open() const noexcept override { return !gone.load(std::memory_order_acquire); }
  Task<bool> send_elsewhere(Part p);
  Task<bool> wait_sent(bool last);
};

// Requests of a connection run side by side, each with a Call. The coroutine of the connection
// only reads; whoever has something to send calls pump(), which never waits.
struct App::Worker::Http2 final : Http2Events, private Reactor::Soon {
  static constexpr size_t kBacklog = 256 * 1024; // that much unsent output, and no more is read
  static constexpr size_t kFilePart = 64 * 1024;

  Http2(Connection &connection, std::string_view peer)
      : c(connection), w(connection.w), peer_ip(peer), session(*this),
        period(std::clamp<int64_t>(std::min({w.app.timeouts_.idle, w.app.timeouts_.read, w.app.timeouts_.write}) / 4,
                                   5, 1000)) {
    idle_since = last_second = heard_at = stuck_since = coarse_ms();
    c.start_timer(period);
  }
  Http2(const Http2 &) = delete;
  Http2 &operator=(const Http2 &) = delete;
  ~Http2() override {
    if (others_first) w.reactor->cancel_soon(this);
    else if (waiting_for_room) (void)w.reactor->unregister_event(c.fd, EventType::Write);
  }

  Connection &c;
  Worker &w;
  const std::string_view peer_ip;
  Http2Session session;
  const int64_t period;
  std::string block;
  size_t out_at = 0;             // what is before has been sent
  size_t buffered = 0;           // bodies
  size_t running = 0;
  bool busy = false;             // inside the session: do not start again from within
  bool dead = false;             // the socket is of no use any more
  bool ending = false;
  bool waiting_for_room = false; // in the socket
  bool others_first = false;     // not even that: 100 us were over
  bool active = true;
  bool heard = true;
  bool asleep = false;           // the timer waits for the idle timeout only
  int64_t idle_since = 0;        // the last stream has ended then. Other frames do not count: a Ping is no request
  int64_t in_the_middle_since = 0; // of a header, see Http2Session::is_in_the_middle(). 0: it is not
  uint64_t in_the_middle_of = 0;
  int64_t closing_since = 0;
  int64_t heard_at = 0;          // the last time the client sent anything
  int64_t asked_at = 0;          // with a ping, if that was not answered
  int64_t last_second = 0;
  int64_t stuck_since = 0;       // the last time a tick saw that the socket had taken something
  uint64_t sent_at_tick = 0;
  std::coroutine_handle<> waiter; // the coroutine of the connection, in WaitUntil
  std::vector<Call *> to_start;   // their handlers read the body; nullptr if the stream was closed first

  // ── The connection's coroutine ─────────────────────────────────────────────

  [[nodiscard]] size_t backlog() { return session.output().size() - out_at; }
  [[nodiscard]] bool is_finished() {
    return session.is_going_away() && session.stream_count() == 0 && backlog() == 0;
  }

  /// `Condition` may become true when something was sent or a handler has ended.
  template <typename Condition>
  struct WaitUntil {
    Http2 *link;
    Condition condition;
    [[nodiscard]] bool await_ready() const { return condition(); }
    void await_suspend(std::coroutine_handle<> h) const { link->waiter = h; }
    void await_resume() const noexcept {}
  };
  template <typename Condition>
  Task<void> until(Condition condition) {
    while (!condition()) co_await WaitUntil<Condition>{this, condition};
  }
  void wake() {
    // Not from here: the coroutine may destroy this object.
    if (!waiter) return;
    waker.handle = std::exchange(waiter, nullptr);
    w.reactor->run_soon(&waker);
  }
  struct Waker : Reactor::Soon {
    Waker() noexcept {
      this->run_ = [](Reactor::Soon *s) { static_cast<Waker *>(s)->handle.resume(); }; // last
    }
    std::coroutine_handle<> handle;
  } waker;

  /// Memory may run out in the middle of a frame. Then nobody can make sense of what would follow: the connection ends,
  /// and the others go on. False if so.
  template <typename F>
  bool unless_out_of_memory(F f) {
    const bool outer = busy;
    try {
      f();
      return true;
    } catch (const std::exception &e) {
      std::fprintf(stderr, "[ERROR] connection: %s\n", e.what());
    }
    busy = outer;
    give_up();
    return false;
  }

  bool receive() {
    bool ok = false;
    (void)unless_out_of_memory([&] { ok = take_input(); });
    pump();
    return ok;
  }

  bool take_input() {
    InputBuffer &in = c.x->in;
    const std::string_view input = in.data();
    active = heard = true;
    if (std::exchange(asleep, false)) c.start_timer(period);
    const bool outer = std::exchange(busy, true);
    const bool ok = session.receive({reinterpret_cast<const uint8_t *>(input.data()), input.size()});
    // Not at once with the header: often the body is right behind it, and then nobody has to wait for it.
    for (size_t i = 0; ok && i < to_start.size(); ++i)
      if (Call *const call = std::exchange(to_start[i], nullptr)) {
        call->waiting = false;
        run(*call);
      }
    if (ok) to_start.clear();
    busy = outer;
    in.consume(input.size());
    if (!session.is_in_the_middle()) {
      in_the_middle_since = 0;
    } else if (in_the_middle_since == 0 || in_the_middle_of != session.complete_count()) {
      in_the_middle_since = coarse_ms();
      in_the_middle_of = session.complete_count();
    }
    return ok;
  }

  void drain() {
    (void)unless_out_of_memory([&] { session.go_away(); });
    if (std::exchange(asleep, false)) c.start_timer(period);
    pump();
  }

  // ── Sending ────────────────────────────────────────────────────────────────

  /// Hand the socket as much as it takes, and have the reactor tell when it takes more.
  void pump() {
    if (busy || dead) return;
    (void)unless_out_of_memory([&] {
      busy = true;
      send_all();
      busy = false;
    });
    wake();
    if (!ending && !dead && closing_since == 0 && is_finished()) {
      closing_since = coarse_ms(); // the client is to close now
      ::shutdown(c.fd, SHUT_WR);
    }
  }

  void send_all() {
    std::string &out = session.output();
    const detail::Stopwatch turn;
    while (!waiting_for_room) {
      session.fill(kBacklog);
      if (out_at == out.size()) break;
      if (turn.is_over()) {
        this->run_ = [](Reactor::Soon *s) {
          auto *const me = static_cast<Http2 *>(s);
          me->others_first = me->waiting_for_room = false;
          me->pump();
        };
        w.reactor->run_next_turn(this);
        others_first = waiting_for_room = true;
        break;
      }
      const ssize_t n = detail::send_now(c.fd, out.data() + out_at, out.size() - out_at, detail::kNoSignal);
      if (n >= 0) {
        out_at += static_cast<size_t>(n);
        c.sent += static_cast<uint64_t>(n);
        w.bytes.add(static_cast<uint64_t>(n));
        if (out_at == out.size()) {
          out.clear();
          out_at = 0;
        }
        continue;
      }
      if (errno == EINTR) continue;
      if (detail::would_block(errno)) {
        waiting_for_room = w.reactor
                               ->wait_event(c.fd, EventType::Write,
                                            [this](int) {
                                              (void)w.reactor->unregister_event(c.fd, EventType::Write);
                                              waiting_for_room = false;
                                              pump();
                                            },
                                            c.io.write_ticket)
                               .has_value();
        if (waiting_for_room) break;
      }
      give_up();
      break;
    }
  }

  void give_up() {
    if (std::exchange(dead, true)) return;
    session.output().clear();
    out_at = 0;
    detail::shut(c.fd);
    wake();
  }

  void tick() {
    if (!unless_out_of_memory([&] { look_after_streams(); })) return;
    pump();
    if (dead) return;

    if (session.stream_count() == 0 && backlog() == 0 && closing_since == 0 && in_the_middle_since == 0) {
      if (session.output().capacity() > kKeepBuffer) std::string().swap(session.output());
      if (!std::exchange(active, false)) { // so an idle connection wakes up once, not every second
        asleep = true;
        c.start_timer(std::max<int64_t>(idle_since + w.app.timeouts_.idle - coarse_ms() + 1, period));
        return;
      }
    }
    c.start_timer(period);
  }

  void look_after_streams() {
    const int64_t now = coarse_ms();
    const HttpTimeouts &limit = w.app.timeouts_;
    if (now - last_second >= 1000) {
      last_second = now;
      session.new_second();
    }
    if (closing_since != 0 && now - closing_since >= 1000) return give_up();
    if (in_the_middle_since != 0 && now - in_the_middle_since >= limit.read) return give_up();
    // A stream may be silent for hours. Whether the client is still there has to be asked.
    if (std::exchange(heard, false)) {
      heard_at = now;
      asked_at = 0;
    } else if (asked_at != 0) {
      if (now - asked_at >= limit.read) return give_up();
    } else if (session.stream_count() != 0 && now - heard_at >= limit.idle) {
      asked_at = now;
      session.ping();
    }
    if (backlog() == 0 || c.sent != sent_at_tick) {
      sent_at_tick = c.sent;
      stuck_since = now;
    } else if (now - stuck_since >= limit.write) {
      give_up();
    }
    busy = true;
    session.for_each([&](Http2Stream &s) {
      if (s.closed || s.user == nullptr) return;
      Call &call = *static_cast<Call *>(s.user);
      if (!s.is_sending() || s.sent != call.sent) {
        call.sent = s.sent;
        call.stuck_since = now;
      } else if (now - call.stuck_since >= limit.write) {
        session.reset(s, Http2Error::Cancel);
        return;
      }
      if (!s.complete && !call.answered && !call.streaming && now >= call.read_by) refuse(call, 408);
    });
    busy = false;
    if (session.stream_count() != 0) idle_since = now;
    else if (now - idle_since >= limit.idle) session.go_away();
  }

  // ── Requests ───────────────────────────────────────────────────────────────

  void on_header(Http2Stream &s) override {
    auto fresh = w.borrow_call();
    Call &call = *fresh;
    s.user = fresh.release(); // until release()
    call.link = this;
    call.stream = &s;
    call.start = w.log_start();
    call.read_by = coarse_ms() + w.app.timeouts_.read;
    call.stuck_since = coarse_ms();
    call.res.set_framed(false);
    w.requests.add(1);

    Request &req = call.req;
    req.set_remote_addr(peer_ip);
    if (s.too_large) return refuse(call, 431);
    req.set_method(string_to_method(s.value(s.method)));
    req.set_path(s.value(s.path));
    for (const auto &f : s.fields)
      if (!req.add_header(s.name(f), s.value(f))) return refuse(call, 431);
    if (climbs_out(req.path())) return refuse(call, 400);

    call.handler = w.find_handler(req);
    call.streaming = call.handler != nullptr && std::holds_alternative<StreamHandler>(*call.handler);
    if (call.streaming) {
      req.set_stream(&call);
      if (!s.complete && ascii_iequals(req.header("Expect"), "100-continue")) session.send_continue(s);
      to_start.push_back(&call);
      call.waiting = true;
      return;
    }
    if (s.complete) return run(call);
    if (s.content_length > 0 && static_cast<uint64_t>(s.content_length) > w.app.max_body_size_) return refuse(call, 413);
    if (ascii_iequals(req.header("Expect"), "100-continue")) session.send_continue(s);
  }

  void on_data(Http2Stream &s, std::span<const uint8_t> data) override {
    Call &call = *static_cast<Call *>(s.user);
    if (call.answered) return;
    if (!call.streaming) {
      if (call.body.size() + data.size() > w.app.max_body_size_) return refuse(call, 413);
      // Many requests at once must not add up to any amount of memory. The client may repeat this one.
      if (buffered + data.size() > 4 * std::max<size_t>(w.app.max_body_size_, 1U << 20U))
        return session.reset(s, Http2Error::RefusedStream);
    }
    if (call.body.empty() && s.content_length > 0 && !call.streaming)
      call.body.reserve(static_cast<size_t>(s.content_length));
    call.body.append(reinterpret_cast<const char *>(data.data()), data.size());
    buffered += data.size();
    if (!call.streaming) session.consumed(s, data.size());
    else if (call.reader) std::exchange(call.reader, nullptr).resume();
  }

  void on_complete(Http2Stream &s) override {
    Call &call = *static_cast<Call *>(s.user);
    if (call.answered) return;
    if (!call.streaming) {
      call.req.set_body(call.body);
      run(call);
    } else if (call.reader) {
      std::exchange(call.reader, nullptr).resume();
    }
  }

  void on_sent(Http2Stream &s) override {
    Call &call = *static_cast<Call *>(s.user);
    if (call.writer) std::exchange(call.writer, nullptr).resume();
    else if (!call.running && call.file.left > 0) send_file_part(call);
  }

  void on_closed(Http2Stream &s) override {
    idle_since = coarse_ms();
    Call &call = *static_cast<Call *>(s.user);
    if (!call.running) return release(call);
    call.gone.store(true, std::memory_order_release); // the handler, in any thread, sees it with is_stream_open()
    // It is released when the handler has ended, which may be in one of these.
    const auto reader = std::exchange(call.reader, nullptr);
    const auto writer = std::exchange(call.writer, nullptr);
    if (reader) reader.resume();
    if (writer) writer.resume();
  }

  void release(Call &call) {
    if (std::exchange(call.waiting, false)) std::ranges::replace(to_start, &call, static_cast<Call *>(nullptr));
    buffered -= call.body.size();
    call.stream->user = nullptr;
    session.release(*call.stream);
    w.give_back_call(std::unique_ptr<Call>(&call));
  }

  void run(Call &call) {
    if (w.run_now(call.handler, call)) return respond(call);
    if (call.req.method() != Method::Head) // the handler may send parts itself, with Response::flush()
      call.res.header("Date", w.date().substr(6, 29)).set_stream(&call);
    call.running = true; // the stream may be closed meanwhile
    const bool done = w.run_ahead(call.handler, call);
    if (done && !call.res.is_streamed() && !call.stream->closed) {
      call.running = false;
      return respond(call);
    }
    call.running = false; // in case that there is no memory for the coroutine
    auto task = finish_async(call);
    call.running = true;
    ++running;
    const auto handle = task.handle;
    task.detach();
    handle.resume();
  }

  Task<void> finish_async(Call &call) {
    bool failed = false;
    try {
      if (call.ahead) {
        Step<void> rest = std::move(*call.ahead);
        call.ahead.reset();
        co_await rest;
      }
      if (Reactor::current() != w.reactor) co_await ContinueOn{w.reactor};
      if (call.res.is_streamed() && !call.res.is_stream_ended() && call.res.is_stream_open())
        co_await call.res.flush_end();
    } catch (const std::exception &e) { // out of memory
      std::fprintf(stderr, "[ERROR] stream: %s\n", e.what());
      failed = true;
    }
    if (Reactor::current() != w.reactor) co_await ContinueOn{w.reactor};

    call.running = false;
    --running;
    if (call.stream->closed) {
      count(call);
      release(call);
    } else {
      (void)unless_out_of_memory([&] {
        if (!failed && !call.res.is_streamed()) return respond(call);
        count(call); // with its end the stream would be closed
        session.reset(*call.stream, Http2Error::InternalError);
      });
    }
    pump();
    wake();
  }

  void count(const Call &call) const {
    if (call.res.status_code() >= 400) w.errors.add(1);
    w.log(call, call.start);
  }

  void refuse(Call &call, int status) {
    call.res.clear();
    call.res.status(status).body(reason_phrase(status));
    respond(call);
  }

  void respond(Call &call) {
    call.answered = true;
    const Body body = settle(call, call.file);
    count(call);
    const bool nothing = call.req.method() == Method::Head || !call.res.may_have_body() ||
                         (body.size == 0 && !call.res.has_trailers());
    if (nothing) call.file = FileBody{};
    // The stream ends with this, and `call` with it, if there is nothing to follow.
    send_header(call, static_cast<int64_t>(body.size), nothing);
    if (nothing) return;
    if (call.file.left > 0) send_file_part(call);
    else session.send(*call.stream, body.text, true, trailers(call.res));
  }

  void send_file_part(Call &call) {
    FileBody &file = call.file;
    call.part.resize_and_overwrite(std::min(file.left, kFilePart), [&](char *to, size_t size) -> size_t {
      const ssize_t n = ::pread(file.fd.get(), to, size, file.at);
      return n > 0 ? static_cast<size_t>(n) : 0;
    });
    if (call.part.empty()) { // the file has become shorter
      session.reset(*call.stream, Http2Error::InternalError);
      return;
    }
    file.at += static_cast<off_t>(call.part.size());
    file.left -= call.part.size();
    session.send(*call.stream, call.part, file.left == 0, file.left == 0 ? trailers(call.res) : std::string{});
  }

  static bool belongs_to_http1(std::string_view name) noexcept {
    return ascii_iequals(name, "Connection") || ascii_iequals(name, "Keep-Alive") ||
           ascii_iequals(name, "Proxy-Connection") || ascii_iequals(name, "Upgrade");
  }

  void send_header(Call &call, int64_t length, bool end) {
    const Response &res = call.res;
    block.clear();
    HpackEncoder::status(block, std::clamp(res.status_code(), 200, 999));
    bool has_date = false;
    res.for_each_header([&](std::string_view name, std::string_view value) {
      if (belongs_to_http1(name)) return;
      has_date = has_date || ascii_iequals(name, "Date");
      HpackEncoder::field(block, name, value, ascii_iequals(name, "Set-Cookie"));
    });
    if (!has_date) HpackEncoder::field(block, "date", w.date().substr(6, 29));
    if (length >= 0 && res.may_have_body()) HpackEncoder::field(block, "content-length", std::to_string(length));
    session.send_header(*call.stream, block, end);
  }

  static std::string trailers(const Response &res) {
    std::string out;
    res.for_each_trailer([&](std::string_view name, std::string_view value) {
      if (!belongs_to_http1(name)) HpackEncoder::field(out, name, value);
    });
    return out;
  }
};

bool App::Worker::Call::has_arrived() const noexcept { return Reactor::current() == link->w.reactor && stream->complete; }

Step<std::string_view> App::Worker::Call::read() {
  if (Reactor::current() != link->w.reactor || !WaitToRead{this}.await_ready()) return read_later();
  return take_part();
}

Task<std::string_view> App::Worker::Call::read_later() {
  if (Reactor::current() != link->w.reactor) co_await ContinueOn{link->w.reactor};
  co_await WaitToRead{this};
  co_return take_part();
}

std::string_view App::Worker::Call::take_part() {
  part.clear();
  part.swap(body);
  if (!part.empty()) {
    link->buffered -= part.size();
    link->session.consumed(*stream, part.size());
    link->pump();
  }
  return part;
}

Task<bool> App::Worker::Call::send_elsewhere(Part p) {
  co_await ContinueOn{link->w.reactor};
  co_return co_await send(p);
}

Task<bool> App::Worker::Call::wait_sent(bool last) {
  if (detail::io_turn_is_over()) co_await detail::NextTurn{}; // a handler that sends without end, to a fast client
  co_await WaitToWrite{this};
  co_return last ? stream->is_ended() : !stream->closed;
}

Step<bool> App::Worker::Call::send(Part p) {
  if (Reactor::current() != link->w.reactor) return send_elsewhere(p);
  if (stream->closed) return false;
  if (!link->unless_out_of_memory([&] {
        if (p.first) link->send_header(*this, -1, false);
        link->session.send(*stream, p.bytes, p.last, p.last ? link->trailers(res) : std::string{});
        link->session.send_now(*stream, Http2::kBacklog); // pump() does nothing while the client's frames are read
      }))
    return false;
  link->pump();
  if (!WaitToWrite{this}.await_ready() || (!p.last && detail::io_turn_is_over())) return wait_sent(p.last);
  ++detail::t_immediate_io;
  return p.last ? stream->is_ended() : !stream->closed;
}

App::Worker::Worker(App &a, Reactor *r) : app(a), reactor(r) {
  spare.reserve(kKeepExchanges); // to give something back must not take memory
  spare_calls.reserve(kKeepExchanges);
}
App::Worker::~Worker() = default;

std::unique_ptr<App::Worker::Call> App::Worker::borrow_call() {
  if (spare_calls.empty()) return std::make_unique<Call>();
  auto call = std::move(spare_calls.back());
  spare_calls.pop_back();
  return call;
}

void App::Worker::give_back_call(std::unique_ptr<Call> call) {
  if (spare_calls.size() >= kKeepExchanges) return;
  call->req.clear();
  call->res.clear();
  for (std::string *s : {&call->body, &call->part}) {
    if (s->capacity() > kKeepBuffer) std::string().swap(*s);
    else s->clear();
  }
  call->file = FileBody{};
  call->stream = nullptr;
  call->handler = nullptr;
  call->gone.store(false, std::memory_order_relaxed);
  call->streaming = call->running = call->answered = false;
  call->sent = 0;
  spare_calls.push_back(std::move(call));
}

void App::Worker::Connection::h2_tick() { h2->tick(); }

/// To the end of the connection. True if the client should be given time to read what was sent.
Task<bool> App::Worker::Connection::serve_http2(std::string_view peer_ip) {
  Http2 link(*this, peer_ip);
  h2 = &link;
  if (w.draining) link.session.go_away();
  bool gone = false;
  for (bool go_on = link.receive(); go_on && !link.dead; go_on = link.receive()) {
    if (!link.dead && link.backlog() >= Http2::kBacklog)
      co_await link.until([&link] { return link.dead || link.backlog() < Http2::kBacklog; });
    if (link.dead) break;
    if (x != nullptr) {
      if (link.session.stream_count() == 0) w.give_back(std::exchange(x, nullptr));
      else x->in.reserve();
    }
    const auto got = co_await StreamIo<EventType::Read, ReadOp>(fd, ReadOp{this}, read_size(), io);
    if (!got || *got == 0) {
      gone = true;
      break;
    }
  }

  link.ending = true;
  if (!gone) co_await link.until([&link] { return link.dead || link.backlog() == 0; });
  link.busy = true;
  link.session.abort();
  link.busy = false;
  phase = Phase::Handling;
  co_await link.until([&link] { return link.running == 0; });
  const bool linger = !gone && !link.dead;
  if (timer >= 0) (void)w.reactor->unregister_timer(std::exchange(timer, -1));
  h2 = nullptr;
  co_return linger;
}

// ─── Handlers ────────────────────────────────────────────────────────────────

const HandlerVariant *App::Worker::find_handler(Request &req) const {
  RouteParams params;
  const HandlerVariant *handler = app.router_.find(req.method(), req.path(), params);
  if (handler == nullptr && req.method() == Method::Head)
    handler = app.router_.find(Method::Get, req.path(), params);
  if (handler != nullptr)
    for (const auto &[name, value] : params) req.set_param(name, value);
  return handler;
}

bool App::Worker::run_now(const HandlerVariant *handler, Message &x) {
  const Router &router = app.router_;
  const bool async = router.has_async_middlewares();
  if (!async) {
    try {
      for (const auto &mw : router.middlewares())
        if (!std::get<Middleware>(mw)(x.req, x.res)) return true; // its response, then
    } catch (...) {
      fail_response(x.res, "middleware");
      return true;
    }
  }
  if (async) return false; // also without a handler: middlewares see every request
  if (x.ws != nullptr || handler == nullptr) {
    no_handler(x);
    return true;
  }
  if (!std::holds_alternative<Handler>(*handler)) return false;
  run_sync_handler(std::get<Handler>(*handler), x);
  return true;
}

/// The end of the middlewares where there is no handler.
void App::Worker::no_handler(Message &x) const {
  if (x.ws != nullptr) {
    x.accepted = true;
    x.res.status(101); // a middleware may still change its mind
  } else if (const std::string allowed = app.router_.allowed_methods(x.req.path()); allowed.empty()) {
    x.res.status(404).body("Not Found");
  } else {
    x.res.status(405).header("Allow", allowed).body("Method Not Allowed");
  }
}

namespace {
/// For whom it does not matter whether a middleware has stopped the others.
Step<void> without_result(Step<bool> chain) {
  if (chain.await_ready()) return (void)chain.await_resume(), Step<void>();
  return [](Step<bool> c) -> Task<void> { (void)co_await c; }(std::move(chain));
}
} // namespace

Step<void> App::Worker::run_all(const HandlerVariant *handler, Message &x) {
  return app.router_.has_async_middlewares() ? without_result(run_chain(0, handler, x)) : run_handler(handler, x);
}

bool App::Worker::run_ahead(const HandlerVariant *handler, Message &x) {
  auto rest = run_all(handler, x);
  if (rest.await_ready()) return true;
  x.ahead.emplace(std::move(rest));
  return false;
}

Step<void> App::Worker::start_handler(const HandlerVariant &handler, Message &x) {
  const auto *stream = std::get_if<StreamHandler>(&handler);
  return (stream != nullptr ? stream->run : std::get<AsyncHandler>(handler))(x.req, x.res);
}

/// To be called where the exception is caught.
void App::Worker::handler_failed(Message &x) const {
  if (!app.error_handler_ || x.res.is_streamed()) {
    fail_response(x.res, "async handler");
    return;
  }
  x.res.clear();
  try {
    app.error_handler_(std::current_exception(), x.req, x.res);
  } catch (...) {
    fail_response(x.res, "error handler");
  }
}

void App::Worker::run_sync_handler(const Handler &handler, Message &x) {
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

Step<void> App::Worker::run_handler(const HandlerVariant *handler, Message &x) {
  if (x.ws != nullptr || handler == nullptr) {
    no_handler(x);
    return {};
  }
  if (const auto *sync = std::get_if<Handler>(handler)) {
    run_sync_handler(*sync, x);
    return {};
  }
  try {
    auto task = start_handler(*handler, x);
    if (!task.start()) return finish_handler(std::move(task), x);
    task.await_resume();
  } catch (...) {
    handler_failed(x);
  }
  return {};
}

Task<void> App::Worker::finish_handler(Step<void> handler, Message &x) {
  try {
    co_await handler;
  } catch (...) {
    handler_failed(x);
  }
}

// Runs the middlewares from `index` on, then the handler. False if a middleware has stopped it.
Step<bool> App::Worker::run_chain(size_t index, const HandlerVariant *handler, Message &x) {
  const auto &all = app.router_.middlewares();
  for (; index < all.size(); ++index) {
    if (const auto *sync = std::get_if<Middleware>(&all[index])) {
      try {
        if (!(*sync)(x.req, x.res)) return false;
      } catch (...) {
        fail_response(x.res, "middleware");
        return false;
      }
      continue;
    }
    try { // foreign code: contain it here
      auto task = std::get<AsyncMiddleware>(all[index])(x.req, x.res, [this, handler, &x, next = index + 1] {
        return without_result(run_chain(next, handler, x));
      });
      if (task.start()) return task.await_resume();
      return [](Step<bool> mw, Message &m) -> Task<bool> {
        try {
          co_return co_await mw;
        } catch (...) {
          fail_response(m.res, "async middleware");
        }
        co_return false;
      }(std::move(task), x);
    } catch (...) {
      fail_response(x.res, "async middleware");
    }
    return false;
  }
  auto last = run_handler(handler, x);
  if (last.await_ready()) return true;
  return [](Step<void> h) -> Task<bool> {
    co_await h;
    co_return true;
  }(std::move(last));
}

// ─── Accepting ───────────────────────────────────────────────────────────────

void App::Worker::refuse(int fd) const {
  static constexpr std::string_view kAnswer = "HTTP/1.1 503 Service Unavailable\r\n"
                                              "Content-Type: application/json\r\n"
                                              "Retry-After: 1\r\n"
                                              "Content-Length: 32\r\n"
                                              "Connection: close\r\n\r\n"
                                              "{\"error\":\"too many connections\"}";
  [[maybe_unused]] const ssize_t sent = ::send(fd, kAnswer.data(), kAnswer.size(), MSG_DONTWAIT | detail::kNoSignal);
  ::close(fd);
}

void App::Worker::accept_all() {
  const detail::Stopwatch turn;
  while (!draining) {
    // The connections that are there want to be served as well.
    if (turn.is_over() && !accepts_later) {
      accepts_later = true;
      reactor->run_next_turn(&again);
      return;
    }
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
      if (std::exchange(accepts_later, true)) return;
      std::fprintf(stderr, "[ERROR] accept: %s\n", std::strerror(errno));
      if (!reactor->register_timer(100, [this](int) { accept_later(); })) reactor->run_next_turn(&again);
      return;
    }
    const uint64_t limit = app.max_connections_.load(std::memory_order_relaxed);
    if (limit > 0 && app.cnt_active_.load(std::memory_order_relaxed) >= limit) {
      refuse(fd);
      continue;
    }
    if (share && (next_thread = (next_thread + 1) % app.workers_.size()) != 0) {
      Worker *other = app.workers_[next_thread].get();
      // Closed also if the thread ends before it gets there, or if there is no memory for it: the next ones still have their turn.
      (void)detail::guarded([&] { other->reactor->post([other, peer, owned = OwnedFd(fd)]() mutable { other->adopt(owned.release(), peer); }); });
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
  OwnedFd owned(fd);
  (void)detail::guarded([&] { // without memory for it this connection ends, and only this one
    auto task = Connection::serve(*this, fd, peer);
    (void)owned.release();
    const auto handle = task.handle;
    task.detach();
    handle.resume();
  });
}
void App::Worker::accept_later() {
  accepts_later = false;
  if (listen_fd >= 0) accept_all();
}

// ─── Shutdown ────────────────────────────────────────────────────────────────

// `alive_` counts the connections, and one for every thread that has not begun to drain.
void App::one_less_alive() {
  if (alive_.fetch_sub(1, std::memory_order_acq_rel) == 1) dispatcher_.stop();
}

void App::Worker::drain(uint64_t run) {
  if (draining) return;
  draining = true;
  if (listen_fd >= 0) {
    (void)reactor->unregister_event(listen_fd, EventType::Read);
    net::close_listener(std::exchange(listen_fd, -1));
  }
  close_connections();
  for (auto &[path, server] : ws) server->close_all();
  wait_for_websockets(run);
}

void App::Worker::wait_for_websockets(uint64_t run) {
  if (run != app.run_.load(std::memory_order_acquire)) return; // the time limit came first
  const bool open = std::ranges::any_of(ws, [](const auto &s) { return s.second->connection_count() > 0; });
  if (open && reactor->register_timer(5, [this, run](int) { wait_for_websockets(run); })) return;
  app.one_less_alive();
}

// End those that wait for a request. The others end after their response.
void App::Worker::close_connections() {
  for (Connection *c = connections; c != nullptr; c = c->next) {
    if (c->h2 != nullptr) c->h2->drain();
    else if (c->phase == Connection::Phase::Idle) detail::shut(c->fd);
  }
}

bool App::Worker::only_handlers_left() const noexcept {
  for (const Connection *c = connections; c != nullptr; c = c->next)
    if (c->phase != Connection::Phase::Handling) return false;
  return true;
}

// What this posts may still wait there when the server has ended, because of another stop(). It says which
// listen() it is for, so that it does not end the next one.
void App::stop(int drain_timeout_ms) {
  uint64_t run = 0;
  std::stop_source stopping = [&] {
    const std::scoped_lock lock(stopping_mutex_);
    if (!ending_) {
      run = stopped_run_ = run_.load(std::memory_order_relaxed);
      draining_.store(true, std::memory_order_release);
    }
    return stopping_;
  }();
  stopping.request_stop(); // without the lock: this may call something that asks for it
  if (run == 0) return;    // it ends already
  if (!detail::guarded([&] { ask_to_drain(run, drain_timeout_ms); })) dispatcher_.stop(); // no memory: then at once
}
void App::ask_to_drain(uint64_t run, int drain_timeout_ms) {
  for (size_t i = 1; i < workers_.size() && drain_timeout_ms > 0; ++i)
    dispatcher_.post_to(i, [this, run, i] {
      if (run == run_.load(std::memory_order_acquire)) workers_[i]->drain(run);
    });
  dispatcher_.post_to(0, [this, run, drain_timeout_ms] {
    if (run != run_.load(std::memory_order_acquire)) return;
    if (drain_timeout_ms <= 0) {
      dispatcher_.stop();
      return;
    }
    if (stop_timer_ < 0) { // the first one counts
      const auto t = workers_[0]->reactor->register_timer(drain_timeout_ms, [this](int) {
        stop_timer_ = -1;
        dispatcher_.stop();
      });
      if (t) stop_timer_ = *t;
      else dispatcher_.stop();
    }
    workers_[0]->drain(run); // after the timer: this may be the end
  });
}

// ─── Listening ───────────────────────────────────────────────────────────────

namespace {

// `share`: others may be at this port already, and may come later.
Result<int> listen_tcp(uint16_t port, bool ipv6, bool share) {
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
  if (share && set(SOL_SOCKET, SO_REUSEPORT, 1) != 0) return std::unexpected(last_error());
  // Accepted sockets inherit it, which saves a call for each.
  set(IPPROTO_TCP, TCP_NODELAY, 1);
#ifdef __linux__
  set(IPPROTO_TCP, TCP_FASTOPEN, 128);
  // Not TCP_DEFER_ACCEPT: with it Linux refuses one connection in about a million (measured with 7.2).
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

// Not with std::cout: several Apps may begin at the same time.
void announce(const std::string &where) {
  std::printf("qbuem-stack v%s listening on %s\n", Version::string.data(), where.c_str());
  std::fflush(stdout);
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

// Before anybody can see that the server is there: from then on they ask whether it is stopping.
void App::begin_run() {
  const std::scoped_lock lock(stopping_mutex_);
  if (stopped_run_ == 0 || stopped_run_ == run_.load(std::memory_order_relaxed)) return; // stop() came first
  stopped_run_ = 0;
  stopping_ = std::stop_source();
  draining_.store(false, std::memory_order_release);
}

// The threads have ended. Nothing that was meant for them has an effect any more.
void App::end_run() {
  const std::scoped_lock lock(stopping_mutex_);
  ending_ = true;
  run_.fetch_add(1, std::memory_order_release);
  alive_.fetch_add(1, std::memory_order_relaxed); // connections that end from now on do not stop the dispatcher
}

void App::forget_stop_in_advance() {
  const std::scoped_lock lock(stopping_mutex_);
  run_.fetch_add(1, std::memory_order_release);
}

Result<void> App::listen(int port, bool ipv6) {
  if (port < 0 || port > 65535) return std::unexpected(std::make_error_code(std::errc::invalid_argument));
  begin_run();
  std::vector<int> fds; // all memory before the first socket: if there is none, nothing is left open
  fds.reserve(dispatcher_.thread_count());
  std::string where;
  where.reserve(64);
#ifdef __linux__
  const size_t sockets = dispatcher_.thread_count();
#else
  // macOS gives all connections to one of the sockets of a port. So one thread accepts, and hands them out in turn.
  const size_t sockets = 1;
#endif
  for (size_t i = 0; i < sockets; ++i) {
    // The first one finds out whether the port is free, and lets only the others of this App in: each of them says so
    // before it is bound. Another App begins with one that does not, and there is no moment in which both could succeed.
    const auto fd = listen_tcp(static_cast<uint16_t>(port), ipv6, shares_port_ || i > 0);
    if (!fd) {
      for (const int f : fds) ::close(f);
      return std::unexpected(fd.error());
    }
    fds.push_back(*fd);
    const int on = 1;
    if (i == 0 && sockets > 1 && ::setsockopt(*fd, SOL_SOCKET, SO_REUSEPORT, &on, sizeof(on)) != 0) {
      const auto e = last_error();
      ::close(*fd);
      return std::unexpected(e);
    }
    port = port_of(*fd); // the kernel's choice for 0 goes for all threads
  }
  port_.store(static_cast<uint16_t>(port), std::memory_order_release);
  where.append("http://").append(ipv6 ? "[::]:" : "0.0.0.0:").append(std::to_string(port)); // both numbers are short enough to need none
  where.append(" (").append(std::to_string(workers_.size())).append(" threads)");
  return serve(fds, where);
}

Result<void> App::listen_unix(std::string_view path) {
  begin_run();
  const std::string name(path); // all memory before there is a file
  const std::string where = "unix:" + name;
  std::vector<int> fds{-1};
  auto socket = UnixSocket::bind(path);
  if (!socket) return std::unexpected(socket.error());
  struct stat ours{};
  const bool is_file = ::lstat(name.c_str(), &ours) == 0;

  // A socket file cannot be bound twice like a port: one thread accepts for all.
  fds[0] = socket->release();
  auto r = serve(fds, where);
  struct stat now{}; // another server may have put its own there meanwhile
  if (is_file && ::lstat(name.c_str(), &now) == 0 && now.st_ino == ours.st_ino && now.st_dev == ours.st_dev)
    ::unlink(name.c_str());
  return r;
}

Result<void> App::serve(const std::vector<int> &fds, const std::string &where) {
  Reactor *const first = workers_.front()->reactor;
  std::vector<int> signals;
  Result<void> result;
  for (size_t i = 0; i < workers_.size(); ++i) workers_[i]->listen_fd = i < fds.size() ? fds[i] : -1; // from now on they are closed at the end
  try {
    result = serve_until_stopped(fds.size(), where, signals);
  } catch (const std::system_error &e) { // no more threads
    result = std::unexpected(e.code());
  } catch (const std::bad_alloc &) {
    result = std::unexpected(std::make_error_code(std::errc::not_enough_memory));
  }
  end_run();

  // The threads have ended. Close what is left; only handlers that still wait for something
  // stay as they are, because what they wait for may yet touch them.
  port_.store(0, std::memory_order_release);
  for (const int s : signals) (void)first->unregister_signal(s);
  if (stop_timer_ >= 0) (void)first->unregister_timer(std::exchange(stop_timer_, -1));
  Reactor *const outer = Reactor::current();
  for (auto &w : workers_) {
    Reactor::set_current(w->reactor);
    w->draining = true;
    if (w->listen_fd >= 0) {
      (void)w->reactor->unregister_event(w->listen_fd, EventType::Read);
      net::close_listener(std::exchange(w->listen_fd, -1));
    }
    w->ws.clear();
    for (int round = 0; round < 100 && !w->only_handlers_left(); ++round) {
      for (auto *c = w->connections; c != nullptr; c = c->next) detail::shut(c->fd);
      (void)detail::guarded([&] { (void)w->reactor->poll(0); });
    }
  }
  Reactor::set_current(outer);
  const std::scoped_lock lock(stopping_mutex_);
  ending_ = false;
  return result;
}

Result<void> App::serve_until_stopped(size_t sockets, const std::string &where, std::vector<int> &signals) {
  start_time_ = std::chrono::steady_clock::now();
  // Not every way to write to a socket whose peer is gone has a flag for it: sendfile() has none.
  std::signal(SIGPIPE, SIG_IGN);

  // Handlers that still waited when the last listen() returned go on in this one.
  size_t alive = workers_.size();
  for (const auto &w : workers_)
    for (const auto *c = w->connections; c != nullptr; c = c->next) ++alive;
  alive_.store(alive, std::memory_order_relaxed);
  for (size_t i = 0; i < workers_.size(); ++i) {
    Worker &w = *workers_[i];
    w.draining = false;
    w.share = sockets < workers_.size();
    (void)w.date(); // the first conversion of a time reads a file
    for (const auto &[path, handlers] : ws_routes_) w.ws.emplace(path, std::make_unique<WsServer<>>(handlers));
  }
  if (handle_signals_) {
    Reactor *const first = workers_.front()->reactor;
    signals.reserve(2);
    // The first signal lets requests finish. The second does not.
    for (const int s : {SIGTERM, SIGINT})
      if (first->register_signal(s, [this](int) {
            if (draining_.load(std::memory_order_acquire)) dispatcher_.stop();
            else if (on_signal_) (void)detail::guarded([&] { on_signal_(); });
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
  if (result) {
    announce(where); // now a signal ends it in an orderly way
    dispatcher_.run();
  }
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
