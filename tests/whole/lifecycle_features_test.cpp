// As in lifecycle_test.cpp: everything here is destroyed in the order that is not recommended, in the middle of its work. Links, shared
// memory, sockets, databases, video and App. Nothing may crash (see AddressSanitizer).

#include "test.hpp"

#include "msg_link_test.hpp"
#include "reactor_kinds.hpp"

#include <qbuem/core/cancel.hpp>
#include <qbuem/core/offload_pool.hpp>
#include <qbuem/db/connection_pool.hpp>
#include <qbuem/http/fetch.hpp>
#include <qbuem/msg/jobs.hpp>
#include <qbuem/msg/spread.hpp>
#include <qbuem/net/rudp_socket.hpp>
#include <qbuem/net/tcp_listener.hpp>
#include <qbuem/net/unix_socket.hpp>
#include <qbuem/pipeline/static_pipeline.hpp>
#include <qbuem/pipeline/task_group.hpp>
#include <qbuem/qbuem_stack.hpp>
#include <qbuem/server/ws_server.hpp>
#include <qbuem/shm/shm_broadcast.hpp>
#include <qbuem/shm/shm_bus.hpp>
#include <qbuem/shm/shm_call.hpp>
#include <qbuem/shm/shm_channel.hpp>
#include <qbuem/video/live.hpp>

#include <atomic>
#include <chrono>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

using namespace qbuem;
using namespace std::chrono_literals;

namespace order {
struct Twice {
  using Answer = int64_t;
  int64_t n = 0;
};
struct Forget {
  int64_t n = 0;
};
using Api = Protocol<Twice, Forget>;
} // namespace order

namespace {

struct Slow { // has always something to do
  static Task<Result<int64_t>> on(order::Twice &m) {
    if (m.n < 0) co_await sleep(1h);
    co_return 2 * m.n;
  }
  static void on(order::Forget &) {}
};

class LifecycleOf : public testing::TestWithParam<NamedReactor> {
protected:
  /// The dispatcher lives only as long as this call: `start(d)`, then `until()` has to become true.
  template <typename Start, typename Until>
  void with_dispatcher(Start start, Until until) const {
    Dispatcher d(2, GetParam().second);
    start(d);
    std::jthread t([&] { d.run(); });
    EXPECT_TRUE(link_test::eventually(until));
    std::this_thread::sleep_for(20ms); // until all of them wait
    d.stop();
  }
};
INSTANTIATE_TEST_SUITE_P(Reactors, LifecycleOf, testing::ValuesIn(kinds()), [](const auto &i) { return i.param.first; });

Task<void> asks(Address<order::Api> to, std::atomic<int> &right) {
  if (const auto r = co_await to.ask(order::Twice{4}, 10s); r && *r == 8) ++right;
  (void)co_await to.ask(order::Twice{-1}, 1h);
}

TEST_P(LifecycleOf, InboxAndJobs) {
  std::atomic<int> right{0};
  Slow module;
  Inbox<order::Api> box;
  Jobs<order::Twice, int64_t> jobs({.workers = 2, .waiting = 8});
  const auto address = box.address();
  const auto client = jobs.client();
  const auto works = [&]() -> Task<void> {
    const auto s = co_await client.start(order::Twice{3}, {.key = {}, .limit = 1h});
    if (s) ++right;
    (void)co_await client.wait(s->id, 1h);
  };
  with_dispatcher(
      [&](Dispatcher &d) {
        d.spawn(box.serve(module, 4));
        d.spawn(asks(address, right));
        d.spawn(jobs.run([](Jobs<order::Twice, int64_t>::Run) -> Task<Result<int64_t>> {
          co_await sleep(1h);
          co_return 1;
        }));
        d.spawn(works());
      },
      [&] { return right == 2; });
  (void)address.tell(order::Forget{1});
  box.close();
  jobs.close();
  jobs.give_up();
}

class LifecycleOfLinks : public testing::TestWithParam<std::string> {};
INSTANTIATE_TEST_SUITE_P(Kinds, LifecycleOfLinks, testing::Values("tcp", "unix", "shm"));

/// Whoever goes first: the dispatcher of both, that of the door, or that of the link.
TEST_P(LifecycleOfLinks, InAnyOrder) {
  for (const int first : {0, 1, 2}) {
    std::atomic<int> right{0};
    Slow module;
    Inbox<order::Api> box;
    const std::string where = link_test::place(GetParam(), link_test::a_name());
    auto door = Door::listen(where);
    ASSERT_TRUE(door);
    door->open("m", box.address());
    auto link = Link::to(link_test::address_of(*door, where));
    ASSERT_TRUE(link);
    const auto far = link->address<order::Api>("m");
    auto servers = std::make_unique<Dispatcher>(1);
    auto clients = std::make_unique<Dispatcher>(1);
    servers->spawn(box.serve(module, 4));
    servers->spawn(door->serve());
    clients->spawn(link->run());
    clients->spawn([](Link &l, Address<order::Api> to, std::atomic<int> &n) -> Task<void> {
      if (co_await l.ready(10s)) co_await asks(std::move(to), n);
    }(*link, far, right));
    std::thread s([d = servers.get()] { d->run(); });
    std::thread c([d = clients.get()] { d->run(); });
    EXPECT_TRUE(link_test::eventually([&] { return right == 1; }));
    std::this_thread::sleep_for(20ms);
    const auto end = [](std::unique_ptr<Dispatcher> &d, std::thread &t) {
      d->stop();
      t.join();
      d.reset();
    };
    if (first == 2) end(clients, c);
    else end(servers, s);
    std::this_thread::sleep_for(20ms); // the other one notices
    (void)far.tell(order::Forget{1});
    if (first == 1) { // the objects before the second dispatcher
      link->close();
      door->close();
    }
    if (first == 2) end(servers, s);
    else end(clients, c);
    (void)far.tell(order::Forget{1});
    link->close();
    door->close();
  }
}

TEST_P(LifecycleOf, SharedMemory) {
  const std::string name = "qlc" + std::to_string(::getpid());
  auto channel = shm::SHMChannel<int>::create(name, 4);
  auto publisher = shm::SHMPublisher<int>::create(name + "p", 4);
  ASSERT_TRUE(channel && publisher);
  auto other = shm::SHMChannel<int>::open(name);
  auto subscriber = shm::SHMSubscriber<int>::open(name + "p");
  auto server = shm::SHMServer::create(name + "s");
  ASSERT_TRUE(other && subscriber && server);
  auto client = shm::SHMClient::open(name + "s");
  ASSERT_TRUE(client);
  shm::SHMBus bus;
  ASSERT_TRUE(bus.declare<int>("topic", shm::TopicScope::LOCAL_ONLY));
  std::atomic<int> right{0};
  const auto receives = [&](shm::SHMChannel<int> &c) -> Task<void> {
    while (co_await c.recv()) ++right;
  };
  const auto looks = [&](shm::SHMSubscriber<int> &s) -> Task<void> {
    while (co_await s.recv()) ++right;
  };
  const auto calls = [&](shm::SHMClient &c) -> Task<void> {
    if (const Result<int> r = co_await c.call<int>(4); r && *r == 8) ++right;
    (void)co_await c.call<int>(-1);
  };
  const auto listens = [&]() -> Task<void> {
    const auto s = bus.subscribe<int>("topic");
    while (co_await s->recv()) ++right;
  };
  with_dispatcher(
      [&](Dispatcher &d) {
        d.spawn(receives(**other));
        d.spawn(looks(**subscriber));
        d.spawn((*server)->serve<int>([](const int &x) -> Task<Result<int>> {
          if (x < 0) co_await sleep(1h);
          co_return 2 * x;
        }));
        d.spawn(calls(**client));
        d.spawn(listens());
        EXPECT_TRUE((*channel)->try_send(1));
        (*publisher)->publish(1);
      },
      [&] { return right == 3; });
  (void)(*channel)->try_send(2);
  (*publisher)->publish(2);
  (void)bus.try_publish("topic", 1);
  (*server)->stop();
  (*channel)->close();
  channel->reset();
  publisher->reset();
  (void)shm::SHMChannel<int>::unlink(name);
  (void)shm::SHMPublisher<int>::unlink(name + "p");
  (void)shm::SHMServer::unlink(name + "s");
}

TEST_P(LifecycleOf, Sockets) {
  auto listener = TcpListener::bind(*SocketAddr::from_ipv4("127.0.0.1", 0));
  ASSERT_TRUE(listener);
  const auto address = *listener->local_address();
  std::optional<RudpListener> datagrams;
  std::optional<RudpSocket> far, near;
  std::optional<TcpStream> accepted, connected;
  FetchClient fetch;
  std::atomic<int> right{0};
  const auto accepts = [&]() -> Task<void> {
    auto s = co_await listener->accept();
    if (!s) co_return;
    accepted = std::move(*s);
    ++right;
    std::byte b{};
    (void)co_await accepted->read({&b, 1});
  };
  const auto connects = [&]() -> Task<void> {
    auto s = co_await TcpStream::connect(address);
    if (!s) co_return;
    connected = std::move(*s);
    ++right;
    std::byte b{};
    (void)co_await connected->read({&b, 1});
  };
  const auto sends = [&]() -> Task<void> {
    auto l = RudpListener::bind(*SocketAddr::from_ipv4("127.0.0.1", 0));
    if (!l) co_return;
    datagrams = std::move(*l);
    auto s = co_await RudpSocket::connect(*datagrams->local_address());
    if (!s) co_return;
    near = std::move(*s);
    if (auto a = co_await datagrams->accept()) far = std::move(*a);
    ++right;
    (void)co_await far->recv();
  };
  with_dispatcher(
      [&](Dispatcher &d) {
        d.spawn_on(0, accepts());
        d.spawn_on(1, connects());
        d.spawn_on(1, sends());
      },
      [&] { return right == 3; });
}

TEST_P(LifecycleOf, WebSockets) {
  std::atomic<int> opened{0};
  WsHandlers<> handlers;
  handlers.on_open = [&](auto &&...) { ++opened; };
  WsServer<> server(handlers);
  const auto connects = [&]() -> Task<void> {
    while (server.port() == 0) co_await sleep(1ms);
    auto s = co_await TcpStream::connect(*SocketAddr::from_ipv4("127.0.0.1", server.port()));
    if (!s) co_return;
    const std::string_view hello = "GET / HTTP/1.1\r\nHost: a\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                                   "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n\r\n";
    (void)co_await s->write(std::as_bytes(std::span(hello)));
    co_await sleep(1h);
  };
  with_dispatcher(
      [&](Dispatcher &d) {
        d.spawn_on(0, [](WsServer<> &w) -> Task<void> { (void)co_await w.listen(0); }(server));
        d.spawn_on(1, connects());
      },
      [&] { return opened == 1; });
  server.stop();
}

TEST_P(LifecycleOf, PoolsOfAllKinds) {
  struct Session final : db::IConnection {
    [[nodiscard]] db::ConnectionState state() const noexcept override { return db::ConnectionState::Idle; }
    Step<Result<std::unique_ptr<db::IStatement>>> prepare(std::string_view) override { return std::unexpected(std::error_code()); }
    Step<Result<std::unique_ptr<db::IResultSet>>> query(std::string_view, std::span<const db::Value>) override { return std::unexpected(std::error_code()); }
    Step<Result<std::unique_ptr<db::ITransaction>>> begin(db::IsolationLevel) override { return std::unexpected(std::error_code()); }
    Step<Result<void>> close() override { return Result<void>(); }
    Step<bool> ping() override { return true; }
  };
  db::ConnectionPool pool([]() -> Task<Result<std::unique_ptr<db::IConnection>>> { co_return std::make_unique<Session>(); },
                          {.min_size = 0, .max_size = 1, .acquire_timeout_ms = 3'600'000});
  std::atomic<bool> may_end{false}; // is used by the thread of the next one
  OffloadPool threads(1);
  std::stop_source stop;
  TaskGroup group;
  std::atomic<int> right{0};
  const auto takes = [&]() -> Task<void> {
    auto c = co_await pool.acquire();
    ++right; // the first; the second never gets one
    co_await sleep(1h);
  };
  const auto computes = [&]() -> Task<void> {
    (void)co_await threads.run([&] {
      ++right;
      while (!may_end) std::this_thread::sleep_for(1ms);
      return 1;
    });
  };
  const auto stoppable = [&]() -> Task<void> {
    ++right;
    (void)co_await with_stop([]() -> Task<Result<void>> {
      co_await sleep(1h);
      co_return Result<void>{};
    }(), stop.get_token());
  };
  const auto groups = [&]() -> Task<void> {
    for (int i = 0; i < 3; ++i)
      group.spawn([]() -> Task<Result<void>> {
        co_await sleep(1h);
        co_return Result<void>{};
      }());
    ++right;
    (void)co_await group.wait();
  };
  with_dispatcher(
      [&](Dispatcher &d) {
        d.spawn(takes());
        d.spawn(takes());
        d.spawn(computes());
        d.spawn(stoppable());
        d.spawn(groups());
      },
      [&] { return right == 4; });
  may_end = true; // the thread comes back to a reactor that is gone
  stop.request_stop();
  group.cancel();
}

TEST_P(LifecycleOf, LiveVideo) {
  video::Live live({video::Profile{.name = "small"}});
  std::atomic<int> waiting{0};
  const auto watches = [&]() -> Task<void> {
    auto v = live.join();
    ++waiting;
    if (!v) co_return;
    while (co_await v->next()) {}
  };
  with_dispatcher([&](Dispatcher &d) { d.spawn(watches()); }, [&] { return waiting == 1; });
  live.close();
}

/// Handlers that still wait, and everything that an App is given, declared in the wrong order.
TEST_P(LifecycleOf, App) {
  auto channel = std::make_shared<AsyncChannel<int>>(4);
  std::atomic<int> waiting{0};
  auto pipeline = PipelineBuilder<int>{}.add<int>([](int n) -> Task<Result<int>> { co_return n; }).build();
  FetchClient client;
  {
    App app(2, GetParam().second);
    app.set_signal_handling(false);
    app.get("/waits", AsyncHandler([&, channel](const Request &, Response &res) -> Task<void> {
              ++waiting;
              (void)co_await channel->recv();
              res.body("x");
            }));
    std::thread serving([&] { EXPECT_TRUE(app.listen(0)); });
    ASSERT_TRUE(link_test::eventually([&] { return app.port() != 0; }));
    with_dispatcher(
        [&](Dispatcher &d) {
          EXPECT_TRUE(pipeline.start(d));
          for (int i = 0; i < 3; ++i)
            d.spawn([](FetchClient &c, std::string url) -> Task<void> { (void)co_await c.request(url).timeout(1h).send(); }(
                client, "http://127.0.0.1:" + std::to_string(app.port()) + "/waits"));
        },
        [&] { return waiting == 3; });
    app.stop(200);
    serving.join();
  }
  channel->close();
}

} // namespace
