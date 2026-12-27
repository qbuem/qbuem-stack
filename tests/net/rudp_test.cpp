// The protocol over a simulated network that loses, repeats, delays and mixes up datagrams, in
// simulated time; then the sockets over the real loopback.

#include "test.hpp"
#include "quiet_port.hpp"

#include "reactor_kinds.hpp"

#include <qbuem/core/cancel.hpp>

#include <cerrno>
#include <dlfcn.h>
#include <sys/socket.h>
#include <qbuem/core/awaiters.hpp>
#include <qbuem/net/rudp_socket.hpp>
#include <qbuem/net/udp_socket.hpp>

#include <atomic>
#include <map>
#include <random>
#include <set>

using namespace qbuem;
using namespace std::chrono_literals;
using rudp::Clock;
using rudp::Header;
using rudp::Link;
using Bytes = std::vector<std::byte>;

#define CO_ASSERT(x) \
  if (!(x)) {        \
    ADD_FAILURE() << #x; \
    co_return;       \
  }

namespace {

Bytes numbered(uint32_t number, size_t size) {
  Bytes b(size);
  for (size_t i = 0; i < size; ++i) b[i] = static_cast<std::byte>(number * 31 + i * 7);
  for (size_t i = 0; i < 4 && i < size; ++i) b[i] = static_cast<std::byte>(number >> (8 * i));
  return b;
}
uint32_t number_of(const Bytes &b) {
  uint32_t n = 0;
  for (size_t i = 0; i < 4; ++i) n |= std::to_integer<uint32_t>(b.at(i)) << (8 * i);
  return n;
}

struct Weather {
  double loss = 0;
  double twice = 0;
  Clock::duration delay = 5ms;
  Clock::duration jitter{};
};

/// Two ends and the network between them.
struct World {
  explicit World(Weather w, RudpConfig config = {}, unsigned seed = 1)
      : weather(w), random(seed), a(config, 1, 2, true, now), b(config, 2, 1, false, now) {}

  Weather weather;
  std::mt19937 random;
  Clock::time_point now{1h};
  Link a;
  Link b;
  std::multimap<Clock::time_point, std::pair<Link *, Bytes>> air;
  uint64_t datagrams = 0;

  bool chance(double p) { return std::uniform_real_distribution<>(0, 1)(random) < p; }
  void pump(Link &from, Link &to) {
    Bytes buffer(from.max_datagram());
    while (const size_t n = from.next_datagram(buffer.data(), now)) {
      ++datagrams;
      const int copies = chance(weather.loss) ? 0 : chance(weather.twice) ? 2 : 1;
      for (int i = 0; i < copies; ++i) {
        const auto extra = weather.jitter.count() == 0 ? 0 : static_cast<int64_t>(random() % static_cast<uint64_t>(weather.jitter.count()));
        air.emplace(now + weather.delay + Clock::duration(extra), std::pair(&to, Bytes(buffer.begin(), buffer.begin() + static_cast<long>(n))));
      }
    }
  }
  /// To the next thing that happens.
  void step() {
    pump(a, b);
    pump(b, a);
    auto next = std::min(a.deadline(), b.deadline());
    if (!air.empty()) next = std::min(next, air.begin()->first);
    now = std::max(now, next);
    while (!air.empty() && air.begin()->first <= now) {
      auto [to, bytes] = std::move(air.begin()->second);
      air.erase(air.begin());
      Header h;
      const size_t head = h.decode(bytes);
      ASSERT_NE(head, 0U);
      to->receive(h, std::span(bytes).subspan(head), now);
    }
    if (a.deadline() <= now) a.on_time(now);
    if (b.deadline() <= now) b.on_time(now);
  }
};

struct Case {
  const char *name;
  Weather weather;
  bool ordered;
  size_t window;
};
class RudpWeather : public testing::TestWithParam<Case> {};

TEST_P(RudpWeather, EveryMessageArrivesOnce) {
  const auto &[name, weather, ordered, window] = GetParam();
  for (unsigned seed = 1; seed <= 5; ++seed) {
    World w(weather, {.max_payload = 100, .window = window, .max_message = 5000, .ordered = ordered}, seed);
    constexpr uint32_t kCount = 600; // more segments than there are numbers before the overflow
    uint32_t sent[2] = {0, 0};
    std::set<uint32_t> got[2];
    Link *ends[2] = {&w.a, &w.b};
    std::vector<Bytes> messages;
    for (uint32_t i = 0; i < kCount; ++i) messages.push_back(numbered(i, 4 + w.random() % (i % 50 == 0 ? 4900 : 250)));
    int steps = 0;
    const auto is_done = [&] {
      return got[0].size() == kCount && got[1].size() == kCount && w.a.is_flushed() && w.b.is_flushed() && w.a.peer_closed() && w.b.peer_closed();
    };
    while (!is_done()) {
      ASSERT_LT(++steps, 2'000'000);
      ASSERT_FALSE(w.a.error()) << w.a.error().message();
      ASSERT_FALSE(w.b.error()) << w.b.error().message();
      for (int e = 0; e < 2; ++e) {
        while (sent[e] < kCount && ends[e]->can_send()) ends[e]->send(messages[sent[e]++]);
        if (sent[e] == kCount) ends[e]->close();
        while (ends[e]->front() != nullptr) {
          const auto m = ends[e]->take_front();
          const uint32_t n = number_of(m);
          ASSERT_LT(n, kCount);
          ASSERT_EQ(m, messages[n]);
          if (ordered) ASSERT_EQ(n, got[e].size());
          ASSERT_TRUE(got[e].insert(n).second) << "twice: " << n;
        }
      }
      w.step();
      if (HasFatalFailure()) return;
    }
  }
}

INSTANTIATE_TEST_SUITE_P(, RudpWeather,
                         testing::Values(Case{"Fair", {}, true, 256},
                                         Case{"Lossy", {.loss = 0.05}, true, 256},
                                         Case{"VeryLossy", {.loss = 0.3, .twice = 0.1, .jitter = 10ms}, true, 256},
                                         Case{"Mixed", {.twice = 0.2, .jitter = 30ms}, true, 64},
                                         Case{"SmallWindow", {.loss = 0.1, .jitter = 5ms}, true, 2},
                                         Case{"UnorderedLossy", {.loss = 0.2, .twice = 0.1, .jitter = 10ms}, false, 256},
                                         Case{"UnorderedSmallWindow", {.loss = 0.1, .jitter = 5ms}, false, 8}),
                         [](const auto &i) { return std::string(i.param.name); });

TEST(RudpLink, OneLossCostsOneRoundTripAndDoesNotStopUnorderedMessages) {
  for (const bool ordered : {true, false}) {
    World w({.delay = 10ms}, {.ordered = ordered});
    for (int i = 0; i < 20; ++i) w.step();
    for (uint32_t i = 0; i < 8; ++i) w.a.send(numbered(i, 50));
    const auto start = w.now;
    w.weather.loss = 1; // the first one only
    Bytes buffer(w.a.max_datagram());
    ASSERT_NE(w.a.next_datagram(buffer.data(), w.now), 0U);
    w.weather.loss = 0;
    std::vector<std::pair<uint32_t, Clock::duration>> got;
    while (got.size() < 8) {
      w.step();
      while (w.b.front() != nullptr) got.emplace_back(number_of(w.b.take_front()), w.now - start);
      ASSERT_LT(w.now - start, 1s);
    }
    EXPECT_EQ(w.a.retransmits(), 1U);
    EXPECT_LE(got.back().second, 31ms); // there, back, and there again
    if (ordered) EXPECT_EQ(got.front().first, 0U);
    else EXPECT_LE(got[6].second, 10ms); // the others did not wait
  }
}

TEST(RudpLink, AReaderThatStopsStopsTheSenderAndLosesNothing) {
  World w({.loss = 0.05, .jitter = 2ms}, {.window = 16});
  uint32_t sent = 0;
  const auto until = w.now + 60s;
  while (w.now < until) {
    while (w.a.can_send()) w.a.send(numbered(sent++, 100));
    w.step();
    ASSERT_FALSE(w.a.error());
  }
  EXPECT_LE(sent, 16U + 32U + 1);
  EXPECT_LT(w.datagrams, 400U); // it asks now and then, not all the time
  const auto resumed = w.now;
  for (uint32_t n = 0; n < sent; ++n) {
    while (w.b.front() == nullptr) w.step();
    ASSERT_EQ(number_of(w.b.take_front()), n);
  }
  EXPECT_LT(w.now - resumed, 5s);
}

TEST(RudpLink, SilenceEndsTheConnectionAndQuietDoesNot) {
  World w({.loss = 0.2}, {.keep_alive = 1s, .idle_timeout = 10s});
  const auto start = w.now;
  while (w.now < start + 10min) w.step();
  EXPECT_FALSE(w.a.error());
  EXPECT_FALSE(w.b.error());
  EXPECT_LT(w.datagrams, 3000U);
  w.weather.loss = 1;
  const auto gone = w.now;
  while (!w.a.error() || !w.b.error()) {
    w.step();
    ASSERT_LT(w.now - gone, 25s);
  }
  EXPECT_EQ(w.a.error(), std::errc::timed_out);
}

TEST(RudpLink, FloodsAreBounded) {
  // Somebody who knows the numbers but not the manners: ignores the window, never ends a message.
  const auto now = Clock::time_point{1h};
  Link l({.window = 16, .max_message = 10'000}, 1, 2, false, now);
  const Bytes payload(1000);
  Header h;
  h.to = 1;
  h.from = 2;
  h.flags = rudp::Data | rudp::First | rudp::Last;
  for (uint32_t i = 0; i < 10'000; ++i) {
    h.seq = rudp::kFirstSeq + i;
    l.receive(h, payload, now);
  }
  size_t n = 0;
  for (; l.front() != nullptr; l.pop()) ++n;
  EXPECT_EQ(n, 16U);

  Link m({.window = 16, .max_message = 10'000}, 1, 2, false, now);
  Bytes out(m.max_datagram());
  h.flags = rudp::Data | rudp::First;
  for (uint32_t i = 0; i < 100 && !m.error(); ++i) {
    h.seq = rudp::kFirstSeq + i;
    m.receive(h, payload, now);
    (void)m.next_datagram(out.data(), now);
    h.flags = rudp::Data;
  }
  EXPECT_EQ(m.error(), std::errc::message_size);
}

TEST(RudpLink, SegmentsLargerThanOursAreBoundedAndStillArrive) {
  for (const bool ordered : {true, false}) {
    // After a gap, as large as a datagram can be: what is kept has a limit.
    const RudpConfig ours{.max_payload = 100, .window = 64, .max_message = 200'000, .ordered = ordered};
    const auto now = Clock::time_point{1h};
    Link l(ours, 1, 2, false, now);
    const Bytes large(60'000);
    Header h;
    h.to = 1;
    h.from = 2;
    h.flags = rudp::Data | rudp::First | rudp::Last;
    for (uint32_t i = 1; i < 64; ++i) {
      h.seq = rudp::kFirstSeq + i;
      l.receive(h, large, now);
    }
    h.seq = rudp::kFirstSeq;
    l.receive(h, large, now);
    size_t n = 0;
    for (; l.front() != nullptr; l.pop()) ++n;
    EXPECT_GE(n, 1U);
    EXPECT_LE(n, 4U);

    // And with a sender that keeps to the rules all of it arrives, also if some of it is lost and the reader is slow.
    World w({.loss = 0.05, .jitter = 2ms}, {.max_payload = 20'000, .window = 64, .max_message = 200'000, .ordered = ordered});
    w.b = Link(ours, w.b.local_id(), w.a.local_id(), false, w.now);
    std::vector<uint32_t> got;
    uint32_t sent = 0;
    const auto until = w.now + 30min;
    while (got.size() < 200 && w.now < until) {
      while (sent < 200 && w.a.can_send()) w.a.send(numbered(sent++, 50'000));
      for (int i = 0; i < 20; ++i) w.step();
      if (w.b.front() != nullptr) got.push_back(number_of(w.b.take_front()));
      ASSERT_FALSE(w.a.error());
      ASSERT_FALSE(w.b.error());
    }
    std::ranges::sort(got);
    ASSERT_EQ(got.size(), 200U);
    for (uint32_t i = 0; i < 200; ++i) EXPECT_EQ(got[i], i);
  }
}

TEST(RudpHeader, RoundTripAndRubbish) {
  Header h;
  h.flags = rudp::Data | rudp::Ack;
  h.window = 0x1234;
  h.to = 0xdeadbeef;
  h.from = 0x01020304;
  h.seq = 0xffffffff;
  h.ack = 0x80000001;
  h.sack_size = 3;
  h.sack[2] = 0x81;
  std::array<std::byte, rudp::kMaxHeader> b{};
  const size_t n = h.encode(b.data());
  ASSERT_EQ(n, rudp::kMinHeader + 3);
  Header g;
  ASSERT_EQ(g.decode(std::span(b).first(n)), n);
  EXPECT_EQ(std::tie(g.flags, g.window, g.to, g.from, g.seq, g.ack, g.sack_size, g.sack),
            std::tie(h.flags, h.window, h.to, h.from, h.seq, h.ack, h.sack_size, h.sack));
  for (size_t i = 0; i < n; ++i) EXPECT_EQ(g.decode(std::span(b).first(i)), 0U);
  b[20] = std::byte{33};
  EXPECT_EQ(g.decode(b), 0U);
  b[0] = std::byte{1};
  EXPECT_EQ(g.decode(b), 0U);
}

// ── A system without room ─────────────────────────────────────────────────────
// Linux never lets one wait for datagrams to the same machine, so this program refuses itself.

int g_refuse_every = 0; // 0: never
int g_refused = 0;

// ── Sockets ──────────────────────────────────────────────────────────────────

int g_echoes = 0; // that run; a coroutine that nobody owns has to end before its reactor does

class RudpSockets : public testing::TestWithParam<NamedReactor> {
protected:
  std::unique_ptr<Reactor> reactor = make_reactor(GetParam().second);
  void SetUp() override { Reactor::set_current(reactor.get()); }
  void TearDown() override {
    reactor.reset();
    Reactor::set_current(nullptr);
  }
  template <typename F>
  void run(F f, std::chrono::seconds limit = 30s) {
    bool done = false;
    auto t = [](F &body, bool &d) -> Task<void> {
      co_await body();
      while (g_echoes != 0) co_await sleep(1);
      d = true;
    }(f, done);
    t.resume();
    const auto until = Clock::now() + limit;
    while (!done && Clock::now() < until) (void)reactor->poll(10);
    ASSERT_TRUE(done) << "did not finish";
  }
  static RudpListener listen(RudpConfig c = {}, size_t backlog = 128) {
    return std::move(*RudpListener::bind(*SocketAddr::from_ipv4("127.0.0.1", 0), c, backlog));
  }
};

void start(Task<void> t) {
  t.resume();
  t.detach();
}

Task<void> echo(RudpSocket s) {
  ++g_echoes;
  while (auto m = co_await s.recv()) {
    if (!*m) break;
    if (!co_await s.send(**m)) break;
  }
  (void)co_await s.close();
  --g_echoes;
}

TEST_P(RudpSockets, Echo) {
  run([]() -> Task<void> {
    auto listener = listen();
    auto client = co_await RudpSocket::connect(*listener.local_address());
    CO_ASSERT(client);
    auto server = co_await listener.accept();
    CO_ASSERT(server);
    start(echo(std::move(*server)));
    for (const size_t size : {0UL, 1UL, 1200UL, 1201UL, 100'000UL, 1UL << 20U}) {
      const auto m = numbered(7, size);
      EXPECT_TRUE((co_await client->send(m)).has_value());
      auto back = co_await client->recv();
      CO_ASSERT(back && *back);
      EXPECT_EQ(**back, m) << size;
    }
    EXPECT_EQ((co_await client->send(Bytes((1U << 20U) + 1))).error(), std::errc::message_size);
    EXPECT_GT(client->round_trip().count(), 0);
    EXPECT_TRUE((co_await client->close()).has_value());
    auto end = co_await client->recv();
    CO_ASSERT(end);
    EXPECT_FALSE(*end);
    EXPECT_EQ((co_await client->send(Bytes(1))).error(), std::errc::broken_pipe);
  });
}

TEST_P(RudpSockets, Ipv6AndMoves) {
  run([]() -> Task<void> {
    auto bound = RudpListener::bind(*SocketAddr::from_ipv6("::1", 0));
    if (!bound) co_return; // no IPv6 here
    auto listener = std::move(*bound);
    const auto address = *listener.local_address();
    auto a = co_await RudpSocket::connect(address);
    auto b = co_await RudpSocket::connect(address);
    CO_ASSERT(a && b);
    EXPECT_EQ(a->remote().port(), address.port());
    EXPECT_EQ(a->retransmits(), 0U);
    auto at_a = co_await listener.accept();
    auto at_b = co_await listener.accept();
    CO_ASSERT(at_a && at_b);
    CO_ASSERT(co_await a->send(numbered(1, 10)));
    CO_ASSERT(co_await b->send(numbered(2, 10)));
    const auto one = co_await at_a->recv();
    CO_ASSERT(one && *one);
    EXPECT_EQ(number_of(**one), 1U);
    *a = std::move(*b); // lets the first connection go
    const auto end = co_await at_a->recv();
    CO_ASSERT(end);
    EXPECT_FALSE(*end);
    CO_ASSERT(co_await a->send(numbered(3, 10)));
    for (const uint32_t n : {2U, 3U}) {
      const auto m = co_await at_b->recv();
      CO_ASSERT(m && *m);
      EXPECT_EQ(number_of(**m), n);
    }

    listener = listen(); // the other port is free again
    EXPECT_NE(listener.local_address()->port(), address.port());
    auto c = co_await RudpSocket::connect(*listener.local_address());
    EXPECT_TRUE(c);
  });
}

// The sender waits for the reader, also when the system has no room for datagrams.
TEST_P(RudpSockets, ASenderWaitsForItsReader) {
  run([]() -> Task<void> {
    auto listener = listen({.window = 256});
    auto client = co_await RudpSocket::connect(*listener.local_address(), {.window = 256});
    CO_ASSERT(client);
    int small = 4096;
    auto server = co_await listener.accept();
    CO_ASSERT(server);
    for (int fd = 3; fd < 64; ++fd) (void)::setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &small, sizeof(small)); // both of them
    constexpr uint32_t kCount = 3000;
    bool sent = false;
    auto sender = [](RudpSocket &s, bool &done) -> Task<void> {
      for (uint32_t i = 0; i < kCount; ++i) EXPECT_TRUE(co_await s.send(numbered(i, 1000)));
      done = true;
    }(*client, sent);
    sender.resume();
    co_await sleep(20);
    EXPECT_FALSE(sent);
    for (uint32_t i = 0; i < kCount; ++i) {
      const auto m = co_await server->recv();
      CO_ASSERT(m && *m);
      CO_ASSERT(number_of(**m) == i);
    }
    co_await sender;
    EXPECT_TRUE(sent);
  });
}

TEST_P(RudpSockets, TheSystemHasNoRoom) {
  run([]() -> Task<void> {
    auto listener = listen();
    auto client = co_await RudpSocket::connect(*listener.local_address());
    CO_ASSERT(client);
    auto server = co_await listener.accept();
    CO_ASSERT(server);
    start(echo(std::move(*server)));
    g_refused = 0;
    for (const int every : {2, 3, 7}) {
      g_refuse_every = every;
      for (uint32_t i = 0; i < 20; ++i) {
        const auto m = numbered(i, 20'000);
        EXPECT_TRUE(co_await client->send(m));
        const auto back = co_await client->recv();
        CO_ASSERT(back && *back);
        EXPECT_TRUE(**back == m);
      }
    }
    g_refuse_every = 0;
    EXPECT_GT(g_refused, 100);
    EXPECT_TRUE(co_await client->close());
  });
  g_refuse_every = 0;
}

TEST_P(RudpSockets, TheOtherSideDoesNotWantToConnect) {
  run([]() -> Task<void> {
    auto other = UdpSocket::bind(*SocketAddr::from_ipv4("127.0.0.1", 0));
    CO_ASSERT(other);
    start([](UdpSocket &s) -> Task<void> {
      ++g_echoes;
      std::array<std::byte, 2000> b{};
      const auto got = co_await s.recv_from(b);
      Header h;
      EXPECT_TRUE(got && h.decode(std::span<const std::byte>(b).first(got->size)) != 0 && (h.flags & rudp::Syn) != 0);
      Header no;
      no.flags = rudp::Rst;
      for (const uint32_t to : {h.from + 1, h.from}) { // only the second one is meant for it
        no.to = to;
        (void)co_await s.send_to(std::span<const std::byte>(b).first(no.encode(b.data())), got->from);
      }
      --g_echoes;
    }(*other));
    const auto t = Clock::now();
    const auto r = co_await RudpSocket::connect(*other->local_address(), {.connect_timeout = 10s});
    EXPECT_EQ(r.error(), std::errc::connection_refused);
    EXPECT_LT(Clock::now() - t, 5s);
  });
}

// The memory goes round: from the reader's message to what arrives next.
TEST_P(RudpSockets, ReceivesIntoAMessage) {
  run([]() -> Task<void> {
    auto listener = listen();
    auto client = co_await RudpSocket::connect(*listener.local_address());
    CO_ASSERT(client);
    auto server = co_await listener.accept();
    CO_ASSERT(server);
    start([](RudpSocket s) -> Task<void> {
      ++g_echoes;
      RudpSocket::Message m;
      while ((co_await s.recv(m)).value_or(false))
        if (!co_await s.send(m)) break;
      (void)co_await s.close();
      --g_echoes;
    }(std::move(*server)));
    RudpSocket::Message back(5'000, std::byte{0xEE}); // what is in it before does not matter
    for (const size_t size : {3UL, 1200UL, 0UL, 1UL, 5000UL, 2UL, 1201UL, 300'000UL, 7UL}) {
      const uint32_t count = size <= 5000 ? 40 : 1; // more than both sides can hold would wait for a reader
      for (uint32_t i = 0; i < count; ++i) EXPECT_TRUE((co_await client->send(numbered(i, size))).has_value());
      for (uint32_t i = 0; i < count; ++i) {
        const auto r = co_await client->recv(back);
        CO_ASSERT(r && *r);
        EXPECT_EQ(back, numbered(i, size)) << size;
      }
    }
    EXPECT_TRUE((co_await client->close()).has_value());
    const auto kept = back;
    const auto end = co_await client->recv(back);
    CO_ASSERT(end);
    EXPECT_FALSE(*end);
    EXPECT_EQ(back, kept);
    client->abort();
    EXPECT_FALSE((co_await client->recv(back)).value_or(false));
  });
}

// Something between client and server that counts what goes through it.
Task<void> relay(UdpSocket &s, SocketAddr server, int &count, bool &stop) {
  ++g_echoes;
  std::array<std::byte, 2048> buffer;
  std::optional<SocketAddr> client;
  while (!stop) {
    const auto r = co_await s.recv_from(buffer);
    if (!r) break;
    if (r->from.port() != server.port()) client = r->from;
    ++count;
    (void)co_await s.send_to(std::span(buffer).first(r->size), r->from.port() == server.port() ? *client : server);
  }
  --g_echoes;
}

TEST_P(RudpSockets, AnAnswerCarriesTheConfirmation) {
  run([]() -> Task<void> {
    auto listener = listen();
    auto between = UdpSocket::bind(*SocketAddr::from_ipv4("127.0.0.1", 0));
    CO_ASSERT(between);
    int count = 0;
    bool stop = false;
    start(relay(*between, *listener.local_address(), count, stop));
    auto client = co_await RudpSocket::connect(*between->local_address());
    CO_ASSERT(client);
    auto server = co_await listener.accept();
    CO_ASSERT(server);
    start(echo(std::move(*server)));
    const auto m = numbered(7, 100);
    for (int i = 0; i < 10; ++i) {
      (void)co_await client->send(m);
      (void)co_await client->recv();
    }
    count = 0;
    for (int i = 0; i < 100; ++i) {
      (void)co_await client->send(m);
      auto back = co_await client->recv();
      CO_ASSERT(back && *back && **back == m);
    }
    EXPECT_LE(count, 220) << "one datagram there and one back for each message";
    (void)co_await client->close();
    while (g_echoes > 1) co_await sleep(1); // the other side closes through the relay as well
    stop = true;
    const std::byte last{};
    (void)co_await between->send_to(std::span(&last, 1), *between->local_address());
    while (g_echoes != 0) co_await sleep(1); // it still uses the socket
  });
}

TEST_P(RudpSockets, ManyConnectionsOnOnePort) {
  run([]() -> Task<void> {
    auto listener = listen({}, 4);
    auto serve = [](RudpListener &l) -> Task<void> {
      while (auto s = co_await l.accept()) start(echo(std::move(*s)));
    }(listener);
    serve.resume();
    int finished = 0;
    auto client = [](SocketAddr to, uint32_t id, int &n) -> Task<void> {
      auto s = co_await RudpSocket::connect(to);
      CO_ASSERT(s);
      for (uint32_t i = 0; i < 20; ++i) {
        EXPECT_TRUE((co_await s->send(numbered(id * 1000 + i, 700))).has_value());
        auto m = co_await s->recv();
        EXPECT_FALSE(m.error_or(std::error_code{})) << m.error().message() << " in round " << i;
        CO_ASSERT(m && *m);
        EXPECT_EQ(**m, numbered(id * 1000 + i, 700));
      }
      ++n;
    };
    for (uint32_t i = 0; i < 100; ++i) start(client(*listener.local_address(), i, finished));
    for (int i = 0; i < 2000 && finished < 100; ++i) co_await sleep(10);
    EXPECT_EQ(finished, 100);
    listener.close();
    EXPECT_TRUE(serve.await_ready());
  });
}

TEST_P(RudpSockets, NoMoreConnectionsThanAllowed) {
  run([]() -> Task<void> {
    auto listener = listen({.max_connections = 2});
    // Only for the one that must fail: a busy Mac now and then keeps the datagrams of all programs for 0.3 s.
    const RudpConfig hasty{.connect_timeout = 300ms};
    auto a = co_await RudpSocket::connect(*listener.local_address());
    auto b = co_await RudpSocket::connect(*listener.local_address());
    CO_ASSERT(a && b);
    auto of_a = co_await listener.accept();
    auto of_b = co_await listener.accept();
    CO_ASSERT(of_a && of_b);
    auto c = co_await RudpSocket::connect(*listener.local_address(), hasty);
    EXPECT_EQ(c.error_or(std::error_code{}), std::errc::timed_out);
    a->abort();
    of_a->abort();
    co_await sleep(20);
    auto d = co_await RudpSocket::connect(*listener.local_address());
    CO_ASSERT(d);
    EXPECT_TRUE((co_await d->send(numbered(7, 10))).has_value());
    auto next = co_await listener.accept();
    CO_ASSERT(next);
    auto m = co_await next->recv();
    CO_ASSERT(m && *m);
    EXPECT_TRUE((co_await of_b->send(numbered(3, 10))).has_value()); // those that were there are not disturbed
    auto n = co_await b->recv();
    CO_ASSERT(n && *n);
    EXPECT_EQ(number_of(**n), 3U);
  });
}

TEST_P(RudpSockets, WhatWasSentArrivesEvenIfTheSocketIsGone) {
  run([]() -> Task<void> {
    auto listener = listen();
    {
      auto client = co_await RudpSocket::connect(*listener.local_address());
      CO_ASSERT(client);
      for (uint32_t i = 0; i < 300; ++i) EXPECT_TRUE((co_await client->send(numbered(i, 1000))).has_value());
    }
    auto server = co_await listener.accept();
    CO_ASSERT(server);
    for (uint32_t i = 0; i < 300; ++i) {
      auto m = co_await server->recv();
      CO_ASSERT(m && *m);
      EXPECT_EQ(number_of(**m), i);
    }
    auto end = co_await server->recv();
    CO_ASSERT(end);
    EXPECT_FALSE(*end);
  });
}

TEST_P(RudpSockets, NobodyThere) {
  run([]() -> Task<void> {
    auto silent = UdpSocket::bind(*SocketAddr::from_ipv4("127.0.0.1", quiet_port())); // open, but does not answer
    CO_ASSERT(silent);
    sockaddr_in a{};
    socklen_t n = sizeof(a);
    ::getsockname(silent->fd(), reinterpret_cast<sockaddr *>(&a), &n);
    const auto address = SocketAddr::from_sockaddr_in(a, ntohs(a.sin_port));
    auto r = co_await RudpSocket::connect(address, {.connect_timeout = 300ms});
    EXPECT_EQ(r.error(), std::errc::timed_out);
    { const UdpSocket gone = std::move(*silent); }
    r = co_await RudpSocket::connect(address, {.connect_timeout = 3s});
    EXPECT_EQ(r.error(), std::errc::connection_refused);
  });
}

TEST_P(RudpSockets, AbortReachesBothSidesAndThoseWhoWait) {
  run([]() -> Task<void> {
    auto listener = listen();
    auto client = co_await RudpSocket::connect(*listener.local_address());
    CO_ASSERT(client);
    auto server = co_await listener.accept();
    CO_ASSERT(server);
    std::error_code here;
    std::error_code there;
    auto wait = [](RudpSocket &s, std::error_code &e) -> Task<void> { e = (co_await s.recv()).error(); };
    auto w1 = wait(*client, here);
    auto w2 = wait(*server, there);
    w1.resume();
    w2.resume();
    client->abort();
    for (int i = 0; i < 2000 && !there; ++i) co_await sleep(5);
    EXPECT_EQ(here, std::errc::operation_canceled);
    EXPECT_EQ(there, std::errc::connection_reset);
    EXPECT_EQ((co_await client->send(Bytes(1))).error(), std::errc::operation_canceled);

    std::error_code accepting;
    auto w3 = [](RudpListener &l, std::error_code &e) -> Task<void> { e = (co_await l.accept()).error(); }(listener, accepting);
    w3.resume();
    listener.close();
    EXPECT_EQ(accepting, std::errc::operation_canceled);
  });
}

TEST_P(RudpSockets, CoroutinesThatWaitCanBeDestroyed) {
  run([]() -> Task<void> {
    auto listener = listen();
    auto client = co_await RudpSocket::connect(*listener.local_address());
    CO_ASSERT(client);
    {
      const Task<Result<std::optional<RudpSocket::Message>>> r = client->recv();
      r.resume();
      auto a = listener.accept();
      auto b = listener.accept();
      a.resume();
      b.resume();
      auto c = RudpSocket::connect(*listener.local_address());
      c.resume();
    }
    co_await sleep(50);
    auto server = co_await listener.accept();
    CO_ASSERT(server);
    EXPECT_TRUE((co_await server->send(numbered(5, 10))).has_value());
    auto m = co_await client->recv();
    CO_ASSERT(m && *m);
    EXPECT_EQ(number_of(**m), 5U);
  });
}

// Three wait for a message each. Whatever arrives together, everyone gets one, and none gets nothing.
TEST_P(RudpSockets, SeveralWaitForTheSameSocket) {
  run([]() -> Task<void> {
    auto listener = listen();
    auto client = co_await RudpSocket::connect(*listener.local_address());
    CO_ASSERT(client);
    auto server = co_await listener.accept();
    CO_ASSERT(server);
    std::vector<uint32_t> got;
    const auto reader = [](RudpSocket &s, std::vector<uint32_t> &all) -> Task<void> {
      const auto m = co_await s.recv();
      CO_ASSERT(m && *m);
      all.push_back(number_of(**m));
    };
    for (uint32_t round = 0; round < 20; ++round) {
      got.clear();
      const std::array readers{reader(*client, got), reader(*client, got), reader(*client, got)};
      for (const auto &r : readers) r.resume();
      for (uint32_t i = 0; i < 3; ++i) {
        EXPECT_TRUE((co_await server->send(numbered(i, 10))).has_value());
        if (round % 3 == i) co_await sleep(1);
      }
      for (int i = 0; i < 1000 && got.size() < 3; ++i) co_await sleep(1);
      EXPECT_EQ(got, (std::vector<uint32_t>{0, 1, 2}));
    }
  });
}

TEST_P(RudpSockets, TimeLimits) {
  run([]() -> Task<void> {
    auto listener = listen();
    auto client = co_await RudpSocket::connect(*listener.local_address());
    CO_ASSERT(client);
    auto server = co_await listener.accept();
    CO_ASSERT(server);
    RudpSocket::Message m;
    for (int i = 0; i < 3; ++i) EXPECT_EQ((co_await with_timeout(client->recv(m), 2ms)).error(), std::errc::timed_out);
    EXPECT_TRUE((co_await server->send(numbered(9, 10))).has_value());
    const auto r = co_await with_timeout(client->recv(m), 5s);
    CO_ASSERT(r && *r);
    EXPECT_EQ(number_of(m), 9U);
    // It is sent by the call, whether somebody waits for the result or not.
    (void)server->send(numbered(10, 10));
    auto later = client->recv(m);
    co_await sleep(20);
    EXPECT_TRUE((co_await later).value_or(false));
    EXPECT_EQ(number_of(m), 10U);
  });
}

TEST_P(RudpSockets, StrangersGetNothing) {
  run([]() -> Task<void> {
    auto listener = listen();
    const auto address = *listener.local_address();
    auto stranger = UdpSocket::bind(*SocketAddr::from_ipv4("127.0.0.1", 0));
    CO_ASSERT(stranger);
    std::mt19937 random(3);
    std::array<std::byte, rudp::kMaxHeader> b{};
    // Rubbish, connections nobody opened, and requests to open that are not followed up.
    for (int i = 0; i < 3000; ++i) {
      for (auto &x : b) x = static_cast<std::byte>(random());
      if (i % 3 != 0) {
        Header h;
        h.flags = i % 3 == 1 ? rudp::Syn : static_cast<uint8_t>(random());
        h.to = h.flags == rudp::Syn ? 0 : random();
        h.from = random();
        (void)h.encode(b.data());
      }
      (void)co_await stranger->send_to(b, address);
      if (i % 50 == 0) co_await sleep(0);
    }
    auto client = co_await RudpSocket::connect(address);
    CO_ASSERT(client);
    EXPECT_TRUE((co_await client->send(numbered(1, 10))).has_value());
    auto server = co_await listener.accept(); // the first one: the stranger has opened none
    CO_ASSERT(server);
    auto m = co_await server->recv();
    CO_ASSERT(m && *m);
    EXPECT_EQ(number_of(**m), 1U);
  });
}

INSTANTIATE_TEST_SUITE_P(, RudpSockets, testing::ValuesIn(kinds()), [](const auto &i) { return i.param.first; });

} // namespace

extern "C" ssize_t sendto(int fd, const void *data, size_t n, int flags, const sockaddr *to, socklen_t size) {
  using Send = ssize_t (*)(int, const void *, size_t, int, const sockaddr *, socklen_t);
  static const auto real = reinterpret_cast<Send>(::dlsym(RTLD_NEXT, "sendto"));
  static int count = 0;
  static int refused_fd = -1;
  // Not twice in a row: there is room at once, and a system that says no once more tells when that changes.
  if (g_refuse_every != 0 && ++count % g_refuse_every == 0 && std::exchange(refused_fd, fd) != fd) {
    ++g_refused;
    errno = EAGAIN;
    return -1;
  }
  if (refused_fd == fd) refused_fd = -1;
  return real(fd, data, n, flags, to, size);
}
