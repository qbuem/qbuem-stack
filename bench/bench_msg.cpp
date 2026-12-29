/**
 * @file bench_msg.cpp
 * @brief Asking a module: in this process, in another one, and what the parts below it take without it.
 *
 * Each row: a question of 16 bytes and an answer of 4, one after the other, both ends in reactors. The other process is a
 * fork of this one.
 */
#include <qbuem/core/dispatcher.hpp>
#include <qbuem/msg/link.hpp>
#include <qbuem/shm/shm_call.hpp>

#include <algorithm>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <future>
#include <string>
#include <sys/wait.h>
#include <thread>
#include <vector>

using namespace qbuem;
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

namespace stock {
struct Left {
  int32_t left;
};
struct Reserve {
  using Answer = Left;
  int64_t order;
  int32_t item;
  int32_t quantity = 1;
};
struct Restocked {
  int32_t item, quantity;
};
struct Look {
  using Answer = Left;
  Blob picture;
};
using Api = Protocol<Reserve, Restocked, Look>;
} // namespace stock

namespace {

struct Stock {
  Result<stock::Left> on(stock::Reserve &r) { return stock::Left{left -= r.quantity}; }
  void on(stock::Restocked &r) { left += r.quantity; }
  static Result<stock::Left> on(stock::Look &l) { return stock::Left{std::to_integer<int32_t>(l.picture.bytes().back())}; }
  int32_t left = 1'000'000'000;
};

constexpr int kAll = 20000;

template <typename F>
Task<void> measure(const char *name, F once, int kRounds = kAll) {
  for (int i = 0; i < kRounds / 10; ++i) (void)co_await once(i);
  std::vector<double> us;
  us.reserve(kRounds);
  int failed = 0;
  for (int i = 0; i < kRounds; ++i) {
    const auto t = Clock::now();
    if (!co_await once(i)) ++failed;
    us.push_back(std::chrono::duration<double, std::micro>(Clock::now() - t).count());
  }
  std::ranges::sort(us);
  std::printf("%-46s p50 %7.2f  p99 %7.2f us%s\n", name, us[static_cast<size_t>(kRounds) / 2], us[static_cast<size_t>(kRounds) * 99 / 100], failed != 0 ? "  FAILED" : "");
}
template <typename F>
void run(Dispatcher &d, F f) {
  const auto done = std::make_shared<std::promise<void>>();
  const auto all = [](F &g, std::shared_ptr<std::promise<void>> p) -> Task<void> {
    co_await g();
    p->set_value();
  };
  d.spawn_on(0, all(f, done));
  done->get_future().wait();
}

std::string name() { return "bm" + std::to_string(::getpid()); }

/// The other process: all kinds of servers at once, in one reactor.
[[noreturn]] void other(const std::string &n, int port, int raw_port) {
  Dispatcher d(1);
  Stock stock;
  Inbox<stock::Api> inbox(1024);
  std::vector<Door> doors;
  for (const std::string &where : {"shm:" + n, "unix:/tmp/" + n, "tcp::" + std::to_string(port)}) {
    auto door = Door::listen(where);
    if (!door) std::_Exit(1);
    door->open("stock", inbox.address());
    d.spawn_on(0, door->serve());
    doors.push_back(std::move(*door));
  }
  d.spawn_on(0, inbox.serve(stock));
  auto calls = shm::SHMServer::create(n + "c");
  if (!calls) std::_Exit(1);
  const auto serve = [](shm::SHMServer &s, Stock &st) -> Task<void> {
    co_await s.serve<stock::Reserve>([&st](const stock::Reserve &r) {
      stock::Reserve copy = r;
      return st.on(copy);
    });
  };
  d.spawn_on(0, serve(**calls, stock));
  auto listener = TcpListener::bind(*SocketAddr::from_ipv4("127.0.0.1", static_cast<uint16_t>(raw_port)));
  if (!listener) std::_Exit(1);
  const auto echo = [](TcpListener &l) -> Task<void> {
    auto s = co_await l.accept();
    if (!s) co_return;
    s->set_nodelay(true);
    std::array<std::byte, 32> b{};
    while (co_await s->read_exact(b))
      if (!co_await s->write_all(std::span(b).first(20))) co_return;
  };
  d.spawn_on(0, echo(*listener));
  d.run();
  std::_Exit(0);
}

template <typename F>
void with_link(Dispatcher &d, const std::string &where, F f) {
  auto link = Link::to(where);
  if (!link) return;
  const auto to = link->address<stock::Api>("stock");
  d.spawn_on(0, link->run());
  run(d, [&]() -> Task<void> {
    if (co_await link->ready(5s)) co_await f(to);
    else std::printf("no connection to %s\n", where.c_str());
  });
  link->close();
}

} // namespace

int main() {
  const std::string n = name();
  const int port = 20000 + ::getpid() % 20000;
  const pid_t child = ::fork();
  if (child == 0) other(n, port, port + 1);
  {
    Dispatcher d(2);
    std::thread t([&] { d.run(); });
    std::this_thread::sleep_for(200ms);
    for (const size_t where : {0U, 1U}) {
      Stock stock;
      Inbox<stock::Api> inbox(1024);
      const auto to = inbox.address();
      std::promise<void> ended;
      const auto serve = [](Inbox<stock::Api> &i, Stock &s, std::promise<void> &p) -> Task<void> {
        co_await i.serve(s);
        p.set_value();
      };
      d.spawn_on(where, serve(inbox, stock, ended));
      run(d, [&]() -> Task<void> {
        co_await measure(where == 0 ? "ask, the same thread" : "ask, another thread", [&](int i) { return to.ask(stock::Reserve{i, 7}, 1s); });
      });
      inbox.close();
      ended.get_future().wait();
      std::this_thread::sleep_for(5ms);
    }
    std::puts("");
    for (const std::string &where : {"shm:" + n, "unix:/tmp/" + n, "tcp::" + std::to_string(port)})
      with_link(d, where, [&](const Address<stock::Api> &to) -> Task<void> {
        const std::string row = "ask, another process, " + where.substr(0, where.find(':'));
        co_await measure(row.c_str(), [&](int i) { return to.ask(stock::Reserve{i, 7}, 1s); });
      });
    run(d, [&]() -> Task<void> {
      auto c = shm::SHMClient::open(n + "c");
      if (c) co_await measure("  SHMClient::call, without this", [&](int i) { return (*c)->template call<stock::Left>(stock::Reserve{i, 7}); });
      auto s = co_await TcpStream::connect(*SocketAddr::from_ipv4("127.0.0.1", static_cast<uint16_t>(port + 1)));
      if (!s) co_return;
      s->set_nodelay(true);
      std::array<std::byte, 32> b{};
      const auto there_and_back = [](TcpStream &x, std::array<std::byte, 32> &y) -> Task<Result<void>> {
        if (auto r = co_await x.write_all(y); !r) co_return r;
        co_return co_await x.read_exact(std::span(y).first(20));
      };
      co_await measure("  TcpStream, 32 bytes there, 20 back", [&](int) { return there_and_back(*s, b); });
    });
    std::puts("");
    for (const std::string &where : {"shm:" + n, "tcp::" + std::to_string(port)})
      with_link(d, where, [&](const Address<stock::Api> &to) -> Task<void> {
        constexpr int kMany = 300'000;
        const auto t = Clock::now();
        for (int i = 0; i < kMany; ++i) (void)co_await to.send(stock::Restocked{7, 1}, 5s);
        (void)co_await to.ask(stock::Reserve{0, 7}, 5s);
        std::printf("events, %s: %.2f million per second\n", where.substr(0, where.find(':')).c_str(), kMany / std::chrono::duration<double, std::micro>(Clock::now() - t).count());
      });
    std::puts("");
    for (const std::string &where : {"shm:" + n, "unix:/tmp/" + n, "tcp::" + std::to_string(port)})
      with_link(d, where, [&](const Address<stock::Api> &to) -> Task<void> {
        const std::string kind = where.substr(0, where.find(':'));
        BlobPool pool;
        for (const size_t size : {100'000, 8'000'000}) {
          // Written here in full, and one byte read there: nobody else touches it.
          const auto ask = [&](int i) -> Task<Result<stock::Left>> {
            auto b = pool.make(size, [i](std::span<std::byte> x) { std::memset(x.data(), i & 1, x.size()); });
            if (!b) co_return std::unexpected(b.error());
            co_return co_await to.ask(stock::Look{std::move(*b)}, 5s);
          };
          co_await measure(("a Blob of " + std::to_string(size / 1000) + " kB, " + kind).c_str(), ask, size > 1'000'000 ? 300 : 3000);
        }
        if (kind != "shm") {
          bool over = false;
          TaskGroup others;
          const auto keep_sending = [](const Address<stock::Api> &x, const bool &stop) -> Task<Result<void>> {
            const Blob b(std::vector<std::byte>(64'000'000));
            while (!stop) (void)co_await x.ask(stock::Look{b}, 5s);
            co_return Result<void>{};
          };
          others.spawn(keep_sending(to, over));
          co_await measure(("ask, while blobs of 64 MB go, " + kind).c_str(), [&](int i) { return to.ask(stock::Reserve{i, 7}, 1s); }, 2000);
          over = true;
          (void)co_await others.join();
        }
      });
    std::puts("");
    run(d, [&]() -> Task<void> {
      BlobPool pool;
      for (const size_t size : {100'000, 8'000'000})
        co_await measure(("  only to write " + std::to_string(size / 1000) + " kB into a pool").c_str(), [&](int i) -> Task<bool> {
          co_return pool.make(size, [i](std::span<std::byte> x) { std::memset(x.data(), i & 1, x.size()); }).has_value();
        }, 300);
    });
    std::this_thread::sleep_for(20ms);
    d.stop();
    t.join();
  }
  ::kill(child, SIGKILL);
  ::waitpid(child, nullptr, 0);
  (void)shm::SHMServer::unlink(n + "c");
  for (const std::string &p : {"/tmp/" + n, shm::detail::fifo_path(n, "door")}) {
    ::unlink(p.c_str());
    ::unlink((p + ".lock").c_str());
  }
}
