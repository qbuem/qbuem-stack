#pragma once

/**
 * @file qbuem/grpc/grpc.hpp
 * @brief gRPC services in an App, over HTTP/2.
 * @defgroup qbuem_grpc gRPC
 * @ingroup qbuem_server
 *
 * @code
 * App app;
 * grpc::Service greeter(app, "helloworld.Greeter");
 *
 * greeter.unary<HelloRequest, HelloReply>("SayHello",
 *     [](const HelloRequest &req, grpc::Call &) -> Task<grpc::Outcome<HelloReply>> {
 *       HelloReply reply;
 *       reply.set_message("Hello " + req.name());
 *       co_return reply;
 *     });
 *
 * app.listen(50051);
 * @endcode
 *
 * Messages are whatever Protocol Buffers generates, strings of bytes, or any type with a
 * `grpc::Codec`. This header does not need Protocol Buffers itself.
 *
 * Not supported: compressed messages (clients are told so), HTTP/1 and gRPC-Web, reflection, and
 * calling other services. TLS is up to a proxy in front.
 * @{
 */

#include <qbuem/core/task.hpp>
#include <qbuem/qbuem_stack.hpp>

#include <array>
#include <charconv>
#include <chrono>
#include <concepts>
#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

namespace qbuem::grpc {

/// The codes of gRPC.
enum class Code : uint8_t {
  Ok = 0,
  Cancelled = 1,
  Unknown = 2,
  InvalidArgument = 3,
  DeadlineExceeded = 4,
  NotFound = 5,
  AlreadyExists = 6,
  PermissionDenied = 7,
  ResourceExhausted = 8,
  FailedPrecondition = 9,
  Aborted = 10,
  OutOfRange = 11,
  Unimplemented = 12,
  Internal = 13,
  Unavailable = 14,
  DataLoss = 15,
  Unauthenticated = 16,
};

/// How a call ends.
struct Status {
  /// What has happened.
  Code code = Code::Ok;
  /// For people. The client gets it.
  std::string message;

  Status() = default;
  /// For `return {Code::NotFound, "no such order"};`.
  Status(Code c, std::string text = {}) : code(c), message(std::move(text)) {} // NOLINT(google-explicit-constructor)
  /// Has it worked?
  [[nodiscard]] bool ok() const noexcept { return code == Code::Ok; }
};

/// A message, or why there is none: `co_return std::unexpected(grpc::Status{...})`.
template <typename T>
using Outcome = std::expected<T, Status>;

// ─── Messages ────────────────────────────────────────────────────────────────

template <typename T>
concept ProtobufMessage = requires(T &m, const T &c, std::string *out, const void *in, int size) {
  { c.AppendToString(out) } -> std::same_as<bool>;
  { m.ParseFromArray(in, size) } -> std::same_as<bool>;
};

/// Specialise it for other types. Both functions return false if it cannot be done.
template <typename T>
struct Codec;

/// Messages of Protobuf.
template <ProtobufMessage T>
struct Codec<T> {
  /// Append @p m to @p out.
  static bool encode(const T &m, std::string &out) { return m.AppendToString(&out); }
  /// Read @p m from @p in.
  static bool decode(std::string_view in, T &m) { return m.ParseFromArray(in.data(), static_cast<int>(in.size())); }
};

/// Bytes as they are.
template <>
struct Codec<std::string> {
  /// Append @p m to @p out.
  static bool encode(const std::string &m, std::string &out) {
    out += m;
    return true;
  }
  /// Read @p m from @p in.
  static bool decode(std::string_view in, std::string &m) {
    m.assign(in);
    return true;
  }
};

// ─── A call ──────────────────────────────────────────────────────────────────

/// What a call may use.
struct Limits {
  size_t max_message = 4 * 1024 * 1024; ///< In both directions, as in other implementations.
};

/// What a method knows about the call it serves. Lives as long as the call.
class Call {
public:
  /// For Service. Reads the deadline of the client.
  Call(const Request &req, Response &res, const Limits &limits) : req_(req), res_(res), limits_(limits) {
    if (const auto t = parse_timeout(req.header("grpc-timeout"))) deadline_ = std::chrono::steady_clock::now() + *t;
  }
  Call(const Call &) = delete;
  Call &operator=(const Call &) = delete;

  /// Metadata from the client. Names that end in "-bin" have base64 values.
  [[nodiscard]] std::string_view metadata(std::string_view name) const noexcept { return req_.header(name); }
  /// The HTTP request behind the call.
  [[nodiscard]] const Request &request() const noexcept { return req_; }
  /// Metadata for the client: before the first message, or at the end.
  void add_metadata(std::string_view name, std::string_view value) { res_.add_header(name, value); }
  /// The same, at the end in any case.
  void add_trailer(std::string_view name, std::string_view value) { res_.trailer(name, value); }

  /// When the client stops waiting, if it said so. Calls that go on longer end with
  /// DEADLINE_EXCEEDED, but nothing interrupts a method: pass it on to what the method waits for.
  [[nodiscard]] std::optional<std::chrono::steady_clock::time_point> deadline() const noexcept { return deadline_; }
  /// Has the deadline of the client passed?
  [[nodiscard]] bool is_expired() const noexcept {
    return deadline_ && std::chrono::steady_clock::now() >= *deadline_;
  }
  /// The client has gone or has taken the call back.
  [[nodiscard]] bool is_cancelled() const noexcept { return !res_.is_stream_open(); }

  /// The next message as bytes, valid until the next call. Nothing at the end or after an error.
  Step<std::optional<std::string_view>> read_bytes() {
    if (qbuem::detail::io_turn_is_over()) return after_the_others(); // many small messages may have come at once
    ++qbuem::detail::t_immediate_io;
    return read_now();
  }

  /// Decoded. Nothing at the end or after an error.
  template <typename T>
  Step<std::optional<T>> read() {
    auto bytes = read_bytes();
    if (bytes.await_ready()) return decode<T>(bytes.await_resume());
    return [](Call *call, Step<std::optional<std::string_view>> later) -> Task<std::optional<T>> {
      co_return call->decode<T>(co_await later);
    }(this, std::move(bytes));
  }

  /// Send a message. Waits while the client does not take any more. False if it is no use to go on.
  template <typename T>
  Step<bool> write(const T &message) {
    if (is_cancelled() || !put(message)) return false;
    auto sent = res_.flush();
    if (sent.await_ready()) return !is_cancelled();
    return [](Call *call, Step<void> later) -> Task<bool> {
      co_await later;
      co_return !call->is_cancelled();
    }(this, std::move(sent));
  }

  /// Why reading or writing has ended. It becomes the status of the call.
  [[nodiscard]] const Status &error() const noexcept { return error_; }

  // ── For Service ────────────────────────────────────────────────────────────

  /// read_bytes(), but never lets others go first: if all has arrived there is nothing to wait for.
  Step<std::optional<std::string_view>> read_now() {
    partial_.clear();
    for (;;) {
      if (const auto done = take()) return *done;
      auto more = req_.read();
      if (!more.await_ready()) return read_later(std::move(more));
      if (!add(more.await_resume())) return std::nullopt;
    }
  }

  /// A message from its bytes. If it cannot be read the call fails, and there is none.
  template <typename T>
  std::optional<T> decode(std::optional<std::string_view> bytes) {
    std::optional<T> m;
    if (!bytes) return m;
    m.emplace();
    if (!Codec<T>::decode(*bytes, *m)) {
      (void)fail(Code::Internal, "message cannot be decoded");
      m.reset();
    }
    return m;
  }

  /// Add a message to what is sent next.
  template <typename T>
  bool put(const T &message) {
    static thread_local std::string spare;
    struct Buffer { // comes back, unless it has become too large to keep
      std::string bytes = std::exchange(spare, {});
      ~Buffer() {
        if (bytes.capacity() <= size_t{64} * 1024) spare = std::move(bytes);
      }
    } buffer;
    std::string &out = buffer.bytes;
    out.assign(kPrefix, '\0');
    if (!Codec<T>::encode(message, out)) {
      (void)fail(Code::Internal, "message cannot be encoded");
      return false;
    }
    const size_t size = out.size() - kPrefix;
    if (size > limits_.max_message) {
      (void)fail(Code::ResourceExhausted, "message is too large");
      return false;
    }
    for (size_t i = 0; i < 4; ++i) out[1 + i] = static_cast<char>(size >> (24 - 8 * i));
    res_.chunk(out);
    return true;
  }

  /// The status as trailers. An error from before, and a deadline that has passed, count more than @p s.
  void finish(Status s) {
    if (!error_.ok()) s = error_;
    else if (s.ok() && is_expired()) s = Status(Code::DeadlineExceeded, "the method took too long");
    res_.trailer("grpc-status", std::to_string(static_cast<unsigned>(s.code)));
    if (!s.message.empty()) res_.trailer("grpc-message", percent_encode(s.message));
  }

  /// `grpc-timeout`: up to 8 digits and a unit.
  static std::optional<std::chrono::nanoseconds> parse_timeout(std::string_view s) noexcept {
    if (s.size() < 2 || s.size() > 9) return std::nullopt;
    int64_t n = 0;
    const char *const last = s.data() + s.size() - 1;
    if (const auto r = std::from_chars(s.data(), last, n); r.ec != std::errc{} || r.ptr != last || n < 0) return std::nullopt;
    switch (*last) {
    case 'H': return std::chrono::hours(std::min<int64_t>(n, 1'000'000)); // a century
    case 'M': return std::chrono::minutes(n);
    case 'S': return std::chrono::seconds(n);
    case 'm': return std::chrono::milliseconds(n);
    case 'u': return std::chrono::microseconds(n);
    case 'n': return std::chrono::nanoseconds(n);
    default: return std::nullopt;
    }
  }

  /// As `grpc-message` wants it: `%XX` for `%` and all that is not printable ASCII.
  static std::string percent_encode(std::string_view s) {
    constexpr std::string_view kHex = "0123456789ABCDEF";
    std::string out;
    for (const char c : s) {
      const auto u = static_cast<uint8_t>(c);
      if (u >= 0x20 && u <= 0x7E && c != '%') out += c;
      else ((out += '%') += kHex[u >> 4U]) += kHex[u & 15U];
    }
    return out;
  }

private:
  static constexpr size_t kPrefix = 5; ///< A flag and the size.

  /// The next message, or nothing because of an error. Nothing at all if more has to arrive first.
  std::optional<std::optional<std::string_view>> take() {
    using Known = std::optional<std::optional<std::string_view>>;
    for (;;) {
      // Usually a message is within one part, and is not copied.
      const std::string_view have = partial_.empty() ? part_ : std::string_view(partial_);
      if (have.size() >= kPrefix) {
        const auto at = [&have](size_t i) { return size_t{static_cast<uint8_t>(have[i])}; };
        const size_t size = at(1) << 24U | at(2) << 16U | at(3) << 8U | at(4);
        if (at(0) != 0) return Known(std::in_place, fail(Code::Unimplemented, "compressed messages are not supported"));
        if (size > limits_.max_message) return Known(std::in_place, fail(Code::ResourceExhausted, "message is too large"));
        if (partial_.empty() && part_.size() >= kPrefix + size) {
          const std::string_view message = part_.substr(kPrefix, size);
          part_.remove_prefix(kPrefix + size);
          return Known(std::in_place, message);
        }
        if (!partial_.empty()) {
          const size_t more = std::min(part_.size(), kPrefix + size - partial_.size());
          partial_ += part_.substr(0, more);
          part_.remove_prefix(more);
          if (partial_.size() == kPrefix + size)
            return Known(std::in_place, std::string_view(partial_).substr(kPrefix));
        }
      } else if (!partial_.empty() && !part_.empty()) {
        const size_t more = std::min(part_.size(), kPrefix - partial_.size());
        partial_ += part_.substr(0, more);
        part_.remove_prefix(more);
        continue;
      }
      if (partial_.empty()) partial_ = part_; // the rest is in the parts to come
      return std::nullopt;
    }
  }

  /// What has arrived. False if there is nothing more to come.
  bool add(std::string_view part) {
    part_ = part;
    if (!part_.empty()) return true;
    if (!req_.is_complete()) (void)fail(Code::Cancelled, "the client has gone");
    else if (!partial_.empty()) (void)fail(Code::Internal, "the last message is incomplete");
    return false;
  }

  Task<std::optional<std::string_view>> read_later(Step<std::string_view> more) {
    bool some = add(co_await more);
    while (some) {
      if (const auto done = take()) co_return *done;
      some = add(co_await req_.read());
    }
    co_return std::nullopt;
  }

  Task<std::optional<std::string_view>> after_the_others() {
    co_await qbuem::detail::NextTurn{};
    co_return co_await read_now();
  }

  std::nullopt_t fail(Code code, const char *why) {
    if (error_.ok()) error_ = Status(code, why);
    part_ = {};
    return std::nullopt;
  }

  const Request &req_;
  Response &res_;
  const Limits limits_;
  std::optional<std::chrono::steady_clock::time_point> deadline_;
  Status error_;
  std::string_view part_;
  std::string partial_;
};

/// The messages of the client, for methods that take a stream.
template <typename T>
class Reader {
public:
  /// @param call Has to live longer.
  explicit Reader(Call &call) noexcept : call_(&call) {}
  /// Nothing at the end. After an error too, which the client is told, whatever the method returns.
  Step<std::optional<T>> read() { return call_->template read<T>(); }
  /// The call it belongs to.
  [[nodiscard]] Call &call() const noexcept { return *call_; }

private:
  Call *call_;
};

/// The messages for the client, for methods that give a stream.
template <typename T>
class Writer {
public:
  /// @param call Has to live longer.
  explicit Writer(Call &call) noexcept : call_(&call) {}
  /// Waits while the client does not take any more. False if it is no use to go on.
  Step<bool> write(const T &message) { return call_->write(message); }
  /// The call it belongs to.
  [[nodiscard]] Call &call() const noexcept { return *call_; }

private:
  Call *call_;
};

// ─── A service ───────────────────────────────────────────────────────────────

/// Registers methods in an App. Only needed while it does so. Middlewares of the App run before
/// the methods; one that answers with an HTTP status is understood by gRPC clients.
class Service {
public:
  /// @param name With its package, as in the .proto file: "helloworld.Greeter".
  Service(App &app, std::string_view name, const Limits &limits = {})
      : app_(app), prefix_("/" + std::string(name) + "/"), limits_(limits) {}

  // The methods below return a Task, as coroutines do, or a Step, or just the result if they never wait.

  /// `Task<Outcome<Res>>(const Req &, Call &)`. With one that never waits a call takes no memory of its own.
  template <typename Req, typename Res, typename Fn>
  Service &unary(std::string_view method, Fn fn) {
    return add<Req, Res, false, false>(method, std::move(fn));
  }
  /// `Task<Status>(const Req &, Writer<Res> &)`
  template <typename Req, typename Res, typename Fn>
  Service &server_stream(std::string_view method, Fn fn) {
    return add<Req, Res, false, true>(method, std::move(fn));
  }
  /// `Task<Outcome<Res>>(Reader<Req> &)`
  template <typename Req, typename Res, typename Fn>
  Service &client_stream(std::string_view method, Fn fn) {
    return add<Req, Res, true, false>(method, std::move(fn));
  }
  /// `Task<Status>(Reader<Req> &, Writer<Res> &)`
  template <typename Req, typename Res, typename Fn>
  Service &bidi(std::string_view method, Fn fn) {
    return add<Req, Res, true, true>(method, std::move(fn));
  }

private:
  // The functions belong to the App from here on, so coroutines may refer to them.
  template <typename Req, typename Res, bool kManyIn, bool kManyOut, typename Fn>
  Service &add(std::string_view method, Fn fn) {
    app_.stream(Method::Post, prefix_ + std::string(method),
                [fn = std::move(fn), limits = limits_](const Request &req, Response &res) {
                  return serve<Req, Res, kManyIn, kManyOut>(fn, req, res, limits);
                });
    return *this;
  }

  template <typename Req, typename Res, bool kManyIn, bool kManyOut, typename Fn>
  static Step<void> serve(const Fn &fn, const Request &req, Response &res, const Limits &limits) {
    const std::string_view type = req.header("Content-Type");
    if (!type.starts_with("application/grpc") || type.starts_with("application/grpc-web")) {
      res.status(415).body("Unsupported Media Type");
      return {};
    }
    if (res.is_framed()) { // HTTP/1 clients cannot be relied on to see the trailers
      res.status(505).body("gRPC needs HTTP/2");
      return {};
    }
    res.header("Content-Type", "application/grpc").header("grpc-accept-encoding", "identity");
    if constexpr (!kManyIn && !kManyOut) {
      if constexpr (std::is_same_v<std::invoke_result_t<const Fn &, const Req &, Call &>, Outcome<Res>>) {
        if (req.has_arrived()) { // so nothing waits from here to the end
          Call call(req, res, limits);
          Status status;
          try {
            const std::optional<Req> message = call.decode<Req>(call.read_now().await_resume());
            status = only(call, message.has_value(), message && call.error().ok() && call.read_now().await_resume());
            if (status.ok()) {
              Outcome<Res> result = fn(*message, call);
              status = give(call, result);
            }
          } catch (...) {
            status = failed(req);
          }
          call.finish(std::move(status));
          return {};
        }
      }
    }
    return wait<Req, Res, kManyIn, kManyOut>(fn, req, res, limits);
  }

  /// All of a call in one coroutine, besides the method.
  template <typename Req, typename Res, bool kManyIn, bool kManyOut, typename Fn>
  static Task<void> wait(const Fn &fn, const Request &req, Response &res, const Limits &limits) {
    Call call(req, res, limits);
    Status status;
    try {
      if constexpr (kManyIn) {
        Reader<Req> reader(call);
        if constexpr (kManyOut) {
          Writer<Res> writer(call);
          status = co_await Step<Status>(fn(reader, writer));
        } else {
          Outcome<Res> result = co_await Step<Outcome<Res>>(fn(reader));
          status = give(call, result);
        }
      } else {
        const std::optional<Req> message = call.decode<Req>(co_await call.read_bytes());
        bool more = false;
        if (message && call.error().ok() && co_await call.read_bytes()) more = true;
        status = only(call, message.has_value(), more);
        if (status.ok()) {
          if constexpr (kManyOut) {
            Writer<Res> writer(call);
            status = co_await Step<Status>(fn(*message, writer));
          } else {
            Outcome<Res> result = co_await Step<Outcome<Res>>(fn(*message, call));
            status = give(call, result);
          }
        }
      }
    } catch (...) {
      status = failed(req);
    }
    call.finish(std::move(status));
  }

  /// There has to be one message.
  static Status only(const Call &call, bool one, bool more) {
    if (more) return {Code::Internal, "more than one request message"};
    if (!call.error().ok()) return call.error();
    return one ? Status() : Status(Code::Internal, "no request message");
  }

  /// To be called where the exception is caught.
  static Status failed(const Request &req) {
    try {
      throw;
    } catch (const std::exception &e) {
      std::fprintf(stderr, "[ERROR] %s: %s\n", std::string(req.path()).c_str(), e.what());
    } catch (...) {
      std::fprintf(stderr, "[ERROR] %s: unknown exception\n", std::string(req.path()).c_str());
    }
    return {Code::Unknown, "the method has failed"}; // no more: it may be confidential
  }

  template <typename Res>
  static Status give(Call &call, Outcome<Res> &result) {
    if (!result) {
      // An error without a code would look like a success without a message.
      return result.error().ok() ? Status(Code::Unknown, "the method has failed") : std::move(result.error());
    }
    // An answer that comes too late is not sent, finish() says why.
    if (call.error().ok() && !call.is_expired()) (void)call.put(*result);
    return {};
  }

  App &app_;
  const std::string prefix_;
  const Limits limits_;
};

} // namespace qbuem::grpc

/** @} */
