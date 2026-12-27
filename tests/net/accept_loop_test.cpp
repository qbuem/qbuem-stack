// AcceptLoop: a server for a protocol of one's own. And how tasks treat exceptions.

#include "test.hpp"

#include "blocking_io.hpp"

#include <qbuem/codec/length_prefix_codec.hpp>
#include <qbuem/codec/line_codec.hpp>
#include <qbuem/core/dispatcher.hpp>
#include <qbuem/server/connection_handler.hpp>

#include <arpa/inet.h>
#include <atomic>
#include <chrono>
#include <random>
#include <stdexcept>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <fcntl.h>
#include <unistd.h>
#include <vector>

using namespace qbuem;
using namespace std::chrono_literals;
using codec::Line;
using codec::LineCodec;

namespace {

struct Log {
  std::atomic<int> connected{0};
  std::atomic<int> disconnected{0};
  std::atomic<int> last_error{0};
};

// Answers each line; "throw", "error" and "bye" end the connection in different ways.
class Echo : public IConnectionHandler<Line> {
public:
  explicit Echo(Log *log) : log_(log) {}
  Step<void> on_connect(int fd, SocketAddr remote) override {
    fd_ = fd;
    ++log_->connected;
    EXPECT_NE(remote.port(), 0);
    const std::string_view hi = "hello\r\n";
    (void)co_await SendAll{fd, hi.data(), hi.size()}; // the client may be gone already
  }
  Step<Result<void>> on_frame(Line line) override {
    if (line.data == "throw") throw std::runtime_error("x");
    if (line.data == "error") co_return std::unexpected(std::make_error_code(std::errc::io_error));
    if (line.data == "slow") co_await sleep(100);
    const std::string out = std::string(line.data) + "\r\n";
    if (!co_await SendAll{fd_, out.data(), out.size()})
      co_return std::unexpected(std::make_error_code(std::errc::broken_pipe));
    co_return Result<void>{};
  }
  Step<void> on_disconnect(std::error_code ec) override {
    log_->last_error = ec.value();
    ++log_->disconnected;
    co_return;
  }

private:
  Log *log_;
  int fd_ = -1;
};

struct Factory {
  Log *log;
  auto operator()() const { return std::make_unique<Echo>(log); }
};
using Loop = AcceptLoop<Line, Factory>;

class AcceptLoopTest : public ::testing::TestWithParam<size_t> {
protected:
  void start(int idle_ms = 60'000, size_t max_frame = 1024 * 1024) {
    disp = std::make_unique<Dispatcher>(GetParam());
    loop = std::make_unique<Loop>(Loop::Config{.addr = *SocketAddr::from_ipv4("127.0.0.1", 0),
                                               .factory = {&log},
                                               .codec = [] { return std::make_unique<LineCodec>(); },
                                               .dispatcher = GetParam() > 1 ? disp.get() : nullptr,
                                               .max_frame_size = max_frame,
                                               .idle_timeout_ms = idle_ms,
                                               .max_connections = 64,
                                               .stop_timeout_ms = 300});
    thread = std::thread([this] { disp->run(); });
    disp->spawn([](Loop *l, std::atomic<bool> *done) -> Task<void> {
      EXPECT_TRUE(co_await l->run());
      *done = true;
    }(loop.get(), &ended));
    for (int i = 0; i < 2000 && loop->port() == 0; ++i) std::this_thread::sleep_for(1ms);
  }
  void stop() {
    loop->stop();
    for (int i = 0; i < 20'000 && !ended; ++i) std::this_thread::sleep_for(1ms);
    EXPECT_TRUE(ended);
  }
  void TearDown() override {
    if (!ended) stop();
    EXPECT_EQ(log.connected, log.disconnected);
    disp->stop();
    thread.join();
  }
  [[nodiscard]] int dial() const {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    const timeval tv{.tv_sec = 5, .tv_usec = 0};
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = htons(loop->port());
    EXPECT_EQ(::connect(fd, reinterpret_cast<sockaddr *>(&a), sizeof(a)), 0);
    return fd;
  }
  static void put(int fd, std::string_view s) {
    while (!s.empty()) {
      const ssize_t n = ::send(fd, s.data(), s.size(), detail::kNoSignal);
      if (n < 0 && errno == EINTR) continue;
      if (n <= 0) return;
      s.remove_prefix(static_cast<size_t>(n));
    }
  }
  static std::string get(int fd, size_t want = SIZE_MAX) {
    std::string out;
    char buf[4096];
    while (out.size() < want) {
      const ssize_t n = blocking_read(fd, buf, std::min(sizeof(buf), want - out.size()));
      if (n < 0 && errno == EINTR) continue;
      if (n <= 0) break;
      out.append(buf, static_cast<size_t>(n));
    }
    return out;
  }
  bool wait_disconnected(int n) const {
    for (int i = 0; i < 20'000 && log.disconnected < n; ++i) std::this_thread::sleep_for(1ms);
    return log.disconnected == n;
  }

  Log log;
  std::unique_ptr<Dispatcher> disp;
  std::unique_ptr<Loop> loop;
  std::thread thread;
  std::atomic<bool> ended{false};
};

TEST_P(AcceptLoopTest, FramesInAnySplit) {
  start();
  std::mt19937 rng(3); // NOLINT(cert-msc51-cpp)
  std::string all;
  for (int i = 0; i < 300; ++i) all.append(rng() % (i % 50 == 0 ? 60'000 : 90), 'a').append("\r\n");
  std::vector<std::thread> clients;
  for (unsigned c = 0; c < 8; ++c)
    clients.emplace_back([&, c] {
      const int fd = dial();
      std::thread sender([&, fd, c] {
        std::mt19937 r(c);
        for (size_t at = 0; at < all.size();) {
          const size_t n = std::min<size_t>(all.size() - at, 1 + r() % 9000);
          put(fd, std::string_view(all).substr(at, n));
          at += n;
        }
        ::shutdown(fd, SHUT_WR);
      });
      EXPECT_EQ(get(fd) == "hello\r\n" + all, true);
      sender.join();
      ::close(fd);
    });
  for (auto &t : clients) t.join();
  EXPECT_TRUE(wait_disconnected(8));
  EXPECT_EQ(log.last_error, 0);
}

TEST_P(AcceptLoopTest, WaysToEnd) {
  start(200, 10'000);
  const std::vector<std::pair<std::string, std::errc>> cases = {
      {"throw\r\n", std::errc::state_not_recoverable},
      {"error\r\nnever seen\r\n", std::errc::io_error},
      {std::string(20'000, 'x'), std::errc::message_size},
      {"half a line", std::errc::timed_out},
  };
  int n = 0;
  for (const auto &[text, error] : cases) {
    const int fd = dial();
    put(fd, text);
    EXPECT_EQ(get(fd), "hello\r\n");
    EXPECT_TRUE(wait_disconnected(++n));
    EXPECT_EQ(log.last_error, static_cast<int>(error)) << n;
    ::close(fd);
  }
  const int fd = dial();
  put(fd, "cut");
  ::shutdown(fd, SHUT_WR);
  EXPECT_EQ(get(fd), "hello\r\n");
  EXPECT_TRUE(wait_disconnected(++n));
  EXPECT_EQ(log.last_error, static_cast<int>(std::errc::connection_reset));
  ::close(fd);
}

TEST_P(AcceptLoopTest, StopFinishesTheCurrentFrame) {
  start();
  const int busy = dial();
  const int idle = dial();
  EXPECT_EQ(get(busy, 7), "hello\r\n");
  EXPECT_EQ(get(idle, 7), "hello\r\n");
  put(busy, "slow\r\n");
  std::this_thread::sleep_for(30ms);
  const auto t0 = std::chrono::steady_clock::now();
  stop();
  EXPECT_LT(std::chrono::steady_clock::now() - t0, 1s);
  EXPECT_EQ(get(busy), "slow\r\n");
  EXPECT_EQ(get(idle), "");
  ::close(busy);
  ::close(idle);
}

TEST_P(AcceptLoopTest, ClientsThatVanish) {
  start();
  std::vector<std::thread> clients;
  for (unsigned t = 0; t < 4; ++t)
    clients.emplace_back([&, t] {
      std::mt19937 rng(t);
      for (int i = 0; i < 50; ++i) {
        const int fd = dial();
        std::string s(rng() % 5000, 'q');
        s += "\r\n";
        for (unsigned k = rng() % 30; k > 0; --k) put(fd, s);
        const linger now{.l_onoff = 1, .l_linger = 0};
        if (rng() % 2 == 0) ::setsockopt(fd, SOL_SOCKET, SO_LINGER, &now, sizeof(now));
        ::close(fd);
      }
    });
  for (auto &t : clients) t.join();
  for (int i = 0; i < 20'000 && loop->connection_count() != 0; ++i) std::this_thread::sleep_for(1ms);
  EXPECT_EQ(loop->connection_count(), 0U);
}

// It sends without reading, so that both sides are full. Then nobody but stop() can end that.
TEST_P(AcceptLoopTest, StopDoesNotWaitForClientsThatDoNotRead) {
  start();
  std::vector<int> all;
  for (int i = 0; i < 3; ++i) {
    const int fd = all.emplace_back(dial());
    EXPECT_EQ(::fcntl(fd, F_SETFL, O_NONBLOCK), 0);
    const std::string line = std::string(5000, 'q') + "\r\n";
    for (int idle = 0; idle < 100;) { // until the server has taken nothing for a while
      if (::send(fd, line.data(), line.size(), detail::kNoSignal) > 0) idle = 0;
      else ++idle, std::this_thread::sleep_for(1ms);
    }
  }
  EXPECT_EQ(loop->connection_count(), 3U);
  const auto t = std::chrono::steady_clock::now();
  stop();
  EXPECT_LT(std::chrono::steady_clock::now() - t, 4s);
  for (const int fd : all) ::close(fd);
}

TEST_P(AcceptLoopTest, MoreThanAreAllowed) {
  start();
  std::vector<int> all;
  for (int i = 0; i < 64; ++i) {
    all.push_back(dial());
    EXPECT_EQ(get(all.back(), 7), "hello\r\n");
  }
  for (int i = 0; i < 3; ++i) {
    const int fd = dial();
    EXPECT_EQ(get(fd), "") << "closed at once";
    ::close(fd);
  }
  EXPECT_EQ(loop->connection_count(), 64U);
  ::close(all.back());
  EXPECT_TRUE(wait_disconnected(1));
  for (int i = 0; i < 20'000 && loop->connection_count() != 63; ++i) std::this_thread::sleep_for(1ms);
  all.back() = dial(); // there is room again
  EXPECT_EQ(get(all.back(), 7), "hello\r\n");
  for (const int fd : all) ::close(fd);
  EXPECT_TRUE(wait_disconnected(65));
}

INSTANTIATE_TEST_SUITE_P(Threads, AcceptLoopTest, ::testing::Values(size_t{1}, size_t{4}));

// ─── Task ───────────────────────────────────────────────────────────────────

Task<int> fails(bool later) {
  if (later) co_await sleep(0);
  throw std::runtime_error("inner");
}
Task<void> passes_on() {
  (void)co_await fails(true);
}

TEST(TaskExceptions, ReachWhoeverAwaits) {
  std::string caught;
  Task<void> t = [](std::string *out) -> Task<void> {
    try {
      (void)co_await fails(false);
    } catch (const std::runtime_error &e) {
      *out += e.what();
    }
    try {
      co_await passes_on();
    } catch (const std::runtime_error &e) {
      *out += e.what();
    }
  }(&caught);
  (void)t.resume();
  EXPECT_EQ(caught, "innerinner");
}

TEST(TaskLifetime, DetachingAFinishedTaskFreesIt) { // LeakSanitizer would tell
  Task<int> t = []() -> Task<int> { co_return 1; }();
  t.resume();
  t.detach();
  Task<void> v = []() -> Task<void> { co_return; }();
  (void)v.resume();
  v.detach();
}

// Whoever has let the others go first still has its turn when an acceptor of the same thread ends.
TEST(AcceptorEnds, NobodyLosesItsTurn) {
  Dispatcher disp(1);
  std::atomic<int> through{0};
  std::atomic<int> busy{0};
  constexpr int kRounds = 50;
  disp.spawn([](Dispatcher *d, std::atomic<int> *out, std::atomic<int> *working) -> Task<void> {
    for (int i = 0; i < kRounds; ++i) {
      Acceptor acceptor;
      d->spawn([](Acceptor *a, std::atomic<int> *n) -> Task<void> {
        ++*n;
        EXPECT_TRUE(co_await a->run(*SocketAddr::from_ipv4("127.0.0.1", 0), [](int fd, SocketAddr) { ::close(fd); }));
        --*n;
      }(&acceptor, working));
      while (acceptor.port() == 0) co_await sleep(1);
      for (int k = 0; k < 8; ++k)
        d->spawn([](std::atomic<int> *n) -> Task<void> {
          for (int j = 0; j < 20; ++j) co_await yield();
          ++*n;
        }(out));
      co_await yield();
      acceptor.stop();
      while (*working != 0) co_await sleep(1);
    }
    co_await sleep(20);
    d->stop();
  }(&disp, &through, &busy));
  std::jthread watch([&](const std::stop_token &over) { // a turn that is lost may be that of the one above
    for (int i = 0; i < 10'000 && !over.stop_requested(); ++i) std::this_thread::sleep_for(1ms);
    disp.stop();
  });
  disp.run();
  EXPECT_EQ(through, kRounds * 8);
}

} // namespace
