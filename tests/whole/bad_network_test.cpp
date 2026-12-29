/**
 * @file bad_network_test.cpp
 * @brief What two programs say to each other over a network that breaks off at any byte, falls silent, or changes bits.
 *
 * Every answer has to be that of its question, nothing may be done twice, nobody may wait for ever, and when the network is good
 * again all has to work again.
 */

#include "bad_network.hpp"
#include "msg_link_test.hpp"

#include <qbuem/http/fetch.hpp>
#include <qbuem/qbuem_stack.hpp>

#include <cstdio>
#include <map>

using namespace link_test;

namespace far {
struct Work {
  using Answer = std::string;
  int number;
  std::string text;
};
using Api = Protocol<Work>;
} // namespace far

namespace {
std::string text_of(int number) {
  std::string s = std::to_string(number) + ":";
  s.resize(s.size() + static_cast<size_t>(number * 37 % 3000), static_cast<char>('a' + number % 26));
  return s;
}
struct Counts {
  void did(int number) {
    const std::lock_guard lock(mu);
    ++done[number];
  }
  int twice() {
    const std::lock_guard lock(mu);
    return static_cast<int>(std::ranges::count_if(done, [](const auto &d) { return d.second > 1; }));
  }
  std::mutex mu;
  std::map<int, int> done;
};
Counts g_counts;
struct Worker {
  static std::string on(far::Work &m) {
    g_counts.did(m.number);
    return m.text + "!";
  }
};
struct Tally {
  int good = 0, failed = 0, wrong = 0;
};
constexpr int kAtOnce = 8;
constexpr int kEach = 250;

/// `ask(number)` gives the answer, or nothing.
template <typename F>
Task<void> all_at_once(Tally &t, int begin, int each, F ask) {
  int running = kAtOnce;
  AsyncChannel<int> over(kAtOnce);
  std::vector<Task<void>> all;
  for (int i = 0; i < kAtOnce; ++i) {
    all.push_back([](Tally &tally, int from, int n, F &f, AsyncChannel<int> &end) -> Task<void> {
      for (int k = 0; k < n; ++k) {
        const int number = from + k;
        const std::optional<std::string> r = co_await f(number);
        if (!r) {
          ++tally.failed;
          co_await sleep(30); // the link may not be there at the moment
        } else if (*r == text_of(number) + "!") {
          ++tally.good;
        } else {
          ++tally.wrong;
        }
      }
      (void)end.try_send(0);
    }(t, begin + i * each, each, ask, over));
    all.back().start();
  }
  while (running-- > 0) (void)co_await over.recv();
  for (auto &a : all) co_await a;
}
} // namespace

class BadNetworkTest : public testing::TestWithParam<int> {};
INSTANTIATE_TEST_SUITE_P(Flips, BadNetworkTest, testing::Values(0, 100));

TEST_P(BadNetworkTest, Links) {
  g_counts.done.clear();
  const LinkOptions options{.dead_after = 300ms, .on_change = [](LinkChange, std::string_view) {}};
  ServerOf<far::Api, Worker> server("tcp:127.0.0.1:0", options);
  BadNetwork network(static_cast<uint16_t>(server.door->port()), {.budget = 400'000, .flips = GetParam()});
  ClientOf<far::Api> client("tcp:127.0.0.1:" + std::to_string(network.port), options);
  const auto ask = [&](int number) -> Task<std::optional<std::string>> {
    auto r = co_await client.to.ask(far::Work{number, text_of(number)}, 1s);
    if (!r) co_return std::nullopt;
    co_return std::move(*r);
  };
  Tally t;
  client.loop.run([&]() -> Task<void> { co_await all_at_once(t, 0, kEach, ask); });
  std::printf("  %d good, %d failed, %d wrong, %d connections broken, %d bits flipped\n", t.good, t.failed, t.wrong, network.broken.load(), network.flipped.load());
  EXPECT_EQ(t.good + t.failed + t.wrong, kAtOnce * kEach);
  EXPECT_GT(t.good, 0);
  EXPECT_GT(network.broken + network.flipped, 2);
  if (GetParam() == 0) { // a wrong bit in a text is a wrong text: TCP finds almost all of them out, not we
    EXPECT_EQ(t.wrong, 0);
    EXPECT_EQ(g_counts.twice(), 0);
    EXPECT_GT(t.good, kAtOnce * kEach / 4); // a wrong length costs the connection much more time than one that breaks off
  }
  network.mend();
  ASSERT_TRUE(eventually([&] { return client.to.ask_blocking(far::Work{-1, "x"}, 1s).has_value(); }));
  Tally later;
  client.loop.run([&]() -> Task<void> { co_await all_at_once(later, 1'000'000, 50, ask); });
  EXPECT_EQ(later.good, kAtOnce * 50) << later.failed << " failed, " << later.wrong << " wrong";
}

TEST_P(BadNetworkTest, Web) {
  Counts posted;
  App app(1);
  app.set_signal_handling(false);
  app.get("/work", [](const Request &q, Response &r) { r.body(text_of(std::atoi(std::string(q.query("n")).c_str())) + "!"); });
  app.post("/work", [&](const Request &q, Response &r) {
    posted.did(std::atoi(std::string(q.query("n")).c_str()));
    r.body(std::string(q.body()) + "!");
  });
  std::thread serving([&] { EXPECT_TRUE(app.listen(0)); });
  ASSERT_TRUE(eventually([&] { return app.port() != 0; }));
  {
    BadNetwork network(static_cast<uint16_t>(app.port()), {.budget = 60'000, .flips = GetParam()});
    Loop loop;
    FetchClient client;
    const auto ask = [&](int number) -> Task<std::optional<std::string>> {
      auto q = client.request("http://127.0.0.1:" + std::to_string(network.port) + "/work?n=" + std::to_string(number));
      if (number % 2 == 0) q.post().body(text_of(number));
      const auto r = co_await q.timeout(1s).send();
      if (!r || r->status() != 200) co_return std::nullopt;
      co_return std::string(r->body());
    };
    Tally t;
    loop.run([&]() -> Task<void> { co_await all_at_once(t, 0, kEach, ask); });
    std::printf("  %d good, %d failed, %d wrong, %d connections broken, %d bits flipped\n", t.good, t.failed, t.wrong, network.broken.load(), network.flipped.load());
    EXPECT_EQ(t.good + t.failed + t.wrong, kAtOnce * kEach);
    EXPECT_GT(t.good, kAtOnce * kEach / 4);
    EXPECT_GT(network.broken, 3);
    if (GetParam() == 0) {
      EXPECT_EQ(t.wrong, 0);
      EXPECT_EQ(posted.twice(), 0);
    }
    network.mend();
    std::this_thread::sleep_for(50ms);
    Tally later;
    loop.run([&]() -> Task<void> {
      client.clear_pool();
      co_await all_at_once(later, 1'000'000, 50, ask);
    });
    EXPECT_EQ(later.good, kAtOnce * 50) << later.failed << " failed, " << later.wrong << " wrong";
  }
  app.stop();
  serving.join();
}
