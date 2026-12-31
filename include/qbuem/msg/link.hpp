#pragma once

/**
 * @file qbuem/msg/link.hpp
 * @brief Modules in other processes and on other machines: `Door` and `Link`.
 * @ingroup qbuem_msg
 *
 * A `Door` lets others in to some of the inboxes of this process, and a `Link` gives addresses of those behind another
 * one's door. An `Address` from a link is used like any other, so only `main()` knows where the modules are.
 *
 * @code
 * // The process that has the module
 * auto door = Door::listen("shm:shop");                 // or "tcp:0.0.0.0:7000", "unix:/run/shop.sock"
 * door->open("stock", inbox.address());
 * dispatcher.spawn(door->serve());
 *
 * // Another one
 * auto link = Link::to("shm:shop");                     // or "tcp:stock.internal:7000"
 * Address<stock::Api> stock = link->address<stock::Api>("stock");
 * dispatcher.spawn(link->run());                        // connects, and again whenever it was lost
 * auto left = co_await stock.ask(stock::Reserve{.order = 1, .item = 7}, 300ms);
 * @endcode
 *
 * **Two versions.** When a module is opened both sides compare their structs, see wire.hpp. If something does not fit it
 * stays closed, and `on_change` says what: "stock::Reserve.order: int64 does not fit into int32". A message that only one
 * side knows is `not_supported`.
 *
 * **Too much.** At most `window` messages of a link are on their way to a module or wait before its inbox. Then sending
 * is `no_buffer_space`, as in one process.
 *
 * **Large data** goes into a `Blob`, see blob.hpp. Over `tcp:` and `unix:` a message with large blobs can arrive after
 * smaller ones that were sent later: those need not wait for it. All others stay in their order.
 *
 * **The end of a connection.** Who waits for an answer has `connection_reset` at once, and until there is a new
 * connection sending is `not_connected`. Nothing is kept, and nothing is sent again.
 *
 * **There is no encryption and no login.** `tcp:` is for networks whose computers you trust, or inside of a tunnel. What
 * arrives is checked, so that nobody can write into this process; but whoever can connect can send.
 *
 * A link does its work on the thread of `run()`, and answers go through it. If several threads ask a lot, give each its own.
 * @{
 */

#include <qbuem/common.hpp>
#include <qbuem/core/awaiters.hpp>
#include <qbuem/core/bytes.hpp>
#include <qbuem/core/cancel.hpp>
#include <qbuem/core/error.hpp>
#include <qbuem/core/growing_pause.hpp>
#include <qbuem/core/recycler.hpp>
#include <qbuem/core/task.hpp>
#include <qbuem/crypto/random.hpp>
#include <qbuem/msg/blob.hpp>
#include <qbuem/msg/connection.hpp>
#include <qbuem/msg/inbox.hpp>
#include <qbuem/msg/wire.hpp>
#include <qbuem/net/dns.hpp>
#include <qbuem/net/fd_passing.hpp>
#include <qbuem/net/socket_addr.hpp>
#include <qbuem/net/tcp_listener.hpp>
#include <qbuem/net/tcp_stream.hpp>
#include <qbuem/net/unix_socket.hpp>
#include <qbuem/channel/priority_channel.hpp>
#include <qbuem/pipeline/task_group.hpp>
#include <qbuem/shm/shm_byte_channel.hpp>
#include <qbuem/shm/shm_wait.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <sys/file.h>
#include <sys/stat.h>
#include <system_error>
#include <unistd.h>
#include <utility>
#include <variant>
#include <vector>

namespace qbuem {

/** @brief What `LinkOptions::on_change` tells of. */
enum class LinkChange : uint8_t {
  Connected,
  Lost,     ///< The connection. A `Link` tries again by itself.
  Opened,   ///< A module can be sent to. The text is its name.
  Different, ///< Something is not the same on both sides, and does no harm.
  Refused   ///< A module cannot be sent to. The text says why.
};

/** @brief For both ends. They need not be the same there. */
struct LinkOptions {
  /// Of a message with all that is in it but large blobs. The smaller of the two sides counts, and with shared memory also
  /// less than half of `ring`.
  size_t max_message = size_t{16} << 20U;
  /// `tcp:` and `unix:` only, bytes: so much of the blobs may wait to be sent, and so much of those that have come may still
  /// be in use, before no more are taken. The smaller of the two sides counts. With shared memory a `BlobPool` has a limit.
  size_t max_blobs = size_t{256} << 20U;
  /// Messages that may be on their way to one module, or wait because its inbox is full. The door decides.
  uint32_t window = 256;
  /// Bytes of shared memory for each direction of a connection. The client decides.
  size_t ring = size_t{1} << 20U;
  /// `tcp:` and `unix:`: after so long without a sign of life the connection is lost. With `shm:` the system says when the
  /// other process has ended; after `close()` one that takes nothing for so long is not waited for.
  std::chrono::milliseconds dead_after{5000};
  /// Refuse a module if anything is not the same on both sides. For tests.
  bool strict = false;
  /// Called on the thread of the link or the door. For a log. What it throws is ignored.
  std::function<void(LinkChange, std::string_view)> on_change{};
};

namespace msg::detail {

inline void tell_owner(const LinkOptions &options, LinkChange what, std::string_view text) noexcept {
  if (options.on_change) (void)qbuem::detail::guarded([&] { options.on_change(what, text); }); // the connection goes on
}

using qbuem::detail::Envelope;
using qbuem::detail::MsgTime;
using qbuem::detail::Port;

// ─── Where ───────────────────────────────────────────────────────────────────

struct Where {
  enum class Kind : uint8_t { Tcp, Unix, Shm } kind = Kind::Tcp;
  std::string name; ///< Host, path, or name of the shared memory.
  uint16_t port = 0;

  static Result<Where> parse(std::string_view s) {
    const auto bad = std::unexpected(std::make_error_code(std::errc::invalid_argument));
    const size_t colon = s.find(':');
    if (colon == std::string_view::npos || colon + 1 == s.size()) return bad;
    const std::string_view kind = s.substr(0, colon);
    std::string_view rest = s.substr(colon + 1);
    Where w;
    if (kind == "unix" || kind == "shm") {
      w.kind = kind == "shm" ? Kind::Shm : Kind::Unix;
      if (kind == "shm" && rest.find('/') != std::string_view::npos) return bad;
      w.name = kind == "shm" ? shm::detail::fifo_path(rest, "door") : std::string(rest);
      return w;
    }
    const size_t last = rest.rfind(':');
    if (kind != "tcp" || last == std::string_view::npos) return bad;
    const std::string_view port = rest.substr(last + 1);
    const auto [end, ec] = std::from_chars(port.data(), port.data() + port.size(), w.port);
    if (ec != std::errc{} || end != port.data() + port.size()) return bad;
    rest = rest.substr(0, last);
    if (rest.starts_with('[') && rest.ends_with(']')) rest = rest.substr(1, rest.size() - 2);
    if (rest.empty()) rest = "127.0.0.1"; // not everybody, just because somebody has forgotten to say whom
    w.name = rest;
    return w;
  }
};

/// The file is closed for others before anybody can connect.
inline Result<TcpListener> listen_for_this_user(const SocketAddr &address, const std::string &path) {
  sockaddr_storage a{};
  socklen_t size = 0;
  if (const auto r = address.to_sockaddr(a, size); !r) return std::unexpected(r.error());
  TcpListener l(net::make_socket(AF_UNIX, SOCK_STREAM, 0));
  if (l.fd() < 0 || ::bind(l.fd(), reinterpret_cast<const sockaddr *>(&a), size) != 0 || ::chmod(path.c_str(), 0600) != 0 || ::listen(l.fd(), SOMAXCONN) != 0)
    return qbuem::detail::system_failure();
  return l;
}
/// Who is at the other end of a socket in the file system? In a folder for all, such as /tmp, another user can have put one
/// there under our name. The administrator may do everything anyway.
inline bool is_same_user(int fd) noexcept {
  UnixSocket s(fd);
  const auto peer = s.peer();
  (void)s.release(); // it is not ours
  return peer && (peer->uid == ::geteuid() || peer->uid == 0);
}
inline Task<Result<TcpStream>> connect(const Where &where) {
  if (where.kind == Where::Kind::Tcp) co_return co_await connect_tcp(where.name, where.port); // whichever of its addresses answers
  const auto address = SocketAddr::from_unix(where.name.c_str());
  if (!address) co_return std::unexpected(address.error());
  auto s = co_await TcpStream::connect(*address);
  if (s && !is_same_user(s->fd())) co_return std::unexpected(std::make_error_code(std::errc::permission_denied));
  co_return s;
}

// ─── How a connection begins ─────────────────────────────────────────────────

struct Hello {
  static constexpr uint64_t kMagic = 0x31'47'53'4D'45'55'42'51; // "QBUEMSG1"
  uint64_t magic = kMagic;
  uint32_t version = 1;
  /// ShmPipes is only an answer to Shm: "I wake you through the pipes that came with it, and you me". Who knows none does not say it.
  enum : uint32_t { Socket = 0, Shm = 1, Lane = 2, ShmPipes = 3 };
  uint32_t kind = Socket;   ///< Lane: for the blobs of the connection `id`, which there is already.
  uint64_t id = 0;          ///< Of the connection, chosen at random by the client. Its rings are called after it.
  uint64_t ring = 0;        ///< Bytes of each.
  uint64_t max_message = 0; ///< That this side takes.
  uint64_t max_blobs = 0;
  uint64_t check = 0; ///< Of all before it. A wrong limit would be there as long as the connection.

  [[nodiscard]] uint64_t right_check() const noexcept {
    uint64_t h = 0xCBF29CE484222325; // FNV-1a
    for (const std::byte b : std::as_bytes(std::span(this, 1)).first(sizeof(Hello) - sizeof(check))) h = (h ^ static_cast<uint64_t>(b)) * 0x100000001B3;
    return h;
  }
  [[nodiscard]] Hello sealed() const noexcept {
    Hello h = *this;
    h.check = right_check();
    return h;
  }
  [[nodiscard]] bool is_right() const noexcept { return magic == kMagic && version == 1 && check == right_check(); }
};
static_assert(sizeof(Hello) == 56 && std::is_trivially_copyable_v<Hello>);

/// @param pipes To go with it, or null. The other side does not have to know what they are.
inline Task<Result<Hello>> exchange(TcpStream &stream, Hello mine, const shm::detail::WakePipes *pipes = nullptr) {
  mine = mine.sealed();
  std::span<const std::byte> left = std::as_bytes(std::span(&mine, 1));
  if (pipes != nullptr) {
    std::array<int, 4> fds{};
    std::ranges::transform(pipes->ends, fds.begin(), &qbuem::detail::Fd::get);
    const ssize_t n = qbuem::detail::send_files<fds.size()>(stream.fd(), fds, left); // nothing else has been sent, so there is room
    if (n > 0) left = left.subspan(static_cast<size_t>(n));
  }
  if (const auto r = co_await stream.write_all(left); !r) co_return std::unexpected(r.error());
  Hello other;
  if (const auto r = co_await stream.read_exact(std::as_writable_bytes(std::span(&other, 1))); !r) co_return std::unexpected(r.error());
  if (!other.is_right()) co_return std::unexpected(std::make_error_code(std::errc::protocol_error));
  co_return other;
}
/// The first Hello of a client, and what comes with it.
inline Task<Result<Hello>> first_hello(TcpStream &stream, bool may_have_pipes, shm::detail::WakePipes &pipes) {
  Hello h;
  std::span<std::byte> left = std::as_writable_bytes(std::span(&h, 1));
  if (may_have_pipes) {
    bool lost = false;
    size_t n = 0;
    const auto keep = [&](qbuem::detail::Fd fd) {
      if (n < pipes.ends.size()) pipes.ends[n] = std::move(fd);
      ++n;
    };
    const IoResult r = co_await async_try<EventType::Read>(stream.fd(), [&](int fd) { return qbuem::detail::receive_files(fd, left, keep, lost); });
    if (r.error != 0) co_return std::unexpected(std::error_code(r.error, std::system_category()));
    if (r.value == 0) co_return std::unexpected(std::make_error_code(std::errc::connection_reset));
    if (lost || n != pipes.ends.size() || !pipes.are_right()) pipes = {};
    left = left.subspan(static_cast<size_t>(r.value));
  }
  if (!left.empty())
    if (const auto r = co_await stream.read_exact(left); !r) co_return std::unexpected(r.error());
  if (!h.is_right()) co_return std::unexpected(std::make_error_code(std::errc::protocol_error));
  co_return h;
}
inline ConnectionLimits limits_for(size_t max_message, size_t max_blobs, std::chrono::milliseconds dead_after, const Hello &other) {
  return {.max_message = max_message,
          .max_message_out = std::min<size_t>(max_message, other.max_message),
          .max_blobs = max_blobs,
          .max_blobs_out = std::min<size_t>(max_blobs, other.max_blobs),
          .max_unsent = max_message + (size_t{1} << 20U),
          .dead_after = dead_after};
}
inline std::string ring_name(uint64_t id, char direction) {
  std::string s = "m";
  for (int i = 56; i >= 0; i -= 8) qbuem::detail::append_hex(s, static_cast<uint8_t>(id >> static_cast<unsigned>(i)));
  return s + direction;
}
inline constexpr std::chrono::seconds kHelloLimit{5};

/// Removes the name of a ring at the end. The client does that as soon as it has it, unless it was killed before.
class RingName {
public:
  RingName() = default;
  explicit RingName(std::string name) noexcept : name_(std::move(name)) {}
  RingName(RingName &&o) noexcept : name_(std::exchange(o.name_, {})) {}
  RingName &operator=(RingName &&o) noexcept {
    std::swap(name_, o.name_);
    return *this;
  }
  RingName(const RingName &) = delete;
  RingName &operator=(const RingName &) = delete;
  ~RingName() {
    if (!name_.empty()) (void)shm::SHMSender::unlink(name_);
  }

private:
  std::string name_;
};

/// What is asked for when a module is opened, and the answer.
struct MessageInfo {
  std::string name;
  bool is_question = false;
  std::vector<uint8_t> schema; ///< Of the message when it is asked for, of its answer in what comes back.
  bool is_known = true;        ///< In what comes back.
};
struct OpenRequest {
  std::string module;
  std::vector<MessageInfo> messages;
};
struct OpenAnswer {
  std::string problem; ///< Empty: it is open.
  uint32_t window = 0;
  std::vector<MessageInfo> messages;
};

/// Answers need not be structs.
template <typename A>
struct AnswerBox {
  static constexpr std::string_view kName = "answer";
  A value{};
};
template <>
struct AnswerBox<void> {
  static constexpr std::string_view kName = "answer";
};

template <Message T>
std::vector<uint8_t> schema_bytes() {
  std::vector<std::byte> b;
  schema_of<T>().write(b);
  const auto *const p = reinterpret_cast<const uint8_t *>(b.data());
  return {p, p + b.size()};
}
inline Result<Schema> schema_from(const std::vector<uint8_t> &bytes) {
  auto in = std::as_bytes(std::span(bytes));
  return Schema::read(in);
}

template <Message T>
Result<void> send_message(Connection &c, Frame f, const T &v) {
  const uint64_t size = size_of(v, true);
  if (size > c.max_message()) return std::unexpected(std::make_error_code(std::errc::message_size));
  f.size = static_cast<uint32_t>(size);
  const auto put = [&v](std::byte *to) { write(v, to, true); };
  if constexpr (has_blob<T>()) return c.send(f, put, attachments_of(v));
  else return c.send(f, put);
}
inline constexpr uint32_t kForEver = ~uint32_t{0};
inline uint32_t microseconds_until(MsgTime until) {
  if (until == MsgTime::max()) return kForEver;
  const auto left = std::chrono::duration_cast<std::chrono::microseconds>(until - std::chrono::steady_clock::now()).count();
  return static_cast<uint32_t>(std::clamp<int64_t>(left, 0, kForEver - 1));
}

template <typename P>
struct MessagesOf;
template <typename... Ms>
struct MessagesOf<Protocol<Ms...>> {
  static constexpr size_t count = sizeof...(Ms);
  static_assert(count <= 256, "a module that is reached through a link can have 256 messages at most");
  /// In a message or an answer.
  template <typename M>
  static consteval bool with_blob() {
    if constexpr (has_blob<M>()) return true;
    else if constexpr (Question<M>) return has_blob<AnswerBox<typename M::Answer>>();
    else return false;
  }
  static constexpr bool have_blobs = (with_blob<Ms>() || ...);
  /// `f.operator()<I, M>()` for each.
  template <typename F>
  static void each(F &&f) {
    [&]<size_t... I>(std::index_sequence<I...>) { (f.template operator()<I, Ms>(), ...); }(std::index_sequence_for<Ms...>{});
  }
};

// ─── The side that has the modules ───────────────────────────────────────────

/// One module, as one client sees it.
class Session {
public:
  Session() = default;
  Session(const Session &) = delete;
  Session &operator=(const Session &) = delete;
  virtual ~Session() = default;
  /// False: the client does what no client does.
  virtual bool take(const Frame &f, std::span<const std::byte> bytes, std::span<const Blob> blobs) = 0;
  /// Gives the inbox what it had no room for.
  virtual Task<Result<void>> forward() = 0;
  virtual void end() = 0;
};

/// A module behind a door.
class Module {
public:
  Module() = default;
  Module(const Module &) = delete;
  Module &operator=(const Module &) = delete;
  virtual ~Module() = default;
  virtual std::shared_ptr<Session> open(const std::shared_ptr<Connection> &c, uint8_t number, const OpenRequest &wanted, const LinkOptions &options,
                                        OpenAnswer &answer, std::vector<std::string> &differences) = 0;
};

template <typename A>
class AnswerToLink final : public qbuem::detail::AnswerSink<A> {
public:
  AnswerToLink(std::shared_ptr<Connection> c, uint32_t call) noexcept : connection_(std::move(c)), call_(call) {}
  void give(Result<A> answer) noexcept override {
    try {
      send(std::move(answer));
    } catch (...) { // no memory for this answer. There may be some for an error, which is small
      try {
        failed(std::make_error_code(std::errc::not_enough_memory));
      } catch (...) {
        connection_->end(); // see there
      }
    }
  }

private:
  void send(Result<A> answer) {
    if (!answer) return failed(answer.error());
    Result<void> sent;
    const Frame f{.size = 0, .type = 0, .kind = FrameKind::Answer, .priority = 0, .call = call_, .value = 0};
    if constexpr (std::is_void_v<A>) sent = send_message(*connection_, f, AnswerBox<void>{});
    else sent = send_message(*connection_, f, AnswerBox<A>{std::move(*answer)});
    if (!sent) failed(sent.error());
  }
  void failed(std::error_code e) {
    const Frame f{.size = 0, .type = 0, .kind = FrameKind::Failed, .priority = 0, .call = call_, .value = number_of(e)};
    // Without this one the client would wait for its whole time, and keep a place for the question: rather no connection.
    if (const auto r = connection_->send(f); !r && r.error() == std::errc::no_buffer_space) connection_->end();
  }
  std::shared_ptr<Connection> connection_;
  uint32_t call_;
};

template <typename P>
class SessionOf final : public Session {
  using Any = typename P::Any;
  using Decode = std::function<Result<Any>(const Frame &, std::span<const std::byte>, std::span<const Blob>, const std::shared_ptr<Connection> &)>;

public:
  SessionOf(const Address<P> &to, std::shared_ptr<Connection> c, uint8_t number, uint32_t window)
      : port_(qbuem::detail::port_of(to)), connection_(std::move(c)), number_(number), window_(window), waiting_(window) {}

  /// @returns What does not fit, or nothing.
  std::string prepare(const OpenRequest &wanted, OpenAnswer &answer, std::vector<std::string> &differences) {
    for (const MessageInfo &m : wanted.messages) {
      MessageInfo &mine = answer.messages.emplace_back();
      mine.name = m.name;
      mine.is_known = false;
      Decode &decode = decoders_.emplace_back();
      std::string problem;
      MessagesOf<P>::each([&]<size_t I, typename M>() {
        if (m.name != name_of<M>()) return;
        mine.is_known = true;
        mine.is_question = Question<M>;
        if (m.is_question != Question<M>) {
          problem = m.name + ": a question for one side, and an event for the other";
          return;
        }
        const auto schema = schema_from(m.schema);
        if (!schema) {
          problem = m.name + ": what it is made of cannot be read";
          return;
        }
        auto reader = std::make_shared<const Reader<M>>(*schema);
        if (!reader->ok()) problem = reader->problem();
        differences.insert(differences.end(), reader->differences().begin(), reader->differences().end());
        if constexpr (Question<M>) mine.schema = schema_bytes<AnswerBox<typename M::Answer>>();
        decode = [reader = std::move(reader)](const Frame &f, std::span<const std::byte> bytes, std::span<const Blob> blobs, const std::shared_ptr<Connection> &c) -> Result<Any> {
          if ((f.kind == FrameKind::Ask) != Question<M>) return std::unexpected(std::make_error_code(std::errc::bad_message));
          auto v = reader->read(bytes, blobs);
          if (!v) return std::unexpected(v.error());
          if constexpr (Question<M>) {
            using A = typename M::Answer;
            const auto until = f.value == kForEver ? MsgTime::max() : qbuem::detail::later(std::chrono::steady_clock::now(), std::chrono::duration<uint64_t, std::micro>(f.value));
            return Any(std::in_place_type<Envelope<M>>, std::move(*v), Reply<A>(qbuem::detail::recycled_shared<AnswerToLink<A>>(c, f.call)), until);
          } else {
            return Any(std::in_place_type<Envelope<M>>, std::move(*v));
          }
        };
      });
      if (!problem.empty()) return problem;
      if (!mine.is_known) differences.push_back(m.name + ": only the client knows it");
    }
    return {};
  }

  bool take(const Frame &f, std::span<const std::byte> bytes, std::span<const Blob> blobs) override {
    const size_t message = f.type & 0xFFU;
    if (message >= decoders_.size() || !decoders_[message] || f.priority > 2 || under_way_.fetch_add(1, std::memory_order_relaxed) >= window_) return false;
    auto any = decoders_[message](f, bytes, blobs, connection_);
    if (!any) return false; // they have agreed on what it is made of, so this is no other version
    const auto priority = static_cast<Priority>(f.priority);
    auto &before = waiting_with_[f.priority];
    if (before.load(std::memory_order_acquire) == 0) {
      const auto r = port_->push(*any, priority);
      if (r || r.error() != std::errc::no_buffer_space) {
        if (r) done(1);
        else gone(*any, r.error());
        return true;
      }
    }
    before.fetch_add(1, std::memory_order_relaxed);
    return waiting_.try_send({std::move(*any), priority}, priority); // it has room for a whole window
  }

  Task<Result<void>> forward() override {
    try {
      co_await forward_all();
    } catch (...) { // no memory: a message would be missing, and the window of the client would stay smaller for ever
      connection_->end();
    }
    co_return Result<void>{};
  }
  void end() override {
    stop_.request_stop();
    waiting_.close();
  }

private:
  Task<void> forward_all() {
    while (auto w = co_await waiting_.recv()) {
      const auto level = static_cast<size_t>(w->priority);
      const auto r = co_await with_stop(port_->push_until(std::move(w->any), w->priority, MsgTime::max()), stop_.get_token());
      waiting_with_[level].fetch_sub(1, std::memory_order_release);
      if (stop_.stop_requested()) break;
      if (r) done(1);
      else gone_away();
    }
  }
  struct Waiting {
    Any any;
    Priority priority;
  };
  /// The inbox has them. The client hears of it now and then, long before it has none left.
  void done(uint32_t n) {
    under_way_.fetch_sub(n, std::memory_order_relaxed);
    owed_ += n;
    if (owed_ < std::max<uint32_t>(window_ / 4, 1)) return;
    const auto r = connection_->send({.size = 0, .type = number_type(), .kind = FrameKind::Credit, .priority = 0, .call = 0, .value = owed_});
    if (!r && r.error() == std::errc::no_buffer_space) connection_->end(); // the client does not read what it is sent
    owed_ = 0;
  }
  void gone(Any &any, std::error_code e) {
    std::visit([e](auto &m) {
      if constexpr (requires { m.reply; }) m.reply(std::unexpected(e));
    }, any);
    gone_away();
  }
  void gone_away() {
    done(1);
    if (!std::exchange(said_gone_, true))
      (void)connection_->send({.size = 0, .type = number_type(), .kind = FrameKind::Gone, .priority = 0, .call = 0, .value = 0});
  }
  [[nodiscard]] uint16_t number_type() const noexcept { return static_cast<uint16_t>(number_ << 8U); }

  std::shared_ptr<Port<P>> port_;
  std::shared_ptr<Connection> connection_;
  uint8_t number_;
  uint32_t window_;
  std::vector<Decode> decoders_; ///< For each message of the client.
  std::atomic<uint32_t> under_way_{0};
  uint32_t owed_ = 0;
  bool said_gone_ = false;
  PriorityChannel<Waiting> waiting_;
  std::array<std::atomic<uint32_t>, 3> waiting_with_{};
  std::stop_source stop_;
};

template <typename P>
class ModuleOf final : public Module {
public:
  explicit ModuleOf(Address<P> a) noexcept : address_(std::move(a)) {}
  std::shared_ptr<Session> open(const std::shared_ptr<Connection> &c, uint8_t number, const OpenRequest &wanted, const LinkOptions &options,
                                OpenAnswer &answer, std::vector<std::string> &differences) override {
    auto s = std::make_shared<SessionOf<P>>(address_, c, number, options.window);
    answer.window = options.window;
    answer.problem = s->prepare(wanted, answer, differences);
    if (!answer.problem.empty()) return nullptr;
    return s;
  }

private:
  Address<P> address_;
};

// ─── The side that sends ─────────────────────────────────────────────────────

/// Questions that wait for an answer from the other side.
class Pending {
public:
  class Entry : public qbuem::detail::Recycled {
  public:
    Entry() = default;
    Entry(const Entry &) = delete;
    Entry &operator=(const Entry &) = delete;
    virtual ~Entry() = default;
    virtual void answer(std::span<const std::byte> bytes, std::span<const Blob> blobs) = 0;
    virtual void fail(std::error_code e) = 0;
  };

  /// Takes it only if that succeeds, and does not throw.
  std::optional<uint32_t> add(std::unique_ptr<Entry> &e) {
    const std::lock_guard lock(mu_);
    if (free_.empty()) {
      if (all_.size() > 0xFFFF) return std::nullopt;
      if (free_.capacity() <= all_.size()) free_.reserve(2 * all_.size() + 16); // so that all can come back without memory
      all_.emplace_back();
      free_.push_back(static_cast<uint16_t>(all_.size() - 1));
    }
    const uint16_t i = free_.back();
    free_.pop_back();
    all_[i].entry = std::move(e);
    return static_cast<uint32_t>(all_[i].round) << 16U | i;
  }
  std::unique_ptr<Entry> take(uint32_t call) {
    const std::lock_guard lock(mu_);
    const size_t i = call & 0xFFFFU;
    if (i >= all_.size() || all_[i].round != call >> 16U || !all_[i].entry) return nullptr;
    return take_at(i);
  }
  void fail_all(std::errc e) noexcept {
    for (size_t i = 0;; ++i) {
      std::unique_ptr<Entry> failed;
      {
        const std::lock_guard lock(mu_);
        while (i < all_.size() && !all_[i].entry) ++i;
        if (i >= all_.size()) return;
        failed = take_at(i);
      }
      failed->fail(std::make_error_code(e)); // without the lock: it may ask again
    }
  }

private:
  struct Place {
    std::unique_ptr<Entry> entry;
    uint16_t round = 0; ///< So that a late answer is not taken for that of the next question here.
  };
  std::unique_ptr<Entry> take_at(size_t i) noexcept {
    ++all_[i].round;
    free_.push_back(static_cast<uint16_t>(i));
    return std::move(all_[i].entry);
  }
  std::mutex mu_;
  std::vector<Place> all_;
  std::vector<uint16_t> free_;
};

template <typename A>
class PendingAnswer final : public Pending::Entry {
public:
  using Box = AnswerBox<A>;
  PendingAnswer(Reply<A> reply, std::shared_ptr<const Reader<Box>> reader) noexcept : reply_(std::move(reply)), reader_(std::move(reader)) {}
  void answer(std::span<const std::byte> bytes, std::span<const Blob> blobs) override {
    Result<Box> v = std::unexpected(std::make_error_code(std::errc::not_enough_memory));
    try {
      v = reader_->read(bytes, blobs);
    } catch (const std::bad_alloc &) {} // NOLINT(bugprone-empty-catch): that is the answer then
    if (!v) reply_(std::unexpected(v.error()));
    else if constexpr (std::is_void_v<A>) reply_(Result<void>{});
    else reply_(std::move(v->value));
  }
  void fail(std::error_code e) override { reply_(std::unexpected(e)); }
  Reply<A> give_back() noexcept { return std::move(reply_); }

private:
  Reply<A> reply_;
  std::shared_ptr<const Reader<Box>> reader_;
};

/// A module behind another's door, without its type.
class FarPortBase {
public:
  enum class State : uint8_t { Closed, Opening, Open, Refused };
  FarPortBase(std::string module, uint8_t number, std::shared_ptr<Pending> pending) : module_(std::move(module)), number_(number), pending_(std::move(pending)) {}
  FarPortBase(const FarPortBase &) = delete;
  FarPortBase &operator=(const FarPortBase &) = delete;
  virtual ~FarPortBase() = default;

  /// @returns Why it cannot be opened, or nothing.
  std::string connected(const std::shared_ptr<Connection> &c) {
    {
      const std::lock_guard lock(mu_);
      connection_ = c;
      state_ = State::Opening;
    }
    const auto r = send_message(*c, {.size = 0, .type = type_of(0), .kind = FrameKind::Open, .priority = 0, .call = 0, .value = 0}, wanted());
    if (r) return {};
    if (r.error() != std::errc::message_size) { // nobody would ever open it: from the beginning again
      c->end();
      return {};
    }
    const std::lock_guard lock(mu_);
    state_ = State::Refused;
    return module_ + ": what it is made of is more than max_message";
  }
  void lost() {
    const std::lock_guard lock(mu_);
    connection_.reset();
    state_ = State::Closed;
    wake(1);
  }
  /// @returns What does not fit, or nothing.
  std::string opened(const OpenAnswer &a, bool strict, std::vector<std::string> &differences) {
    std::string problem = a.problem;
    const std::lock_guard lock(mu_);
    if (state_ != State::Opening) return {};
    if (problem.empty()) problem = understand(a, differences);
    if (problem.empty() && strict && !differences.empty()) problem = differences.front();
    state_ = problem.empty() ? State::Open : State::Refused;
    room_ = a.window;
    wake(a.window);
    return problem;
  }
  void credit(uint32_t n) {
    const std::lock_guard lock(mu_);
    room_ += n;
    wake(n);
  }
  [[nodiscard]] State state() const {
    const std::lock_guard lock(mu_);
    return state_;
  }
  [[nodiscard]] const std::string &module() const noexcept { return module_; }
  [[nodiscard]] virtual bool needs_lane() const noexcept = 0;

protected:
  [[nodiscard]] virtual OpenRequest wanted() const = 0;
  virtual std::string understand(const OpenAnswer &a, std::vector<std::string> &differences) = 0;
  [[nodiscard]] uint16_t type_of(size_t message) const noexcept { return static_cast<uint16_t>(number_ << 8U | message); }
  void wake(uint32_t n) {
    for (uint32_t i = 0; i < n && has_room_.try_send(0); ++i) {}
  }

  mutable std::mutex mu_; ///< Of what follows. Whoever has it may take that of the connection or of `pending_`, and not the other way round.
  std::shared_ptr<Connection> connection_;
  State state_ = State::Closed;
  uint32_t room_ = 0;
  AsyncChannel<char> has_room_{64}; ///< Something in it: those who wait shall look again.

  const std::string module_;
  const uint8_t number_;
  const std::shared_ptr<Pending> pending_;
};

template <typename P>
class FarPort final : public Port<P>, public FarPortBase {
  using Any = typename P::Any;

public:
  using FarPortBase::FarPortBase;

  [[nodiscard]] bool needs_lane() const noexcept override { return MessagesOf<P>::have_blobs; }
  Result<void> push(Any &any, Priority priority) override {
    return std::visit([&](auto &m) { return push_one(m, any.index(), priority); }, any);
  }
  Task<Result<void>> push_until(Any any, Priority priority, MsgTime until) override {
    for (;;) {
      const auto r = push(any, priority);
      if (r || r.error() != std::errc::no_buffer_space) co_return r;
      // The connection may have no room though the module has, and nobody says when that changes.
      const auto soon = std::chrono::steady_clock::now() + std::chrono::milliseconds(10);
      (void)co_await has_room_.recv_until(std::min(until, soon));
      if (std::chrono::steady_clock::now() >= until) co_return push(any, priority);
    }
  }

private:
  static std::unexpected<std::error_code> error(std::errc e) { return std::unexpected(std::make_error_code(e)); }

  template <typename M>
  Result<void> push_one(Envelope<M> &e, size_t message, Priority priority) {
    const std::lock_guard lock(mu_);
    if (state_ != State::Open) return error(state_ == State::Refused ? std::errc::protocol_not_supported : std::errc::not_connected);
    if (!known_[message]) return error(std::errc::not_supported);
    if (room_ == 0) return error(std::errc::no_buffer_space);
    Frame f{.size = 0, .type = type_of(message), .kind = FrameKind::Tell, .priority = static_cast<uint8_t>(priority), .call = 0, .value = 0};
    if constexpr (Question<M>) {
      using A = typename M::Answer;
      f.kind = FrameKind::Ask;
      f.value = microseconds_until(e.until);
      auto entry = std::make_unique<PendingAnswer<A>>(std::move(e.reply), std::static_pointer_cast<const Reader<AnswerBox<A>>>(readers_[message]));
      PendingAnswer<A> &mine = *entry;
      std::unique_ptr<Pending::Entry> any = std::move(entry);
      std::optional<uint32_t> call;
      try {
        call = pending_->add(any);
      } catch (...) {
        e.reply = mine.give_back();
        throw;
      }
      if (!call) { // 65536 questions without an answer
        e.reply = mine.give_back();
        return error(std::errc::no_buffer_space);
      }
      f.call = *call;
    }
    const auto take_back = [&] {
      if constexpr (Question<M>)
        if (const auto p = pending_->take(f.call)) e.reply = static_cast<PendingAnswer<typename M::Answer> &>(*p).give_back();
    };
    try {
      const auto r = send_message(*connection_, f, e.message);
      if (r) --room_;
      else take_back();
      return r;
    } catch (...) { // it has not been sent, not even a part of it
      take_back();
      throw;
    }
  }

  [[nodiscard]] OpenRequest wanted() const override {
    OpenRequest r{.module = module_, .messages = {}};
    MessagesOf<P>::each([&]<size_t I, typename M>() {
      r.messages.push_back({.name = std::string(name_of<M>()), .is_question = Question<M>, .schema = schema_bytes<M>(), .is_known = true});
    });
    return r;
  }
  std::string understand(const OpenAnswer &a, std::vector<std::string> &differences) override {
    if (a.messages.size() != MessagesOf<P>::count) return module_ + ": an answer that is none";
    std::string problem;
    MessagesOf<P>::each([&]<size_t I, typename M>() {
      const MessageInfo &info = a.messages[I];
      known_[I] = info.is_known;
      if (!info.is_known) differences.push_back(std::string(name_of<M>()) + ": the module does not know it");
      if constexpr (Question<M>) {
        if (!info.is_known || !problem.empty()) return;
        using Box = AnswerBox<typename M::Answer>;
        const auto schema = schema_from(info.schema);
        if (!schema) {
          problem = std::string(name_of<M>()) + ": what its answer is made of cannot be read";
          return;
        }
        auto reader = std::make_shared<const Reader<Box>>(*schema);
        if (!reader->ok()) problem = std::string(name_of<M>()) + ", " + reader->problem();
        for (const auto &d : reader->differences()) differences.push_back(std::string(name_of<M>()) + ", " + d);
        readers_[I] = std::move(reader);
      }
    });
    return problem;
  }

  std::array<bool, MessagesOf<P>::count> known_{};
  std::array<std::shared_ptr<const void>, MessagesOf<P>::count> readers_{}; ///< Of the answers.
};

} // namespace msg::detail

// ─── Door ────────────────────────────────────────────────────────────────────

/**
 * @brief Lets other processes send to modules of this one: only to those that have been given to `open()`.
 *
 * To end: close the inboxes, wait until they are empty, then `close()`, and wait for `serve()`.
 */
class Door {
public:
  /// Limits, and whom to tell.
  using Options = LinkOptions;

  /**
   * @brief Where to listen: `tcp:HOST:PORT`, `unix:PATH`, or `shm:NAME` for processes on this machine.
   *
   * `tcp::7000` is 127.0.0.1, so only this machine; for all, say `tcp:0.0.0.0:7000`. Port 0 takes any that is free, see
   * `port()`. HOST is an address here, and no name. `unix:` and `shm:` are only for processes of the same user, and fail with
   * `address_in_use` if somebody has that door open already. What a killed process has left there is no hindrance. If the files
   * of the door are deleted while it is open, by a program that cleans up for example, it puts them there again within two seconds.
   */
  static Result<Door> listen(std::string_view where, Options options = {}) {
    using msg::detail::Where;
    auto w = Where::parse(where);
    if (!w) return std::unexpected(w.error());
    if (options.window == 0 || options.max_message < 1024 || options.max_message > kLargest || options.dead_after.count() < 4)
      return std::unexpected(std::make_error_code(std::errc::invalid_argument));
    auto c = std::make_shared<Core>();
    c->options = std::move(options);
    c->is_shm = w->kind == Where::Kind::Shm;
    Result<SocketAddr> address = std::unexpected(std::make_error_code(std::errc::invalid_argument));
    if (w->kind == Where::Kind::Tcp) {
      address = SocketAddr::from_ipv4(w->name == "localhost" ? "127.0.0.1" : w->name.c_str(), w->port);
      if (!address) address = SocketAddr::from_ipv6(w->name.c_str(), w->port);
    } else {
      if (auto r = c->take_path(w->name); !r) return std::unexpected(r.error());
      address = SocketAddr::from_unix(w->name.c_str());
    }
    if (!address) return std::unexpected(address.error());
    if (w->kind == Where::Kind::Tcp) {
      auto l = TcpListener::bind(*address, false);
      if (!l) return std::unexpected(l.error());
      c->listener = std::move(*l);
    } else if (const auto r = c->listen_at_path(); !r) {
      return std::unexpected(r.error());
    }
    return Door(std::move(c));
  }

  Door(Door &&) noexcept = default;
  Door &operator=(Door &&) noexcept = default;
  Door(const Door &) = delete;
  Door &operator=(const Door &) = delete;
  ~Door() {
    if (core_) core_->close();
  }

  /** @brief Let others send to this module, which they know by `name`. The last one with that name counts, for those who come later. */
  template <typename P>
  void open(std::string name, Address<P> module) {
    const std::lock_guard lock(core_->mu);
    core_->modules.insert_or_assign(std::move(name), std::make_shared<msg::detail::ModuleOf<P>>(std::move(module)));
  }

  /** @brief Does the work, on this thread, until `close()`. Once. */
  Task<void> serve() { return accept(core_); }
  /** @brief From any thread. Answers that have been given still arrive. */
  void close() { core_->close(); }
  /** @brief With `tcp:`: the port. */
  [[nodiscard]] uint16_t port() const {
    if (!core_->path.empty()) return 0;
    const auto a = core_->listener.local_address();
    return a ? a->port() : 0;
  }
  /** @brief Clients that are connected. */
  [[nodiscard]] size_t connections() const {
    const std::lock_guard lock(core_->mu);
    return core_->connections.size();
  }

private:
  friend class Link;
  using Connection = msg::detail::Connection;
  using Frame = msg::detail::Frame;
  using Kind = msg::detail::FrameKind;
  static constexpr size_t kLargest = size_t{1} << 30U;

  struct Core {
    Options options;
    bool is_shm = false;
    TcpListener listener{-1};
    std::stop_source stop;
    std::string path; ///< Of the socket, if it has one.
    std::string lock_path; ///< Made at the beginning, so that the end needs no memory.
    struct stat socket{}; ///< Which one there is ours.
    int lock_file = -1;
    std::mutex mu;
    std::map<std::string, std::shared_ptr<msg::detail::Module>, std::less<>> modules;
    std::vector<std::shared_ptr<Connection>> connections;
    std::map<uint64_t, std::weak_ptr<Connection>> by_id; ///< For lanes. Only for the thread of serve().

    Core() = default;
    Core(const Core &) = delete;
    Core &operator=(const Core &) = delete;
    ~Core() {
      if (lock_file < 0) return;
      if (is_there()) ::unlink(path.c_str());
      if (is_lock_there()) ::unlink(lock_path.c_str()); // while it is held: who has it open already looks again
::close(lock_file);
    }
    /// A socket that nobody listens at stays in the file system. The lock says whether somebody does, also after a kill -9.
    Result<void> take_path(const std::string &p) {
      std::string all = p;
      std::string name = p + ".lock";
      const auto fd = lock(name);
      if (!fd) return std::unexpected(fd.error());
      if (somebody_listens(p)) { // the file of the lock may have been deleted, and this is a new one
        ::close(*fd);
        return std::unexpected(std::make_error_code(std::errc::address_in_use));
      }
      path = std::move(all);
      lock_path = std::move(name);
      lock_file = *fd;
      ::unlink(p.c_str());
      return {};
    }
    static Result<int> lock(const std::string &name) {
      for (int i = 0; i < 100; ++i) {
        const int fd = ::open(name.c_str(), O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
        if (fd < 0) return qbuem::detail::system_failure();
        const int e = ::flock(fd, LOCK_EX | LOCK_NB) == 0 ? 0 : errno;
        if (e == 0 && is_file(fd, name)) return fd;
        ::close(fd);
        if (e != 0) return std::unexpected(std::make_error_code(e == EWOULDBLOCK ? std::errc::address_in_use : static_cast<std::errc>(e)));
      } // the one before has just removed it
      return std::unexpected(std::make_error_code(std::errc::address_in_use));
    }
    /// Whether that is the file of this name, and not one that has been deleted.
    static bool is_file(int fd, const std::string &name) noexcept {
      struct stat ours{};
      struct stat there{};
      return ::fstat(fd, &ours) == 0 && ::lstat(name.c_str(), &there) == 0 && ours.st_ino == there.st_ino && ours.st_dev == there.st_dev;
    }
    [[nodiscard]] bool is_lock_there() const noexcept { return is_file(lock_file, lock_path); }
    static bool somebody_listens(const std::string &p) {
      const auto address = SocketAddr::from_unix(p.c_str());
      sockaddr_storage a{};
      socklen_t size = 0;
      if (!address || !address->to_sockaddr(a, size)) return false;
      const int fd = net::make_socket(AF_UNIX, SOCK_STREAM, 0);
      if (fd < 0) return false;
      const bool is = ::connect(fd, reinterpret_cast<const sockaddr *>(&a), size) == 0 || errno == EAGAIN || errno == EINPROGRESS;
      ::close(fd);
      return is;
    }
    Result<void> listen_at_path() {
      const auto address = SocketAddr::from_unix(path.c_str());
      if (!address) return std::unexpected(address.error());
      auto l = msg::detail::listen_for_this_user(*address, path);
      if (!l) return std::unexpected(l.error());
      if (::lstat(path.c_str(), &socket) != 0) return qbuem::detail::system_failure();
      listener = std::move(*l);
      return {};
    }
    [[nodiscard]] bool is_there() const noexcept {
      struct stat now{};
      return ::lstat(path.c_str(), &now) == 0 && now.st_ino == socket.st_ino && now.st_dev == socket.st_dev;
    }
    /// Days after the start somebody may delete files that look old, or all of a user who has logged out. Then nobody new could
    /// come in any more, and a second door could be opened in the same place.
    void look_after_files() {
      if (!is_lock_there()) {
        const auto fd = lock(lock_path);
        if (!fd) return; // another one has the place now, or it is not possible at the moment
        ::close(std::exchange(lock_file, *fd));
      }
      struct stat now{};
      if (!is_there() && ::lstat(path.c_str(), &now) != 0 && errno == ENOENT) (void)listen_at_path(); // or the next time
    }
    void close() {
      stop.request_stop();
      for (size_t i = connections_now(); i-- > 0;) { // from the end, so that none is left out if one goes meanwhile
        std::shared_ptr<Connection> c;
        {
          const std::lock_guard lock(mu);
          if (i < connections.size()) c = connections[i];
        }
        if (c) c->end_when_sent();
      }
    }
    size_t connections_now() {
      const std::lock_guard lock(mu);
      return connections.size();
    }
    void say(LinkChange what, std::string_view text) const {
      msg::detail::tell_owner(options, what, text);
    }
  };

  explicit Door(std::shared_ptr<Core> c) noexcept : core_(std::move(c)) {}

  static Task<void> accept(std::shared_ptr<Core> core) {
    TaskGroup all;
    auto looked = std::chrono::steady_clock::now();
    while (!core->stop.stop_requested()) {
      bool well = false;
      try {
        if (!core->path.empty() && std::chrono::steady_clock::now() - looked >= std::chrono::seconds(1)) {
          core->look_after_files();
          looked = std::chrono::steady_clock::now();
        }
        Result<TcpStream> s = std::unexpected(std::make_error_code(std::errc::timed_out));
        if (core->path.empty()) s = co_await with_stop(core->listener.accept(), core->stop.get_token());
        else s = co_await with_timeout(with_stop(core->listener.accept(), core->stop.get_token()), std::chrono::seconds(1));
        if (core->stop.stop_requested()) break;
        if (!s && s.error() == std::errc::timed_out) continue;
        if (s && (core->path.empty() || msg::detail::is_same_user(s->fd()))) all.spawn(one(core, std::move(*s)));
        well = s.has_value();
      } catch (const std::bad_alloc &) {} // NOLINT(bugprone-empty-catch): this client is gone and will come again
      if (!well) co_await sleep(10); // too many files, for example
    }
    core->close(); // those that have come meanwhile
    co_await all.wait();
  }

  struct Begun {
    std::shared_ptr<Connection> connection; ///< None: it was a lane.
    uint64_t id = 0;
    msg::detail::RingName ring{};
  };
  static Task<Result<Begun>> begin(std::shared_ptr<Core> core, TcpStream stream) {
    using msg::detail::Hello;
    const Options &options = core->options;
    const auto bad = std::unexpected(std::make_error_code(std::errc::protocol_error));
    shm::detail::WakePipes pipes;
    const auto first = co_await msg::detail::first_hello(stream, core->is_shm && shm::detail::kPipesWakeFaster, pipes);
    if (!first) co_return std::unexpected(first.error());
    const Hello &h = *first;
    if ((h.kind == Hello::Shm) != core->is_shm || h.kind > Hello::Lane) co_return bad;
    const bool has_pipes = h.kind == Hello::Shm && pipes.ends[0].get() >= 0;
    const Hello mine = Hello{.kind = has_pipes ? Hello::ShmPipes : h.kind, .id = h.id, .ring = h.ring, .max_message = options.max_message, .max_blobs = options.max_blobs}.sealed();
    const auto limits = msg::detail::limits_for(options.max_message, options.max_blobs, options.dead_after, h);
    if (h.kind == Hello::Lane) {
      auto it = core->by_id.find(h.id);
      for (; it == core->by_id.end(); it = core->by_id.find(h.id)) co_await sleep(1); // faster than its connection. Not for ever
      const auto c = it->second.lock();
      if (!c) co_return bad;
      if (const auto r = co_await stream.write_all(std::as_bytes(std::span(&mine, 1))); !r) co_return std::unexpected(r.error());
      c->use_lane(std::move(stream));
      co_return Begun{};
    }
    if (core->by_id.contains(h.id)) co_return bad;
    Begun b{.connection = nullptr, .id = h.id};
    shm::SHMSender::Ptr out;
    shm::SHMReceiver::Ptr in;
    if (core->is_shm) {
      if (h.ring < 4096 || h.ring > kLargest) co_return bad;
      const std::string from = msg::detail::ring_name(h.id, 'a');
      auto i = shm::SHMReceiver::open(from);
      if (!i) co_return std::unexpected(i.error());
      const std::string to = msg::detail::ring_name(h.id, 'b');
      b.ring = msg::detail::RingName(to); // first: it may be made only half
      auto o = shm::SHMSender::create(to, h.ring);
      if (!o) co_return std::unexpected(o.error());
      in = std::move(*i);
      out = std::move(*o);
      if (has_pipes) {
        in->wake_through(std::move(pipes.ends[0]), std::move(pipes.ends[1]));
        out->wake_through(std::move(pipes.ends[2]), std::move(pipes.ends[3]));
      }
      (void)shm::SHMSender::unlink(from); // both have it, so nothing is left if we are killed
    } else {
      stream.set_nodelay(true);
    }
    if (const auto r = co_await stream.write_all(std::as_bytes(std::span(&mine, 1))); !r) co_return std::unexpected(r.error());
    if (out) b.connection = std::make_shared<Connection>(std::move(stream), limits, std::move(out), std::move(in));
    else b.connection = std::make_shared<Connection>(std::move(stream), limits);
    co_return b;
  }

  static Task<Result<void>> one(std::shared_ptr<Core> core, TcpStream stream) {
    auto begun = co_await with_stop(with_timeout(begin(core, std::move(stream)), msg::detail::kHelloLimit), core->stop.get_token());
    if (!begun || !begun->connection || core->by_id.contains(begun->id)) co_return Result<void>{};
    const std::shared_ptr<Connection> c = std::move(begun->connection);
    const Entered entered(*core, begun->id, c);
    if (core->stop.stop_requested()) c->end();
    std::map<uint8_t, std::shared_ptr<msg::detail::Session>> sessions;
    TaskGroup forwarding;
    core->say(LinkChange::Connected, {});
    try {
      co_await c->run([&](const Frame &f, std::span<const std::byte> bytes, std::span<const Blob> blobs) {
      const auto module = static_cast<uint8_t>(f.type >> 8U);
      if (f.kind == Kind::Ping) return true;
      if (f.kind == Kind::Tell || f.kind == Kind::Ask) {
        const auto s = sessions.find(module);
        return s != sessions.end() && s->second->take(f, bytes, blobs);
      }
      if (f.kind != Kind::Open || sessions.contains(module)) return false;
      const auto wanted = msg::Reader<msg::detail::OpenRequest>().read(bytes);
      if (!wanted || wanted->messages.size() > 256) return false;
      if (const auto s = open(*core, c, module, *wanted)) {
        sessions.emplace(module, s); // first: what is spawned needs it
        forwarding.spawn(s->forward());
      }
      return true;
    });
    } catch (const std::bad_alloc &) { // it has not even begun
      c->end();
    }
    for (const auto &[number, s] : sessions) s->end();
    co_await forwarding.wait();
    core->say(LinkChange::Lost, {});
    co_return Result<void>{};
  }
  /// In the lists of the door, as long as this is there.
  struct Entered {
    Entered(Core &to, uint64_t number, const std::shared_ptr<Connection> &c) : core(to), id(number), connection(c.get()) {
      const std::lock_guard lock(core.mu);
      core.connections.push_back(c);
      try {
        core.by_id.emplace(id, c);
      } catch (...) {
        core.connections.pop_back();
        throw;
      }
    }
    Entered(const Entered &) = delete;
    Entered &operator=(const Entered &) = delete;
    ~Entered() {
      core.by_id.erase(id);
      const std::lock_guard lock(core.mu);
      std::erase_if(core.connections, [this](const auto &c) { return c.get() == connection; });
    }
    Core &core;
    uint64_t id;
    const Connection *connection;
  };
  static std::shared_ptr<msg::detail::Session> open(Core &core, const std::shared_ptr<Connection> &c, uint8_t number, const msg::detail::OpenRequest &wanted) {
    std::shared_ptr<msg::detail::Module> module;
    {
      const std::lock_guard lock(core.mu);
      if (const auto it = core.modules.find(wanted.module); it != core.modules.end()) module = it->second;
    }
    msg::detail::OpenAnswer answer;
    std::vector<std::string> differences;
    std::shared_ptr<msg::detail::Session> s;
    if (!module) answer.problem = wanted.module + ": there is no such module";
    else s = module->open(c, number, wanted, core.options, answer, differences);
    if (core.options.strict && answer.problem.empty() && !differences.empty()) answer.problem = differences.front();
    if (!answer.problem.empty()) {
      s.reset();
      answer.messages.clear();
      core.say(LinkChange::Refused, answer.problem);
    } else {
      for (const auto &d : differences) core.say(LinkChange::Different, d);
      core.say(LinkChange::Opened, wanted.module);
    }
    const Frame f{.size = 0, .type = static_cast<uint16_t>(number << 8U), .kind = Kind::Opened, .priority = 0, .call = 0, .value = 0};
    auto sent = msg::detail::send_message(*c, f, answer);
    if (!sent && sent.error() == std::errc::message_size) {
      s.reset();
      sent = msg::detail::send_message(*c, f, msg::detail::OpenAnswer{.problem = wanted.module + ": what it is made of is more than max_message", .window = 0, .messages = {}});
    }
    if (!sent) c->end(); // the client would wait for it for ever
    return s;
  }

  std::shared_ptr<Core> core_;
};

// ─── Link ────────────────────────────────────────────────────────────────────

/** @brief A connection to a `Door`, which is made again whenever it is lost. All modules behind that door share it. */
class Link {
public:
  /// Limits, and whom to tell.
  using Options = LinkOptions;

  /** @brief `tcp:HOST:PORT`, `unix:PATH` or `shm:NAME`. Nobody need be there yet: `run()` connects. */
  static Result<Link> to(std::string_view where, Options options = {}) {
    auto w = msg::detail::Where::parse(where);
    if (!w) return std::unexpected(w.error());
    if (options.max_message < 1024 || options.max_message > Door::kLargest || options.ring < 4096 || options.ring > Door::kLargest || options.dead_after.count() < 4)
      return std::unexpected(std::make_error_code(std::errc::invalid_argument));
    auto c = std::make_shared<Core>();
    c->options = std::move(options);
    c->where = std::move(*w);
    return Link(std::move(c));
  }

  Link(Link &&) noexcept = default;
  Link &operator=(Link &&) noexcept = default;
  Link(const Link &) = delete;
  Link &operator=(const Link &) = delete;
  ~Link() {
    if (core_) core_->close();
  }

  /** @brief The module that the other side has called `name`. At any time; at most 256 for a link, so keep it. */
  template <typename P>
  Address<P> address(std::string name) {
    std::shared_ptr<msg::detail::FarPort<P>> port;
    std::shared_ptr<Connection> c;
    std::string problem;
    {
      const std::lock_guard lock(core_->mu);
      if (core_->ports.size() > 255) return {};
      port = std::make_shared<msg::detail::FarPort<P>>(std::move(name), static_cast<uint8_t>(core_->ports.size()), core_->pending);
      core_->ports.push_back(port);
      c = core_->connection;
      try {
        if (c) problem = port->connected(c);
      } catch (...) {
        core_->ports.pop_back();
        throw;
      }
      if (port->needs_lane()) (void)core_->lane_needed.try_send(0);
    }
    if (!problem.empty()) core_->say(LinkChange::Refused, problem);
    return Address<P>(std::move(port));
  }

  /** @brief Does the work, on this thread, until `close()`. Once. */
  Task<void> run() { return keep(core_); }

  /**
   * @brief Wait until all modules that were asked for can be sent to.
   *
   * `timed_out` if that takes too long, `protocol_not_supported` if one has been refused: `on_change` has the reason.
   */
  Task<Result<void>> ready(std::chrono::nanoseconds limit) const { return wait_until_ready(core_, detail::msg_time_after(limit)); }

  /** @brief From any thread. Who waits for an answer has `connection_reset`. */
  void close() { core_->close(); }

private:
  using Connection = msg::detail::Connection;
  using Frame = msg::detail::Frame;
  using Kind = msg::detail::FrameKind;
  using PortState = msg::detail::FarPortBase::State;

  struct Core {
    Options options;
    msg::detail::Where where;
    std::stop_source stop;
    std::shared_ptr<msg::detail::Pending> pending = std::make_shared<msg::detail::Pending>();
    std::mutex mu;
    std::vector<std::shared_ptr<msg::detail::FarPortBase>> ports;
    std::shared_ptr<Connection> connection;
    uint64_t id = 0; ///< Of the connection.
    SocketAddr server; ///< Of the connection, if it is `tcp:`.
    AsyncChannel<char> lane_needed{1};

    void close() {
      stop.request_stop();
      std::shared_ptr<Connection> c;
      {
        const std::lock_guard lock(mu);
        c = connection;
      }
      if (c) c->end_when_sent();
    }
    /// Whoever waits for an answer hears of it now.
    void lost() noexcept {
      {
        const std::lock_guard lock(mu);
        connection.reset();
        for (const auto &p : ports) p->lost();
      }
      pending->fail_all(std::errc::connection_reset);
      say(LinkChange::Lost, {});
    }
    std::vector<std::shared_ptr<msg::detail::FarPortBase>> all_ports() {
      const std::lock_guard lock(mu);
      return ports;
    }
    bool is_connected() {
      const std::lock_guard lock(mu);
      return connection && !connection->is_over();
    }
    std::shared_ptr<msg::detail::FarPortBase> port(const Frame &f) {
      const std::lock_guard lock(mu);
      const size_t i = f.type >> 8U;
      return i < ports.size() ? ports[i] : nullptr;
    }
    void say(LinkChange what, std::string_view text) const {
      msg::detail::tell_owner(options, what, text);
    }
  };

  explicit Link(std::shared_ptr<Core> c) noexcept : core_(std::move(c)) {}

  static Task<Result<void>> wait_until_ready(std::shared_ptr<Core> core, msg::detail::MsgTime until) {
    for (;;) {
      const auto ports = core->all_ports();
      // It may have ended a moment ago, and the modules do not know yet.
      bool all = ports.empty() || core->is_connected();
      for (const auto &p : ports) {
        const PortState s = p->state();
        if (s == PortState::Refused) co_return std::unexpected(std::make_error_code(std::errc::protocol_not_supported));
        all = all && s == PortState::Open;
      }
      if (all) co_return Result<void>{};
      if (std::chrono::steady_clock::now() >= until) co_return std::unexpected(std::make_error_code(std::errc::timed_out));
      co_await sleep(1);
    }
  }

  static Task<Result<std::shared_ptr<Connection>>> connect(std::shared_ptr<Core> core) {
    using msg::detail::Where;
    const Options &o = core->options;
    const auto limits = [&o](const msg::detail::Hello &other) { return msg::detail::limits_for(o.max_message, o.max_blobs, o.dead_after, other); };
    auto stream = co_await msg::detail::connect(core->where);
    if (!stream) co_return std::unexpected(stream.error());
    if (core->where.kind == Where::Kind::Tcp) {
      sockaddr_storage peer{};
      socklen_t size = sizeof(peer);
      if (::getpeername(stream->fd(), reinterpret_cast<sockaddr *>(&peer), &size) != 0) co_return qbuem::detail::system_failure();
      core->server = SocketAddr::from_sockaddr(peer);
    }
    msg::detail::Hello mine{.max_message = o.max_message, .max_blobs = o.max_blobs};
    if (const auto r = crypto::random_fill({reinterpret_cast<uint8_t *>(&mine.id), sizeof(mine.id)}); !r) co_return std::unexpected(r.error());
    core->id = mine.id;
    if (core->where.kind != Where::Kind::Shm) {
      if (core->where.kind == Where::Kind::Tcp) stream->set_nodelay(true);
      const auto other = co_await msg::detail::exchange(*stream, mine);
      if (!other) co_return std::unexpected(other.error());
      co_return std::make_shared<Connection>(std::move(*stream), limits(*other));
    }
    mine.kind = msg::detail::Hello::Shm;
    mine.ring = o.ring;
    const Rings names(mine.id); // removes them again
    auto out = shm::SHMSender::create(names.out, mine.ring);
    if (!out) co_return std::unexpected(out.error());
    shm::detail::WakePipes pipes;
    const bool has_pipes = shm::detail::kPipesWakeFaster && pipes.make();
    const auto other = co_await msg::detail::exchange(*stream, mine, has_pipes ? &pipes : nullptr);
    if (!other) co_return std::unexpected(other.error());
    auto in = shm::SHMReceiver::open(names.in);
    if (!in) co_return std::unexpected(in.error());
    if (has_pipes && other->kind == msg::detail::Hello::ShmPipes) {
      (*out)->wake_through(std::move(pipes.ends[0]), std::move(pipes.ends[1]));
      (*in)->wake_through(std::move(pipes.ends[2]), std::move(pipes.ends[3]));
    }
    co_return std::make_shared<Connection>(std::move(*stream), limits(*other), std::move(*out), std::move(*in));
  }
  struct Rings {
    explicit Rings(uint64_t id) : out(msg::detail::ring_name(id, 'a')), in(msg::detail::ring_name(id, 'b')) {}
    Rings(const Rings &) = delete;
    Rings &operator=(const Rings &) = delete;
    ~Rings() {
      (void)shm::SHMSender::unlink(out);
      (void)shm::SHMSender::unlink(in);
    }
    std::string out;
    std::string in;
  };

  /// The second socket of a connection, as soon as a module could need it.
  static Task<Result<void>> open_lane(std::shared_ptr<Core> core, std::shared_ptr<Connection> c, std::stop_token over) {
    try {
      (void)co_await with_stop(core->lane_needed.recv(), over);
      if (over.stop_requested()) co_return Result<void>{};
      auto lane = co_await with_stop(with_timeout(connect_lane(core), msg::detail::kHelloLimit), over);
      if (lane) c->use_lane(std::move(*lane));
      else c->end();
    } catch (const std::bad_alloc &) {
      c->end();
    }
    co_return Result<void>{};
  }
  static Task<Result<TcpStream>> connect_lane(std::shared_ptr<Core> core) {
    // A name may stand for several servers: this has to be the one that knows our connection.
    const bool is_tcp = core->where.kind == msg::detail::Where::Kind::Tcp;
    auto connecting = is_tcp ? TcpStream::connect(core->server) : Step<Result<TcpStream>>(msg::detail::connect(core->where));
    auto stream = co_await connecting;
    if (!stream) co_return std::unexpected(stream.error());
    if (const auto r = co_await msg::detail::exchange(*stream, {.kind = msg::detail::Hello::Lane, .id = core->id}); !r) co_return std::unexpected(r.error());
    co_return std::move(*stream);
  }

  static Task<void> keep(std::shared_ptr<Core> core) {
    using std::chrono::milliseconds;
    constexpr milliseconds kLongest{1000};
    qbuem::detail::GrowingPause pause(milliseconds(10), kLongest); // not all clients at the same moment, when a server comes back
    const std::stop_token stop = core->stop.get_token();
    while (!stop.stop_requested()) {
      std::shared_ptr<Connection> c;
      try {
        if (auto r = co_await with_stop(with_timeout(connect(core), msg::detail::kHelloLimit), stop)) c = std::move(*r);
      } catch (const std::bad_alloc &) {} // NOLINT(bugprone-empty-catch): like any other failure, it tries again
      if (c) {
        const auto begun = std::chrono::steady_clock::now();
        core->say(LinkChange::Connected, {});
        try {
          co_await one(core, c);
        } catch (const std::bad_alloc &) {} // NOLINT(bugprone-empty-catch): and from the beginning again
        c->end();
        core->lost();
        if (std::chrono::steady_clock::now() - begun > kLongest) pause.reset();
      }
      if (stop.stop_requested()) break;
      const auto nap = pause.next();
      bool no_memory = false;
      try {
        (void)co_await with_stop(sleep(nap), stop);
      } catch (const std::bad_alloc &) {
        no_memory = true;
      }
      if (no_memory) co_await sleep(nap); // needs none
    }
  }
  static Task<void> one(std::shared_ptr<Core> core, std::shared_ptr<Connection> c) {
    TaskGroup lane;
    std::stop_source over;
    try {
      std::vector<std::string> problems;
      {
        const std::lock_guard lock(core->mu);
        core->connection = c;
        for (const auto &p : core->ports) {
          if (auto problem = p->connected(c); !problem.empty()) problems.push_back(std::move(problem));
          if (p->needs_lane()) (void)core->lane_needed.try_send(0);
        }
      }
      for (const auto &p : problems) core->say(LinkChange::Refused, p);
      if (core->stop.stop_requested()) c->end();
      if (core->where.kind != msg::detail::Where::Kind::Shm) lane.spawn(open_lane(core, c, over.get_token()));
      co_await c->run([&core](const Frame &f, std::span<const std::byte> bytes, std::span<const Blob> blobs) { return heard(*core, f, bytes, blobs); });
    } catch (const std::bad_alloc &) {
      c->end();
    }
    over.request_stop();
    co_await lane.wait();
  }
  static bool heard(Core &core, const Frame &f, std::span<const std::byte> bytes, std::span<const Blob> blobs) {
    switch (f.kind) {
    case Kind::Answer:
    case Kind::Failed: {
      const auto e = core.pending->take(f.call);
      if (!e) return false; // each is answered once
      if (f.kind == Kind::Answer) e->answer(bytes, blobs);
      else e->fail(msg::detail::error_with(f.value));
      return true;
    }
    case Kind::Ping: return true;
    case Kind::Credit:
      if (const auto p = core.port(f)) p->credit(f.value);
      return true;
    case Kind::Gone:
      if (const auto p = core.port(f)) p->lost();
      return true;
    case Kind::Opened: {
      const auto p = core.port(f);
      const auto a = msg::Reader<msg::detail::OpenAnswer>().read(bytes);
      if (!p || !a) return false;
      std::vector<std::string> differences;
      const std::string problem = p->opened(*a, core.options.strict, differences);
      for (const auto &d : differences) core.say(LinkChange::Different, d);
      core.say(problem.empty() ? LinkChange::Opened : LinkChange::Refused, problem.empty() ? p->module() : problem);
      return true;
    }
    case Kind::Tell:
    case Kind::Ask:
    case Kind::Open: break;
    }
    return false;
  }

  std::shared_ptr<Core> core_;
};

} // namespace qbuem

/** @} */
