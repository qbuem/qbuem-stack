// Files, file ends of pipelines, sending files to sockets, BufferedReader, socket options.

#include "test.hpp"

#include "reactor_kinds.hpp"

#include <qbuem/core/cancel.hpp>
#include <qbuem/core/dispatcher.hpp>
#include <qbuem/io/async_file.hpp>
#include <qbuem/io/buffered_reader.hpp>
#include <qbuem/io/file_stream.hpp>
#include <qbuem/io/socket_opts.hpp>
#include <qbuem/io/zero_copy.hpp>
#include <qbuem/net/tcp_listener.hpp>
#include <qbuem/net/unix_socket.hpp>
#include <qbuem/pipeline/static_pipeline.hpp>

#include <atomic>
#include <fstream>
#include <memory>
#include <numeric>
#include <random>
#include <string>
#include <thread>

using namespace qbuem;
using namespace std::chrono_literals;

#define CO_ASSERT(x)       \
  if (!(x)) {              \
    ADD_FAILURE() << #x;   \
    co_return;             \
  }

namespace {

std::span<const std::byte> bytes(std::string_view s) { return std::as_bytes(std::span(s)); }
std::string_view text(std::span<const std::byte> b) { return {reinterpret_cast<const char *>(b.data()), b.size()}; }

std::string noise(size_t n) {
  std::mt19937 rng(static_cast<unsigned>(n));
  std::string s(n, ' ');
  for (char &c : s) c = static_cast<char>(rng());
  return s;
}

class File : public testing::TestWithParam<NamedReactor> {
protected:
  std::unique_ptr<Reactor> reactor = make_reactor(GetParam().second);
  std::string path = testing::TempDir() + "qbuem_file_" + std::to_string(::getpid());
  void SetUp() override { Reactor::set_current(reactor.get()); }
  void TearDown() override {
    ::unlink(path.c_str());
    reactor.reset();
    Reactor::set_current(nullptr);
  }
  void run(Task<void> t) {
    t.resume();
    const auto end = std::chrono::steady_clock::now() + 20s;
    while (!t.await_ready() && std::chrono::steady_clock::now() < end) (void)reactor->poll(10);
    EXPECT_TRUE(t.await_ready()) << "it hangs";
  }
};

TEST_P(File, ReadAndWrite) {
  run([](std::string p) -> Task<void> {
    EXPECT_EQ((co_await AsyncFile::open(p, O_RDONLY)).error(), std::errc::no_such_file_or_directory);
    EXPECT_EQ((co_await AsyncFile::open(p + std::string("\0x", 2), O_RDONLY)).error(), std::errc::invalid_argument);
    auto f = co_await AsyncFile::open(p, O_RDWR | O_CREAT);
    CO_ASSERT(f);
    EXPECT_NE(::fcntl(f->fd(), F_GETFD) & FD_CLOEXEC, 0);
    const std::string data = noise(3'000'001);
    auto n = co_await f->write_at(bytes(data), 0);
    CO_ASSERT(n);
    EXPECT_EQ(*n, data.size());
    EXPECT_EQ(*f->size(), data.size());
    EXPECT_TRUE(co_await f->sync());

    std::string back(data.size() + 100, '\0');
    n = co_await f->read_at(std::as_writable_bytes(std::span(back)), 0);
    CO_ASSERT(n);
    EXPECT_EQ(*n, data.size()) << "stops at the end";
    EXPECT_TRUE(back.starts_with(data));
    n = co_await f->read_at(std::as_writable_bytes(std::span(back)), 10'000'000);
    CO_ASSERT(n);
    EXPECT_EQ(*n, 0U);
    n = co_await f->read_at({}, 0);
    CO_ASSERT(n);
    EXPECT_EQ(*n, 0U);

    std::vector<std::array<std::byte, 1000>> many(200);
    std::vector<Task<Result<size_t>>> reads;
    for (size_t i = 0; i < many.size(); ++i) {
      reads.push_back(f->read_at(many[i], static_cast<off_t>(i * 777)));
      reads.back().resume();
    }
    for (size_t i = 0; i < many.size(); ++i) {
      EXPECT_TRUE(co_await reads[i]);
      EXPECT_TRUE(text(many[i]) == std::string_view(data).substr(i * 777, 1000)) << i;
    }
    EXPECT_TRUE(co_await f->close());
    EXPECT_FALSE(f->is_open());
    EXPECT_TRUE(co_await f->close());
    EXPECT_EQ((co_await f->read_at(many[0], 0)).error(), std::errc::bad_file_descriptor);
    EXPECT_EQ((co_await f->write_at(many[0], 0)).error(), std::errc::bad_file_descriptor);
    auto readonly = co_await AsyncFile::open(p, O_RDONLY);
    CO_ASSERT(readonly);
    EXPECT_FALSE(co_await readonly->write_at(bytes("x"), 0));
  }(path));
}

TEST_P(File, WhatIsInMemoryIsReadAtOnceWhateverHappensToTheFile) {
  run([](std::string p) -> Task<void> {
    auto f = co_await AsyncFile::open(p, O_RDWR | O_CREAT | O_TRUNC);
    CO_ASSERT(f);
    std::string back(300'000, '\0');
    const auto read = [&](size_t size, off_t at) { return f->read_at(std::as_writable_bytes(std::span(back).first(size)), at); };
    EXPECT_EQ(*co_await read(100, 0), 0U) << "empty";
    const std::string data = noise(700'000);
    (void)co_await f->write_at(bytes(data), 0); // it grows after it was asked about
    int at_once = 0;
    for (const size_t size : {1UL, 100UL, 4096UL, 16'385UL, 262'144UL, 262'145UL})
      for (const off_t at : {0, 1, 4095, 4096, 16'383, 400'000, 699'999, 700'000, 9'000'000}) {
        co_await yield(); // a turn of its own: after 100 us, which is not much with a sanitizer, others go first
        auto op = read(size, at);
        const bool now = op.await_ready();
        at_once += now ? 1 : 0;
        if (size > 262'144) EXPECT_FALSE(now) << "too much to do it here";
        Result<size_t> n = 0;
        if (now) n = op.await_resume();
        else n = co_await read(size, at);
        const auto right = std::string_view(data).substr(std::min<size_t>(static_cast<size_t>(at), data.size()), size);
        CO_ASSERT(n);
        EXPECT_EQ(*n, right.size()) << size << " at " << at;
        EXPECT_TRUE(std::string_view(back).substr(0, *n) == right) << size << " at " << at;
      }
    EXPECT_GE(at_once, 40) << "it has just been written: it is in memory";
    EXPECT_EQ(::ftruncate(f->fd(), 5000), 0); // under the mapping
    EXPECT_EQ(*co_await read(4096, 4096), 904U);
    EXPECT_EQ(*co_await read(4096, 100'000), 0U);
    (void)co_await f->write_at(bytes(data), 5000);
    EXPECT_EQ(*co_await read(4096, 5000), 4096U);
    EXPECT_TRUE(back.starts_with(data.substr(0, 4096)));
    AsyncFile other = std::move(*f);
    EXPECT_EQ(*co_await other.read_at(std::as_writable_bytes(std::span(back).first(10)), 0), 10U);
    other = AsyncFile();
    EXPECT_FALSE(co_await other.read_at(std::as_writable_bytes(std::span(back).first(10)), 0));
  }(path));
}

#ifdef __APPLE__
/// There a read waits for the disk if the file is written to and synced at the same time. That must not happen in the reactor.
TEST_P(File, NothingIsReadInTheReactorDuringASync) {
  const std::string name = "/tmp/qbuem_file_syncing_" + std::to_string(getpid());
  const int fd = ::open(name.c_str(), O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
  ::unlink(name.c_str());
  ASSERT_GE(fd, 0);
  ASSERT_EQ(::pwrite(fd, "abcd", 4, 0), 4);
  const AsyncFile file(fd);
  std::array<std::byte, 4> b{};
  EXPECT_TRUE(file.read_at(b, 0).await_ready()); // it is in memory
  {
    const detail::Syncing now;
    EXPECT_FALSE(file.read_at(b, 0).await_ready());
  }
  EXPECT_TRUE(file.read_at(b, 0).await_ready());
}
#endif

TEST_P(File, ReadByManyThreadsWhileItGrows) {
  const std::string data = noise(1 << 20);
  AsyncFile f(::open(path.c_str(), O_RDWR | O_CREAT | O_TRUNC, 0644));
  std::atomic<size_t> written{0};
  std::vector<std::thread> threads;
  for (unsigned t = 0; t < 4; ++t)
    threads.emplace_back([&, t] {
      std::mt19937 rng(t);
      std::string back(20'000, '\0');
      while (written < data.size()) {
        const size_t known = written;
        const size_t at = rng() % (known + 1);
        auto op = f.read_at(std::as_writable_bytes(std::span(back)), static_cast<off_t>(at)); // without a reactor
        if (!op.await_ready()) EXPECT_FALSE(op.await_suspend(std::noop_coroutine()));
        const auto n = op.await_resume();
        ASSERT_TRUE(n);
        EXPECT_GE(*n, std::min(known - at, back.size()));
        EXPECT_TRUE(std::string_view(back).substr(0, *n) == std::string_view(data).substr(at, *n));
      }
    });
  for (size_t at = 0; at < data.size(); at += 1000) {
    const size_t n = std::min<size_t>(1000, data.size() - at);
    ASSERT_EQ(::pwrite(f.fd(), data.data() + at, n, static_cast<off_t>(at)), static_cast<ssize_t>(n));
    written = at + n;
  }
  for (auto &t : threads) t.join();
}

TEST_P(File, Direct) {
  run([](std::string p) -> Task<void> {
    auto f = co_await AsyncFile::open_direct(p, O_RDWR | O_CREAT);
    if (!f && f.error() == std::errc::invalid_argument) co_return; // a file system that cannot do it
    CO_ASSERT(f);
    AlignedBuffer<> out(10'000);
    EXPECT_EQ(out.size(), 12'288U);
    EXPECT_EQ(reinterpret_cast<uintptr_t>(out.data()) % 4096, 0U);
    for (size_t i = 0; i < out.size(); ++i) out.data()[i] = static_cast<std::byte>(i / 7);
    CO_ASSERT(co_await f->write_at(out.span(), 4096));
    AlignedBuffer<> in(4096 * 5);
    auto n = co_await f->read_at(in.span(), 0);
    CO_ASSERT(n);
    EXPECT_EQ(*n, 4096U * 4);
    EXPECT_EQ(std::memcmp(in.data() + 4096, out.data(), out.size()), 0);
    EXPECT_EQ(in.data()[4095], std::byte{0});
    AlignedBuffer<> moved = std::move(in);
    in = std::move(moved);
    EXPECT_EQ(in.size(), 4096U * 5);
  }(path));
}

// Destroyed at any moment, the thread must not write into memory that is gone.
TEST_P(File, GivenUp) {
  std::ofstream(path) << noise(5'000'000);
  run([](std::string p) -> Task<void> {
    auto f = co_await AsyncFile::open_direct(p, O_RDONLY); // so that there is something to wait for
    if (!f) f = co_await AsyncFile::open(p, O_RDONLY);
    CO_ASSERT(f);
    for (int i = 0; i < 200; ++i) {
      AlignedBuffer<> buffer(1 << 20);
      std::vector<Task<Result<size_t>>> reads;
      for (int k = 0; k < 20; ++k) { // more than there are threads
        reads.push_back(f->read_at(buffer.span().subspan(static_cast<size_t>(k) * 49152, 49152), 0));
        reads.back().resume();
      }
      if (i % 3 != 0) std::this_thread::sleep_for(std::chrono::microseconds(i));
      if (i % 3 == 1) co_await sleep(0);
    }
    { auto opening = AsyncFile::open(p, O_RDONLY); opening.resume(); }
    std::array<std::byte, 10> small{};
    EXPECT_TRUE(co_await with_timeout(f->read_at(std::span(small).first(0), 0), 1s));
  }(path));
}

struct Record {
  uint64_t number;
  std::array<char, 24> name;
};

TEST_P(File, EndsOfAPipeline) {
  for (const size_t count : {size_t{0}, size_t{1}, size_t{2048}, size_t{10'001}}) {
    Dispatcher d(2, GetParam().second);
    std::jthread t([&] { d.run(); });
    const auto wait_for = [&](Task<void> work) {
      std::atomic<bool> done{false};
      d.spawn([](Task<void> w, std::atomic<bool> *flag) -> Task<void> {
        co_await w;
        *flag = true;
      }(std::move(work), &done));
      const auto end = std::chrono::steady_clock::now() + 20s;
      while (!done && std::chrono::steady_clock::now() < end) std::this_thread::sleep_for(1ms);
      EXPECT_TRUE(done);
    };
    const auto same = [](Record r) -> Task<Result<Record>> { co_return r; };
    {
      auto save = PipelineBuilder<Record, Record>{}.add<Record>(same).with_sink(FileSink<Record>(path, false, true)).build();
      ASSERT_TRUE(save.start(d));
      wait_for([](auto *p, size_t n) -> Task<void> {
        for (size_t i = 0; i < n; ++i) (void)co_await p->push(Record{.number = i, .name = {}});
        co_await p->drain();
      }(&save, count));
    }
    EXPECT_EQ(std::ifstream(path, std::ios::ate).tellg(), static_cast<std::streamoff>(count * sizeof(Record)));
    std::ofstream(path, std::ios::app) << "cut off";
    std::atomic<uint64_t> sum{0};
    std::atomic<size_t> seen{0};
    struct Count {
      std::atomic<uint64_t> *sum;
      std::atomic<size_t> *seen;
      Result<void> init() { return {}; }
      Task<void> sink(const Record &r) {
        *sum += r.number;
        ++*seen;
        co_return;
      }
    };
    {
      auto load = PipelineBuilder<Record, Record>{}.with_source(FileSource<Record>(path)).add<Record>(same).with_sink(Count{&sum, &seen}).build();
      ASSERT_TRUE(load.start(d));
      const auto end = std::chrono::steady_clock::now() + 20s;
      while (seen < count && std::chrono::steady_clock::now() < end) std::this_thread::sleep_for(1ms);
      wait_for([](auto *p) -> Task<void> { co_await p->drain(); }(&load));
    }
    EXPECT_EQ(seen, count);
    EXPECT_EQ(sum, count == 0 ? 0 : count * (count - 1) / 2);
    d.stop();
  }
  EXPECT_FALSE(FileSource<Record>("/no/such/file").init());
  EXPECT_FALSE(FileSink<Record>("/no/such/file").init());
}

TEST_P(File, SinkAppends) {
  run([](std::string p) -> Task<void> {
    for (int i = 0; i < 3; ++i) {
      FileSink<int> s(p, i != 0);
      CO_ASSERT(s.init());
      CO_ASSERT(co_await s.sink(i));
      CO_ASSERT(co_await s.finish());
    }
    FileSource<int> s(p);
    CO_ASSERT(s.init());
    for (int i = 0; i < 3; ++i) {
      auto r = co_await s.next();
      CO_ASSERT(r && *r != nullptr);
      EXPECT_EQ(**r, i);
    }
    auto r = co_await s.next();
    EXPECT_TRUE(r && *r == nullptr);
  }(path));
}

// ── To sockets ───────────────────────────────────────────────────────────────

struct Pair {
  UnixSocket a, b;
  Pair() {
    int s[2];
    EXPECT_EQ(::socketpair(AF_UNIX, SOCK_STREAM, 0, s), 0);
    for (const int fd : s) EXPECT_EQ(net::set_nonblock_cloexec(fd), 0);
    a = UnixSocket(s[0]);
    b = UnixSocket(s[1]);
  }
};

Task<std::string> read_all(UnixSocket &s, size_t n) {
  std::string all;
  std::array<std::byte, 50'000> buffer{};
  while (all.size() < n) {
    const auto r = co_await s.read(buffer);
    if (!r || *r == 0) break;
    all.append(text(std::span(buffer).first(*r)));
  }
  co_return all;
}

TEST_P(File, Sendfile) {
  const std::string data = noise(2'000'000);
  std::ofstream(path) << data;
  run([](std::string p, const std::string *all) -> Task<void> {
    auto f = co_await AsyncFile::open(p, O_RDONLY);
    CO_ASSERT(f);
    Pair s;
    auto reading = read_all(s.b, all->size() - 10);
    reading.resume();
    size_t at = 10;
    while (at < all->size()) {
      const auto n = co_await zero_copy::sendfile(s.a.fd(), f->fd(), static_cast<off_t>(at), all->size());
      CO_ASSERT(n && *n > 0);
      at += *n;
    }
    EXPECT_TRUE(co_await reading == all->substr(10));
    const auto n = co_await zero_copy::sendfile(s.a.fd(), f->fd(), static_cast<off_t>(all->size()), 100);
    EXPECT_TRUE(n && *n == 0) << "the end of the file";
    EXPECT_FALSE(co_await zero_copy::sendfile(s.a.fd(), -1, 0, 100));
  }(path, &data));
}

TEST_P(File, Splice) {
  run([]() -> Task<void> {
    Pair in;
    Pair out;
#ifdef __linux__
    const std::string data = noise(1'000'000);
    auto writing = [](UnixSocket &s, const std::string &d) -> Task<void> {
      for (size_t at = 0; at < d.size();) {
        const auto n = co_await s.write(bytes(d).subspan(at));
        CO_ASSERT(n);
        at += *n;
      }
      s = UnixSocket{};
    }(in.a, data);
    auto reading = read_all(out.b, data.size());
    writing.resume();
    reading.resume();
    size_t moved = 0;
    while (true) {
      const auto n = co_await zero_copy::splice(in.b.fd(), out.a.fd(), 100'000);
      CO_ASSERT(n);
      if (*n == 0) break;
      moved += *n;
    }
    EXPECT_EQ(moved, data.size());
    EXPECT_TRUE(co_await reading == data);
#else
    EXPECT_EQ((co_await zero_copy::splice(in.b.fd(), out.a.fd(), 1)).error(), std::errc::function_not_supported);
#endif
  }());
}

#ifdef __linux__
// The pipe is used again, but not while something is in it that belongs to a transfer that was given up.
TEST_P(File, SpliceLeavesNothingBehind) {
  run([]() -> Task<void> {
    const auto passes = [](std::string text) -> Task<void> {
      Pair in;
      Pair out;
      CO_ASSERT(co_await in.a.write(bytes(text)));
      const auto n = co_await zero_copy::splice(in.b.fd(), out.a.fd(), 1000);
      CO_ASSERT(n && *n == text.size());
      std::array<char, 100> got{};
      EXPECT_EQ(::recv(out.b.fd(), got.data(), got.size(), MSG_DONTWAIT), static_cast<ssize_t>(text.size()));
      EXPECT_EQ(std::string_view(got.data(), text.size()), text);
    };
    const int before = ::dup(0);
    ::close(before);
    for (int i = 0; i < 3; ++i) co_await passes("message " + std::to_string(i));
    {
      Pair in;
      Pair full;
      const std::string block(65'536, 'f');
      while (::send(full.a.fd(), block.data(), block.size(), MSG_DONTWAIT) > 0) {}
      CO_ASSERT(co_await in.a.write(bytes(std::string("left over"))));
      const auto r = co_await with_timeout(zero_copy::splice(in.b.fd(), full.a.fd(), 1000), 20ms);
      EXPECT_EQ(r.error(), std::errc::timed_out);
    }
    {
      Pair in; // given up before there was anything
      Pair out;
      EXPECT_EQ((co_await with_timeout(zero_copy::splice(in.b.fd(), out.a.fd(), 1000), 5ms)).error(), std::errc::timed_out);
    }
    for (int i = 0; i < 3; ++i) co_await passes("after " + std::to_string(i));
    const int after = ::dup(0);
    ::close(after);
    EXPECT_LE(after, before + 2) << "at most the two ends of one pipe are kept";
  }());
}
#endif

TEST_P(File, SendZerocopy) {
  run([]() -> Task<void> {
#ifdef __linux__
    auto l = TcpListener::bind(*SocketAddr::from_ipv4("127.0.0.1", 0));
    CO_ASSERT(l);
    sockaddr_in a{};
    socklen_t size = sizeof(a);
    ::getsockname(l->fd(), reinterpret_cast<sockaddr *>(&a), &size);
    auto c = co_await TcpStream::connect(SocketAddr::from_sockaddr_in(a, ntohs(a.sin_port)));
    auto s = co_await l->accept();
    CO_ASSERT(c && s);
    CO_ASSERT(io::set_zerocopy(c->fd()));
    const std::string data = noise(20'000);
    std::string got(data.size(), ' ');
    const auto n = co_await zero_copy::send_zerocopy(c->fd(), data.data(), data.size());
    CO_ASSERT(n);
    CO_ASSERT(co_await s->read_exact(std::as_writable_bytes(std::span(got).first(*n))));
    EXPECT_TRUE(got.substr(0, *n) == data.substr(0, *n));
    EXPECT_TRUE(co_await with_timeout(zero_copy::wait_zerocopy(c->fd()), 2s));
#else
    EXPECT_EQ((co_await zero_copy::send_zerocopy(-1, "", 0)).error(), std::errc::function_not_supported);
    EXPECT_EQ((co_await zero_copy::wait_zerocopy(-1)).error(), std::errc::function_not_supported);
#endif
  }());
}

INSTANTIATE_TEST_SUITE_P(, File, testing::ValuesIn(kinds()), [](const auto &i) { return i.param.first; });

// ── BufferedReader ───────────────────────────────────────────────────────────

struct Pieces {
  std::string data;
  std::mt19937 rng;
  size_t largest;
  size_t at = 0;
  Task<Result<size_t>> read(std::span<std::byte> to) {
    const size_t n = std::min({to.size(), data.size() - at, 1 + rng() % largest});
    std::memcpy(to.data(), data.data() + at, n);
    at += n;
    co_return n;
  }
};

TEST(BufferedReader, AnyPieces) {
  std::mt19937 rng(3);
  for (int round = 0; round < 300; ++round) {
    std::string all;
    std::vector<std::string> expected;
    for (int i = 0; i < 40; ++i) {
      std::string s(rng() % (rng() % 4 == 0 ? 500 : 20), static_cast<char>('a' + i % 26));
      if (i % 2 == 0) s += '\n';
      expected.push_back(s);
      all += s;
    }
    Pieces p{.data = all + "rest", .rng = rng, .largest = 1 + rng() % 200};
    BufferedReader reader(p, 1 + rng() % 100);
    auto t = [](BufferedReader<Pieces> &r, const std::vector<std::string> &e) -> Task<void> {
      for (size_t i = 0; i < e.size(); ++i) {
        auto got = co_await (i % 2 == 0 ? r.read_line() : r.read_exact(e[i].size()));
        CO_ASSERT(got);
        EXPECT_EQ(*got, e[i]);
      }
      EXPECT_EQ((co_await r.read_line()).error(), std::errc::connection_reset);
      EXPECT_EQ(text(r.buffered()), "rest");
    }(reader, expected);
    t.resume();
    ASSERT_TRUE(t.await_ready());
  }
}

TEST(BufferedReader, LimitIsExact) {
  Pieces p{.data = "12345\n12345\n", .rng = std::mt19937(1), .largest = 4};
  BufferedReader reader(p, 3);
  auto t = [](BufferedReader<Pieces> &r) -> Task<void> {
    EXPECT_EQ((co_await r.read_line(5)).error(), std::errc::message_size);
    auto l = co_await r.read_line(6);
    CO_ASSERT(l);
    EXPECT_EQ(*l, "12345\n");
    EXPECT_EQ((co_await r.read_line(5)).error(), std::errc::message_size);
  }(reader);
  t.resume();
  EXPECT_TRUE(t.await_ready());
}

// ── Socket options ───────────────────────────────────────────────────────────

struct Socket {
  int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  ~Socket() { ::close(fd); }
  [[nodiscard]] int get(int level, int name) const {
    int v = -1;
    socklen_t n = sizeof(v);
    return ::getsockopt(fd, level, name, &v, &n) == 0 ? v : -1;
  }
};

TEST(SocketOptions, AreSet) {
  const Socket s;
  EXPECT_TRUE(io::set_reuseaddr(s.fd));
  EXPECT_NE(s.get(SOL_SOCKET, SO_REUSEADDR), 0);
  EXPECT_TRUE(io::set_reuseport(s.fd));
  EXPECT_NE(s.get(SOL_SOCKET, SO_REUSEPORT), 0);
  EXPECT_EQ(io::set_reuseaddr(-1).error(), std::errc::bad_file_descriptor);
#ifdef __linux__
  EXPECT_TRUE(io::set_zerocopy(s.fd));
  EXPECT_EQ(s.get(SOL_SOCKET, SO_ZEROCOPY), 1);
  EXPECT_TRUE(io::set_incoming_cpu(s.fd, 0));
  EXPECT_EQ(s.get(SOL_SOCKET, SO_INCOMING_CPU), 0);
  EXPECT_TRUE(io::set_tcp_fastopen(s.fd, 16));
  EXPECT_EQ(s.get(IPPROTO_TCP, TCP_FASTOPEN), 16);
  EXPECT_FALSE(io::set_reuseport_cbpf(s.fd, 0));
  sockaddr_in any{};
  any.sin_family = AF_INET;
  ASSERT_EQ(::bind(s.fd, reinterpret_cast<sockaddr *>(&any), sizeof(any)), 0);
  ASSERT_EQ(::listen(s.fd, 1), 0);
  EXPECT_TRUE(io::set_reuseport_cbpf(s.fd, 1));
#else
  EXPECT_EQ(io::set_zerocopy(s.fd).error(), std::errc::not_supported);
  EXPECT_EQ(io::set_incoming_cpu(s.fd, 0).error(), std::errc::not_supported);
  EXPECT_EQ(io::set_tcp_fastopen(s.fd).error(), std::errc::not_supported);
  EXPECT_EQ(io::set_reuseport_cbpf(s.fd, 1).error(), std::errc::not_supported);
#endif
}

} // namespace
