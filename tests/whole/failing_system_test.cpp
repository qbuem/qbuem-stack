// What happens when the system says no: each call that the library makes fails once where it hurts. It has to be reported,
// nothing may be lost or left open, and the next try has to work.

#include "quiet_port.hpp"
#include "faults.hpp"
#include "http2_client.hpp"

#include <qbuem/core/dispatcher.hpp>
#include <qbuem/core/numa.hpp>
#include <qbuem/core/offload_pool.hpp>
#include <qbuem/core/platform_reactor.hpp>
#ifdef QBUEM_HAS_IOURING
#include <qbuem/core/io_uring_reactor.hpp>
#endif
#include <qbuem/core/slab.hpp>
#include <qbuem/crypto/random_pool.hpp>
#include <qbuem/io/async_file.hpp>
#include <qbuem/net/acceptor.hpp>
#include <qbuem/net/dns.hpp>
#include <qbuem/net/tcp_listener.hpp>
#include <qbuem/net/tcp_stream.hpp>
#include <qbuem/net/unix_socket.hpp>
#include <qbuem/shm/shm_broadcast.hpp>
#include <qbuem/shm/shm_byte_channel.hpp>
#include <qbuem/shm/shm_call.hpp>
#include <qbuem/shm/shm_channel.hpp>
#include <qbuem/tracing/sampler.hpp>
#include <qbuem/transport/plain_transport.hpp>

#include <chrono>
#include <filesystem>
#include <future>
#include <memory>
#include <optional>
#include <string>
#include <thread>

using namespace qbuem;
using namespace qbuem::shm;
using namespace std::chrono_literals;
using faults::Fault;
using faults::NoMemory;

namespace {

struct Name {
  std::string s = "qf" + std::to_string(::getpid()) + "." + std::to_string(++count);
  ~Name() {
    (void)SHMSegment::unlink(s);
    (void)SHMServer::unlink(s);
    (void)SHMPublisher<int>::unlink(s);
  }
  operator std::string_view() const { return s; } // NOLINT(google-explicit-constructor)
  static inline int count = 0;
};
std::error_code system_error(int e) { return {e, std::system_category()}; }
int open_files() {
  int n = 0;
  for (int fd = 0; fd < 1024; ++fd) n += ::fcntl(fd, F_GETFD) >= 0 ? 1 : 0;
  return n;
}

struct Directory {
  std::string p = testing::TempDir() + "qf" + std::to_string(::getpid()) + "." + std::to_string(++count);
  Directory() { std::filesystem::create_directories(p); }
  Directory(const Directory &) = delete;
  Directory &operator=(const Directory &) = delete;
  ~Directory() { std::filesystem::remove_all(p); }
  [[nodiscard]] const std::string &path() const { return p; }
  static inline int count = 0;
};

/// Run a coroutine on a reactor, and give back what it returns.
template <typename F>
auto on_reactor(F make) {
  using R = typename decltype(make())::value_type;
  Dispatcher d(1);
  std::promise<R> result;
  d.spawn([](F &f, std::promise<R> &p) -> Task<void> { p.set_value(co_await f()); }(make, result));
  std::jthread t([&] { d.run(); });
  auto f = result.get_future();
  if (f.wait_for(30s) != std::future_status::ready) std::abort();
  d.stop();
  t.join();
  return f.get();
}
template <typename Pred>
bool eventually(Pred p) {
  for (const auto end = std::chrono::steady_clock::now() + 20s; std::chrono::steady_clock::now() < end;) {
    if (p()) return true;
    std::this_thread::sleep_for(200us);
  }
  return p();
}
/// A server that takes connections and leaves them alone.
struct Listening {
  TcpListener l = std::move(*TcpListener::bind(*SocketAddr::from_ipv4("127.0.0.1", quiet_port())));
  SocketAddr address;
  Listening() {
    sockaddr_storage s{};
    socklen_t n = sizeof(s);
    EXPECT_EQ(::getsockname(l.fd(), reinterpret_cast<sockaddr *>(&s), &n), 0);
    address = SocketAddr::from_sockaddr(s);
  }
};

} // namespace

// ─── Shared memory ───────────────────────────────────────────────────────────

/// Any of the four ways to make something in shared memory: `make(name)` gives the error, or none.
template <typename Make>
void check_making(Make make) {
  for (const char *call : {"shm_open", "shm_open-create", "mkfifo"}) {
    const Name name;
    const int before = open_files();
    {
      const Fault f(call, EMFILE);
      EXPECT_EQ(make(name), system_error(EMFILE)) << call;
      EXPECT_EQ(f.hits(), 1) << call;
    }
    EXPECT_EQ(open_files(), before) << call;
    EXPECT_FALSE(make(name)) << call << ", afterwards";
  }
  // Somebody has begun and was killed: it is waited for a while, and then made again.
  const Name name;
  const auto begun = SHMSegment::create(name, 65536);
  ASSERT_TRUE(begun);
  EXPECT_FALSE(make(name));
}

TEST(FailingSystem, MakingAChannel) {
  check_making([](std::string_view n) -> std::error_code {
    const auto r = SHMChannel<int>::open_or_create(n, 16);
    return r ? std::error_code() : r.error();
  });
}
TEST(FailingSystem, MakingAByteChannel) {
  check_making([](std::string_view n) -> std::error_code {
    const auto r = SHMSender::create(n, 256);
    return r ? std::error_code() : r.error();
  });
}
TEST(FailingSystem, MakingAServer) {
  check_making([](std::string_view n) -> std::error_code {
    const auto r = SHMServer::create(n, {.calls = 2, .max_request = 64, .max_response = 64});
    return r ? std::error_code() : r.error();
  });
}
TEST(FailingSystem, MakingAPublisher) {
  for (const char *call : {"shm_open", "shm_open-create"}) {
    const Name name;
    {
      const Fault f(call, EMFILE);
      const auto p = SHMPublisher<int>::create(name, 16);
      ASSERT_FALSE(p);
      EXPECT_EQ(p.error(), system_error(EMFILE));
    }
    EXPECT_TRUE(SHMPublisher<int>::create(name, 16));
  }
}

TEST(FailingSystem, ASubscriberThatCannotBeWokenLooksByItself) {
  const Name name;
  auto p = *SHMPublisher<int>::create(name, 16);
  auto s = *SHMSubscriber<int>::open(name);
  std::atomic<int> got{0};
  Dispatcher d(1);
  d.spawn([](SHMSubscriber<int> &from, std::atomic<int> &to) -> Task<void> {
    while (const auto v = co_await from.recv()) to = *v;
  }(*s, got));
  std::jthread t([&] { d.run(); });
  std::this_thread::sleep_for(50ms); // so that it sleeps
  std::vector<int> all;              // no more files for this process
  for (int fd = ::open("/dev/null", O_RDONLY); fd >= 0; fd = ::open("/dev/null", O_RDONLY)) all.push_back(fd);
  p->publish(7);
  for (const int fd : all) ::close(fd);
  EXPECT_TRUE(eventually([&] { return got == 7; }));
  s->stop();
  d.stop();
}

TEST(FailingSystem, AnAnswerWithoutMemoryForItsWaiter) {
  const Name name;
  auto s = *SHMServer::create(name, {.calls = 2, .max_request = 64, .max_response = 64});
  auto c = *SHMClient::open(name);
  std::jthread serves([&] {
    auto all = s->serve([](std::string_view t) {
      std::this_thread::sleep_for(20ms); // so that the client has to wait
      return std::string(t) + "!";
    });
    (void)all.resume();
  });
  // Warm: the frames of the coroutines come from memory that was used before.
  const auto ask = [&](std::string_view text) {
    std::string got;
    auto t = [](SHMClient &from, std::string_view what, std::string &to) -> Task<void> {
      const auto r = co_await from.call(what);
      to = r ? std::string(r->text()) : r.error().message();
    }(*c, text, got);
    const NoMemory none(sizeof(shm::detail::WakeFifo));
    (void)t.resume();
    return got;
  };
  EXPECT_EQ(ask("one"), "one!");
  EXPECT_EQ(ask("two"), "two!");
  s->stop();
}

// ─── Sockets ─────────────────────────────────────────────────────────────────

TEST(FailingSystem, Sockets) {
  const int before = open_files();
  {
    const Fault f("listen", EADDRINUSE);
    const auto l = TcpListener::bind(*SocketAddr::from_ipv4("127.0.0.1", 0));
    ASSERT_FALSE(l);
    EXPECT_EQ(l.error(), std::errc::address_in_use);
  }
#ifndef __linux__ // there it is a flag of the call that makes the socket
  for (int skip = 0; skip < 2; ++skip) {
    const Fault f("fcntl", EINVAL, skip, 1);
    EXPECT_EQ(net::make_socket(AF_INET, SOCK_STREAM, 0), -1);
    EXPECT_EQ(errno, EINVAL);
  }
  {
    const Fault f("fcntl", EINVAL);
    EXPECT_EQ(net::make_socket_blocking_cloexec(AF_INET, SOCK_STREAM, 0), -1);
    EXPECT_EQ(errno, EINVAL);
  }
  {
    const Listening server;
    const int client = net::make_socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_storage to{};
    socklen_t n{};
    ASSERT_TRUE(server.address.to_sockaddr(to, n));
    (void)::connect(client, reinterpret_cast<sockaddr *>(&to), n);
    pollfd p{.fd = server.l.fd(), .events = POLLIN, .revents = 0};
    ASSERT_EQ(::poll(&p, 1, 10'000), 1);
    const Fault f("fcntl", EINVAL);
    EXPECT_EQ(net::accept_nonblock_cloexec(server.l.fd(), nullptr, nullptr), -1);
    EXPECT_EQ(errno, EINVAL);
    ::close(client);
  }
#endif
  EXPECT_EQ(open_files(), before);
}

TEST(FailingSystem, ConnectionsOverTcp) {
  const Listening server;
  const auto connects = [&]() -> Task<Result<TcpStream>> { co_return co_await TcpStream::connect(server.address); };
  {
    const Fault f("connect", ENETUNREACH);
    const auto s = on_reactor(connects);
    ASSERT_FALSE(s);
    EXPECT_EQ(s.error(), std::errc::network_unreachable);
  }
  {
    const Fault f("connect-now", EINPROGRESS); // some systems are done at once on the same machine
    EXPECT_TRUE(on_reactor(connects));
  }
}

TEST(FailingSystem, TheFirstOfTwoAddressesFailsAtOnce) {
  const Listening server;
  const Fault f("connect", ENETUNREACH);
  const auto s = on_reactor([&]() -> Task<Result<TcpStream>> { co_return co_await connect_tcp("localhost", server.address.port()); });
  // The second one is for IPv6, where nobody listens. What counts is the error of the first.
  ASSERT_FALSE(s);
  EXPECT_EQ(s.error(), std::errc::network_unreachable);
  EXPECT_EQ(f.hits(), 1);
}

TEST(FailingSystem, UnixSocketsThatTakeTheirTime) {
  const Directory dir;
  const std::string path = dir.path() + "/s";
  const auto server = UnixSocket::bind(path);
  ASSERT_TRUE(server);
  const auto connects = [&]() -> Task<Result<UnixSocket>> { co_return co_await UnixSocket::connect(path); };
  const Fault later("connect-later", EINPROGRESS);
  EXPECT_TRUE(on_reactor(connects));
  EXPECT_EQ(later.hits(), 1);
}

TEST(FailingSystem, DescriptorsThatGetLost) {
  std::array<int, 2> ends{};
  ASSERT_EQ(::socketpair(AF_UNIX, SOCK_STREAM, 0, ends.data()), 0);
  for (const int fd : ends) ASSERT_EQ(net::set_nonblock_cloexec(fd), 0);
  UnixSocket a(ends[0]);
  UnixSocket b(ends[1]);
  const int before = open_files();
  const Fault f("recvmsg", EMFILE);
  const auto r = on_reactor([&]() -> Task<Result<UnixSocket::Received>> {
    const std::array<int, 2> out{0, 1};
    const std::array<std::byte, 1> text{};
    if (const auto sent = co_await a.send_fds(out, text); !sent) co_return std::unexpected(sent.error());
    std::array<int, 2> in{};
    std::array<std::byte, 8> to{};
    co_return co_await b.recv_fds(in, to);
  });
  ASSERT_FALSE(r);
  EXPECT_EQ(r.error(), std::errc::too_many_files_open);
  EXPECT_EQ(open_files(), before) << "those that did arrive are closed";
}

TEST(FailingSystem, ClosingATransport) {
  const auto r = on_reactor([]() -> Task<Result<void>> {
    PlainTransport t(net::make_socket(AF_INET, SOCK_STREAM, 0));
    const Fault f("close", EIO);
    const auto first = co_await t.close();
    const auto again = co_await t.close();
    EXPECT_TRUE(again) << "it is closed all the same";
    co_return first;
  });
  ASSERT_FALSE(r);
  EXPECT_EQ(r.error(), system_error(EIO));
}

#ifdef __linux__
constexpr const char *kWatching = "epoll_ctl";
#else
constexpr const char *kWatching = "kevent64";
#endif

#ifdef __linux__
TEST(FailingSystem, AStreamThatCannotWait) {
  std::array<int, 2> ends{};
  ASSERT_EQ(::socketpair(AF_UNIX, SOCK_STREAM, 0, ends.data()), 0);
  for (const int fd : ends) ASSERT_EQ(net::set_nonblock_cloexec(fd), 0);
  TcpStream s(ends[0]);
  std::array<std::byte, 8> to{};
  const auto r = on_reactor([&]() -> Task<Result<size_t>> {
    const Fault f(kWatching, ENOSPC);
    co_return co_await s.read(to); // there is nothing
  });
  ASSERT_FALSE(r);
  EXPECT_EQ(r.error(), system_error(ENOSPC));
  ::close(ends[1]);
}

TEST(FailingSystem, AnAcceptorThatCannotWait) {
  Acceptor acceptor;
  const auto r = on_reactor([&]() -> Task<Result<void>> {
    const Fault f(kWatching, ENOSPC);
    co_return co_await acceptor.run(*SocketAddr::from_ipv4("127.0.0.1", 0), [](int fd, const SocketAddr &) { ::close(fd); });
  });
  ASSERT_FALSE(r);
  EXPECT_EQ(r.error(), system_error(ENOSPC));
}
#endif

// ─── Reactors and threads ────────────────────────────────────────────────────

TEST(FailingSystem, ReactorsThatCannotBeMade) {
  const int before = open_files();
#ifdef __linux__
  const std::array<std::pair<const char *, int>, 4> ways{{{"eventfd", 0}, {"timerfd_create", 0}, {kWatching, 0}, {kWatching, 1}}};
#else
  const std::array<std::pair<const char *, int>, 1> ways{{{kWatching, 0}}};
#endif
  for (const auto &[call, skip] : ways) {
    const Fault f(call, EMFILE, skip);
    try {
      (void)make_reactor(ReactorKind::Default);
      ADD_FAILURE() << call;
    } catch (const std::system_error &e) {
      EXPECT_EQ(e.code(), system_error(EMFILE)) << call;
    }
    EXPECT_EQ(open_files(), before) << call;
  }
  EXPECT_TRUE(make_reactor(ReactorKind::Default));
}

TEST(FailingSystem, APoolWithoutThreads) {
  OffloadPool pool(2);
  std::atomic<int> ran{0};
  {
    const Fault f("pthread_create", EAGAIN);
    EXPECT_THROW((void)pool.submit([&] { ++ran; }), std::system_error);
  }
  EXPECT_EQ(pool.queued(), 0U) << "whoever was told that it failed must not see it run";
  EXPECT_TRUE(pool.submit([&] { ++ran; }));
  pool.shutdown();
  EXPECT_EQ(ran, 1);
}

#ifdef __linux__
TEST(FailingSystem, RandomNumbers) {
  std::array<uint8_t, 16> some{};
  {
    const Fault f("getrandom", EINTR);
    EXPECT_TRUE(crypto::random_fill(some)) << "a signal is no failure";
    EXPECT_EQ(f.hits(), 1);
  }
  const Fault f("getrandom", ENOSYS, 0, 1000);
  EXPECT_FALSE(crypto::random_fill(some));
  // A thread of its own, which has none in store.
  std::thread([] {
    tracing::ProbabilitySampler sampler(1.0);
    EXPECT_EQ(sampler.should_sample({}), tracing::SamplingDecision::DROP);
  }).join();
}
#endif

/// More names than are kept: one of the old ones goes.
TEST(FailingSystem, ManyNames) {
  DnsResolver::keep_for(1h);
  EXPECT_TRUE(on_reactor([]() -> Task<Result<bool>> {
    for (int i = 0; i < 1100; ++i) {
      auto r = co_await DnsResolver::resolve(std::to_string(i) + faults::kKnownNames, 80);
      if (!r) co_return std::unexpected(r.error());
    }
    co_return true;
  }));
  DnsResolver::keep_for(0s);
}

TEST(FailingSystem, NodesOfMemory) {
  const Directory dir;
  const auto write = [&](const std::string &name, const std::string &text) {
    std::filesystem::create_directories(std::filesystem::path(dir.path() + "/" + name).parent_path());
    std::FILE *f = std::fopen((dir.path() + "/" + name).c_str(), "w");
    std::fputs(text.c_str(), f);
    std::fclose(f);
  };
  EXPECT_EQ(numa_node_count(dir.path()), 1);
#ifdef __linux__
  write("online", "0-1\n");
  write("node0/cpulist", "0-1\n");
  write("node1/cpulist", "2-3,5000\n");
  EXPECT_EQ(numa_node_count(dir.path()), 2);
  const auto map = cpu_to_numa_map(dir.path());
  ASSERT_EQ(map.size(), 5001U);
  EXPECT_EQ(map[1], 0);
  EXPECT_EQ(map[2], 1);
  EXPECT_EQ(map[5000], 1);
  // One worker on one CPU.
  Dispatcher d(1);
  const int cpu = allowed_cpus().back();
  EXPECT_TRUE(pin_reactor_to_cpu(d, 0, cpu));
  EXPECT_FALSE(pin_reactor_to_cpu(d, 1, cpu));
  EXPECT_FALSE(pin_reactor_to_cpu(d, 0, 100'000));
  std::atomic<int> where{-1};
  d.post_to(0, [&] { where = ::sched_getcpu(); });
  std::jthread t([&] { d.run(); });
  EXPECT_TRUE(eventually([&] { return where != -1; }));
  EXPECT_EQ(where, cpu);
  d.stop();
#endif
}

// ─── Memory ──────────────────────────────────────────────────────────────────

TEST(FailingSystem, ASlabWithoutMemory) {
  qbuem::detail::Slab<int, 64> slab;
  {
    const NoMemory none(256);
    EXPECT_EQ(slab.allocate(), slab.kNone);
  }
  EXPECT_EQ(slab.size(), 0U);
  EXPECT_EQ(slab.allocate(), 0U);
}

TEST(FailingSystem, TwoReadersOfAFileBeginAtTheSameTime) {
  const Directory dir;
  const std::string path = dir.path() + "/f";
  std::FILE *out = std::fopen(path.c_str(), "w");
  std::fputs("text", out);
  std::fclose(out);
  const auto r = on_reactor([&]() -> Task<Result<size_t>> {
    auto f = co_await AsyncFile::open(path, O_RDONLY);
    if (!f) co_return std::unexpected(f.error());
    std::array<std::byte, 4> a{};
    std::array<std::byte, 4> b{};
    // The second one comes while the first is making what they share.
    std::function<void()> second = [&] { (void)f->read_at(b, 0); };
    faults::NoMemory::before = &second;
    const auto n = co_await f->read_at(a, 0);
    EXPECT_EQ(static_cast<char>(a[0]), 't');
    co_return n;
  });
  ASSERT_TRUE(r) << r.error().message();
  EXPECT_EQ(*r, 4U);
}

class FailingServer : public testing::TestWithParam<NamedReactor> {
protected:
  FailingServer() : app(1, GetParam().second) {
    app.set_signal_handling(false);
    app.get("/ok", [](const Request &, Response &res) { res.body("ok"); });
    // Memory runs out when the head is put together.
    app.get("/huge", [this](const Request &, Response &res) {
      for (int i = 0; i < 20; ++i) res.header("X-" + std::to_string(i), std::string(5'000, 'x'));
      none.emplace(50'000);
    });
  }
  ~FailingServer() override {
    app.stop();
    thread.join();
  }
  uint16_t run() {
    thread = std::thread([this] { EXPECT_TRUE(app.listen(0)); });
    while (app.port() == 0) std::this_thread::sleep_for(1ms);
    return app.port();
  }
  std::optional<NoMemory> none;
  App app;
  std::thread thread;
};
INSTANTIATE_TEST_SUITE_P(Reactors, FailingServer, testing::ValuesIn(kinds()), [](const auto &i) { return i.param.first; });

/// The other streams of the connection do not notice.
TEST_P(FailingServer, AStreamWithoutMemoryEndsAlone) {
  app.get("/parts", AsyncHandler([this](const Request &, Response &res) -> Task<void> {
    res.chunk(std::string(60'000, 'x'));
    co_await res.flush(); // from now on there is memory for what is sent
    res.chunk(std::string(60'000, 'x'));
    co_await sleep(1); // so that somebody waits for the end already, which takes memory as well
    ::qbuem::detail::ThreadRecycler::memory.end(); // what coroutines have left behind would do for the next one
    none.emplace(1); // to wait until the client takes the rest takes some
  }));
  h2test::Client c(run());
  c.give_back = false; // no more than 65,535 bytes
  testing::capture_stderr();
  const auto a = c.ask(h2test::get("/parts"));
  EXPECT_NE(testing::captured_stderr().find("[ERROR] stream: "), std::string::npos);
  EXPECT_LT(a.body.size(), 120'000U);
  EXPECT_EQ(a.reset, static_cast<int64_t>(Http2Error::InternalError));
}

/// In the middle of what is sent: nobody could tell where the next frame begins. It must not stay either, silent for ever.
TEST_P(FailingServer, AConnectionWithoutMemoryForItsOutputEnds) {
  app.get("/late", AsyncHandler([this](const Request &, Response &res) -> Task<void> {
    res.chunk(std::string(50'000, 'x'));
    co_await sleep(1);
    none.emplace(10'000);
  }));
  app.get("/first", AsyncHandler([this](const Request &, Response &res) -> Task<void> {
    res.header("X-Large", std::string(10'000, 'x'));
    res.chunk("one");
    co_await sleep(1);
    none.emplace(10'000);
    co_await res.flush();
    EXPECT_FALSE(res.is_stream_open());
  }));
  app.get("/whole", AsyncHandler([this](const Request &, Response &res) -> Task<void> {
    res.header("X-Large", std::string(10'000, 'x'));
    co_await sleep(1);
    none.emplace(10'000);
  }));
  app.get("/now", [this](const Request &, Response &res) {
    res.header("X-Large", std::string(10'000, 'x'));
    none.emplace(10'000);
  });
  const uint16_t port = run();
  for (const char *path : {"/late", "/first", "/whole", "/now"}) {
    h2test::Client c(port);
    const auto begin = std::chrono::steady_clock::now();
    testing::capture_stderr();
    const uint32_t id = c.send(h2test::get(path));
    while (!c.answers[id].ended && c.step()) {}
    EXPECT_NE(testing::captured_stderr().find("[ERROR] connection: "), std::string::npos) << path;
    EXPECT_FALSE(c.answers[id].ended) << path;
    EXPECT_LT(std::chrono::steady_clock::now() - begin, 5s) << path;
    h2test::Client other(port);
    EXPECT_EQ(other.ask(h2test::get("/ok")).body, "ok") << path;
  }
}

TEST_P(FailingServer, AConnectionWithoutMemoryEndsAlone) {
  const uint16_t port = run();
  const auto ask = [&](const std::string &path) {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = htons(port);
    EXPECT_EQ(::connect(fd, reinterpret_cast<sockaddr *>(&a), sizeof(a)), 0);
    const std::string q = "GET " + path + " HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n";
    EXPECT_EQ(blocking_write(fd, q.data(), q.size()), static_cast<ssize_t>(q.size()));
    std::string all;
    std::array<char, 4096> part{};
    for (ssize_t n = 0; (n = blocking_read(fd, part.data(), part.size())) > 0;) all.append(part.data(), static_cast<size_t>(n));
    ::close(fd);
    return all;
  };
  testing::capture_stderr();
  EXPECT_FALSE(ask("/huge").starts_with("HTTP/1.1 200"));
  EXPECT_NE(testing::captured_stderr().find("[ERROR] connection: "), std::string::npos);
  EXPECT_TRUE(ask("/ok").starts_with("HTTP/1.1 200"));
}

#ifdef __linux__
TEST(FailingSystem, AUringOfAnOldKernel) {
  if (kinds().size() < 2) SKIP_TEST() << "no io_uring here";
  const int before = open_files();
  const Fault f("io_uring-setup", ENOSYS);
  EXPECT_NE(make_reactor(ReactorKind::IoUring)->name(), "io_uring") << "another one takes its place";
  EXPECT_EQ(f.hits(), 1);
  EXPECT_EQ(open_files(), before);
}
#ifdef QBUEM_HAS_IOURING
TEST(FailingSystem, AUringWithoutBuffersOfTheKernel) {
  if (kinds().size() < 2) SKIP_TEST() << "no io_uring here";
  const auto r = make_reactor(ReactorKind::IoUring);
  const Fault f("io_uring", ENOMEM);
  auto *uring = dynamic_cast<IOUringReactor *>(r.get());
  ASSERT_NE(uring, nullptr);
  const int before = open_files();
  EXPECT_FALSE(uring->register_buf_ring(1, 4096, 8));
  EXPECT_EQ(f.hits(), 1);
  EXPECT_TRUE(uring->register_buf_ring(1, 4096, 8));
  EXPECT_EQ(open_files(), before);
}
#endif
#endif
