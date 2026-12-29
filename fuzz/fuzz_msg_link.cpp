// The other end of a link is somebody else: a door with a client that sends anything, and a link to a server that does. Whatever
// comes is taken, or the connection ends. Nobody waits for ever, and nothing reaches the module that is not right.
#include <qbuem/core/reactor.hpp>
#include <qbuem/msg/link.hpp>

#include <algorithm>
#include <chrono>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <memory>
#include <span>
#include <string>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <vector>

using namespace qbuem;
using namespace std::chrono_literals;

namespace fz {
struct Event {
  int32_t n = 0;
  std::string text;
  std::vector<uint16_t> list;
};
struct Ask {
  using Answer = std::string;
  std::string text;
};
struct Large {
  using Answer = Blob;
  Blob bytes;
};
using Api = Protocol<Event, Ask, Large>;
} // namespace fz

namespace {

using namespace msg::detail;
using Bytes = std::vector<std::byte>;

void require(bool ok, int line = __builtin_LINE()) {
  if (ok) return;
  std::fprintf(stderr, "line %d, errno %d\n", line, errno);
  std::abort();
}
unsigned seen = 0;
void look(std::span<const std::byte> b) { // at each byte, so that ASan sees them
  for (const std::byte x : b) seen += static_cast<unsigned>(x);
}

struct Module {
  void on(fz::Event &e) {
    look(std::as_bytes(std::span(e.text)));
    look(std::as_bytes(std::span(e.list)));
  }
  std::string on(fz::Ask &a) { return a.text + "!"; }
  Blob on(fz::Large &l) {
    look(l.bytes.bytes());
    return l.bytes;
  }
};

template <typename T>
void add(Bytes &to, const T &v) {
  const auto b = std::as_bytes(std::span(&v, 1));
  to.insert(to.end(), b.begin(), b.end());
}
void add(Bytes &to, Frame f, const Bytes &body) {
  f.size = static_cast<uint32_t>(body.size());
  add(to, sealed(f));
  to.insert(to.end(), body.begin(), body.end());
}

struct Given {
  const uint8_t *data;
  size_t size;
  uint8_t byte() {
    if (size == 0) return 0;
    --size;
    return *data++;
  }
  uint32_t word() { return byte() | static_cast<uint32_t>(byte()) << 8U; }
  Bytes bytes(size_t n) {
    n = std::min(n, size);
    const auto *const p = reinterpret_cast<const std::byte *>(data);
    data += n, size -= n;
    return {p, p + n};
  }
  /// Frames, so that the fuzzer does not have to find out about lengths; and sometimes the length is wrong.
  Bytes frames() {
    Bytes out;
    for (int i = 0; i < 40 && size > 0; ++i) {
      const uint8_t what = byte();
      Frame f{.size = 0,
              .type = static_cast<uint16_t>(what >> 6U | (what == 0xFF ? 0x100 : 0)),
              .kind = static_cast<FrameKind>(what % 11),
              .priority = static_cast<uint8_t>(byte() & 0x83U),
              .call = byte(),
              .value = word()};
      Bytes body = bytes(byte());
      if ((f.priority & kWithBlobs) != 0 && what % 2 == 0) add(body, uint32_t{1} + (what >> 7U));
      add(out, f, body);
      if (what == 0x7F) add(out, sealed({.size = word() << 8U, .type = 0, .kind = FrameKind::Tell, .priority = 0, .call = 0, .value = 0}));
      if (what == 0x7E && !out.empty()) out[word() % out.size()] ^= std::byte{1};
    }
    return out;
  }
};

const std::string kPath = "/tmp/qfl" + std::to_string(::getpid());

int raw_socket(sockaddr_un &a, const std::string &path) {
  const int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
  require(fd >= 0);
  a.sun_family = AF_UNIX;
  require(path.size() < sizeof(a.sun_path));
  std::memcpy(a.sun_path, path.c_str(), path.size() + 1);
  require(::fcntl(fd, F_SETFL, O_NONBLOCK) == 0);
#ifdef SO_NOSIGPIPE
  const int on = 1;
  ::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof(on));
#endif
  return fd;
}
void send_now(int fd, const Bytes &b) { // what has no room is not sent
#ifdef SO_NOSIGPIPE
  (void)::send(fd, b.data(), b.size(), 0);
#else
  (void)::send(fd, b.data(), b.size(), MSG_NOSIGNAL);
#endif
}
void take_all(int fd) {
  char part[4096];
  while (::recv(fd, part, sizeof(part), 0) > 0) {}
}

struct World {
  std::unique_ptr<Reactor> reactor = make_reactor();
  int began = 0, ended = 0;
  Inbox<fz::Api> box{8};
  Module module;
  std::optional<Door> door;
  std::vector<Task<void>> tasks;
  LinkOptions options() {
    return {.max_message = 4096, .max_blobs = 8192, .window = 8, .dead_after = 40ms, .on_change = [this](LinkChange c, std::string_view) {
              began += c == LinkChange::Connected ? 1 : 0;
              ended += c == LinkChange::Lost ? 1 : 0;
            }};
  }
  World() {
    Reactor::set_current(reactor.get());
    auto d = Door::listen("unix:" + kPath, options());
    require(d.has_value());
    door.emplace(std::move(*d));
    door->open("m", box.address());
    tasks.push_back(box.serve(module));
    tasks.push_back(door->serve());
    for (auto &t : tasks) (void)t.resume();
  }
  void turn(int n) {
    for (int i = 0; i < n; ++i) (void)reactor->poll(0);
  }
  template <typename F>
  void until(F f) { // somebody waits for ever if this does not come true
    const auto end = std::chrono::steady_clock::now() + 4s;
    while (!f()) {
      require(std::chrono::steady_clock::now() < end);
      (void)reactor->poll(1);
    }
  }
};

/// `from` is a client of the door.
void to_door(World &w, Given in, uint8_t how) {
  sockaddr_un a{};
  const int fd = raw_socket(a, kPath);
  require(::connect(fd, reinterpret_cast<const sockaddr *>(&a), sizeof(a)) == 0);
  Bytes out;
  static uint64_t id = 0;
  if ((how & 4U) != 0) add(out, Hello{.id = ++id, .max_message = 4096, .max_blobs = 8192}.sealed());
  if ((how & 8U) != 0) {
    static const Bytes open = [] {
      OpenRequest o{.module = "m", .messages = {}};
      MessagesOf<fz::Api>::each([&]<size_t I, typename M>() {
        o.messages.push_back({.name = std::string(msg::name_of<M>()), .is_question = Question<M>, .schema = schema_bytes<M>(), .is_known = true});
      });
      return msg::to_bytes(o);
    }();
    add(out, {.size = 0, .type = 0, .kind = FrameKind::Open, .priority = 0, .call = 0, .value = 0}, open);
  }
  int lane = -1;
  if ((how & 16U) != 0) { // the socket for blobs
    lane = raw_socket(a, kPath);
    require(::connect(lane, reinterpret_cast<const sockaddr *>(&a), sizeof(a)) == 0);
    Bytes l;
    add(l, Hello{.kind = Hello::Lane, .id = id}.sealed());
    for (int i = 0; i < 4; ++i) {
      const Bytes blob = in.bytes(in.byte());
      add(l, sealed_size(static_cast<uint64_t>(blob.size() + (blob.size() == 77 ? in.word() : 0))));
      l.insert(l.end(), blob.begin(), blob.end());
    }
    send_now(lane, l);
  }
  const Bytes f = (how & 32U) != 0 ? in.bytes(in.size) : in.frames();
  out.insert(out.end(), f.begin(), f.end());
  send_now(fd, out);
  w.turn(6);
  take_all(fd);
  w.turn(2);
  ::close(fd);
  if (lane >= 0) ::close(lane);
  w.turn(4);
  w.until([&] { return w.began == w.ended; });
}

/// `from` is a server that a link has found.
void to_link(World &w, Given in, uint8_t how) {
  static const std::string path = kPath + "s";
  static const int listener = [] {
    sockaddr_un a{};
    ::unlink(path.c_str());
    const int fd = raw_socket(a, path);
    require(::bind(fd, reinterpret_cast<const sockaddr *>(&a), sizeof(a)) == 0 && ::listen(fd, 16) == 0);
    return fd;
  }();
  auto link = Link::to("unix:" + path, w.options());
  require(link.has_value());
  const auto to = link->address<fz::Api>("m");
  auto run = link->run();
  (void)run.resume();
  int answered = 0;
  const auto ask = [](Address<fz::Api> m, int &n) -> Task<void> {
    for (int i = 0; i < 3; ++i) {
      if (const auto r = co_await m.ask(fz::Ask{"x"}, 30ms)) look(std::as_bytes(std::span(*r)));
      if (const auto r = co_await m.ask(fz::Large{Blob(Bytes(10))}, 30ms)) look(r->bytes());
    }
    ++n;
  };
  int fd = -1;
  w.until([&] { return (fd = ::accept(listener, nullptr, nullptr)) >= 0; });
  require(::fcntl(fd, F_SETFL, O_NONBLOCK) == 0);
  Bytes out;
  if ((how & 4U) != 0) add(out, Hello{.max_message = 4096, .max_blobs = 8192}.sealed());
  if ((how & 8U) != 0) {
    static const Bytes opened = [] {
      OpenAnswer o{.problem = "", .window = 8, .messages = {}};
      MessagesOf<fz::Api>::each([&]<size_t I, typename M>() {
        o.messages.push_back({.name = std::string(msg::name_of<M>()), .is_question = Question<M>, .schema = {}, .is_known = true});
        if constexpr (Question<M>) o.messages.back().schema = schema_bytes<AnswerBox<typename M::Answer>>();
      });
      return msg::to_bytes(o);
    }();
    add(out, {.size = 0, .type = 0, .kind = FrameKind::Opened, .priority = 0, .call = 0, .value = 0}, opened);
  }
  send_now(fd, out);
  w.turn(4);
  auto asking = ask(to, answered);
  (void)asking.resume();
  w.turn(2);
  send_now(fd, (how & 32U) != 0 ? in.bytes(in.size) : in.frames());
  w.turn(4);
  link->close();
  ::close(fd);
  w.until([&] { return run.await_ready() && answered == 1; });
  for (int other = 0; (other = ::accept(listener, nullptr, nullptr)) >= 0;) ::close(other); // the lane, or once more
  w.until([&] { return w.began == w.ended; });
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
  static World world;
  static const bool cleans = std::atexit([] {
    ::unlink(kPath.c_str());
    ::unlink((kPath + "s").c_str());
    ::unlink((kPath + ".lock").c_str());
  }) == 0;
  (void)cleans;
  if (size == 0) return 0;
  if (Reactor::current() != world.reactor.get()) Reactor::set_current(world.reactor.get());
  const uint8_t how = data[0];
  const Given in{data + 1, size - 1};
  if ((how & 3U) == 0) to_link(world, in, how);
  else to_door(world, in, how);
  return 0;
}
