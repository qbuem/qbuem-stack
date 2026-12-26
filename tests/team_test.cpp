/**
 * @file team_test.cpp
 * @brief Kinds of CPUs, and computing on several at once.
 */

#include "test.hpp"

#include <qbuem/core/cpus.hpp>
#include <qbuem/core/dispatcher.hpp>
#include <qbuem/core/team.hpp>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <memory>
#include <numeric>
#include <stdexcept>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

using namespace qbuem;
using namespace std::chrono_literals;

namespace {

/// A folder like /sys/devices.
struct Machine {
  Machine() : at(std::filesystem::temp_directory_path() / ("qbuem_cpus." + std::to_string(::getpid()))) { std::filesystem::remove_all(at); }
  ~Machine() { std::filesystem::remove_all(at); }
  void file(const std::string &name, const std::string &text) const {
    std::filesystem::create_directories((at / name).parent_path());
    std::ofstream(at / name) << text << '\n';
  }
  void cpu(int n, int chip, const std::string &shares, const std::string &size, int capacity = 0) const {
    const std::string c = "system/cpu/cpu" + std::to_string(n);
    file(c + "/topology/physical_package_id", std::to_string(chip));
    file(c + "/cache/index0/level", "1");
    file(c + "/cache/index0/shared_cpu_list", std::to_string(n));
    file(c + "/cache/index0/size", "32K");
    file(c + "/cache/index1/level", "3");
    file(c + "/cache/index1/shared_cpu_list", shares);
    file(c + "/cache/index1/size", size);
    if (capacity != 0) file(c + "/cpu_capacity", std::to_string(capacity));
  }
  [[nodiscard]] std::vector<CpuGroup> groups(const std::vector<int> &cpus) const { return detail::read_cpu_groups(at.string(), cpus); }
  std::filesystem::path at;
};

} // namespace

TEST(CpusTest, ThisMachine) {
  const auto groups = cpu_groups();
  ASSERT_FALSE(groups.empty());
  size_t all = 0;
  for (const auto &g : groups) {
    EXPECT_GT(g.count, 0U);
    all += g.count;
  }
  EXPECT_EQ(groups.front().kind, CpuKind::Fast);
  EXPECT_EQ(all, cpu_count(CpuKind::Fast) + cpu_count(CpuKind::Slow));
  EXPECT_LE(all, std::max(1U, std::thread::hardware_concurrency()));
}

TEST(CpusTest, ArmWithThreeKinds) {
  const Machine m;
  for (int i = 0; i < 4; ++i) m.cpu(i, 0, "0-3", "2048K", 400);
  for (int i = 4; i < 7; ++i) m.cpu(i, 0, "4-6", "4096K", 800);
  m.cpu(7, 0, "7", "8M", 1000);
  const auto g = m.groups({0, 1, 2, 3, 4, 5, 6, 7});
  ASSERT_EQ(g.size(), 3U);
  EXPECT_EQ(g[0].cpus, (std::vector{7}));
  EXPECT_EQ(g[0].speed, 1024U);
  EXPECT_EQ(g[0].cache, size_t{8} << 20U);
  EXPECT_EQ(g[1].cpus, (std::vector{4, 5, 6}));
  EXPECT_EQ(g[1].kind, CpuKind::Fast);
  EXPECT_EQ(g[2].cpus, (std::vector{0, 1, 2, 3}));
  EXPECT_EQ(g[2].kind, CpuKind::Slow);
}

TEST(CpusTest, X86WithTwoKinds) {
  const Machine m;
  for (int i = 0; i < 6; ++i) m.cpu(i, 0, "0-5", "30M");
  m.file("cpu_atom/cpus", "4-5");
  const auto g = m.groups({0, 1, 2, 3, 4, 5});
  ASSERT_EQ(g.size(), 2U);
  EXPECT_EQ(g[0].cpus, (std::vector{0, 1, 2, 3}));
  EXPECT_EQ(g[1].cpus, (std::vector{4, 5}));
  EXPECT_EQ(g[1].kind, CpuKind::Slow);
}

TEST(CpusTest, TwoChipsAndSomeForbidden) {
  const Machine m;
  for (int i = 0; i < 4; ++i) m.cpu(i, i / 2, i < 2 ? "0-1" : "2-3", "16M");
  m.file("system/node/online", "0-1");
  m.file("system/node/node0/cpulist", "0-1");
  m.file("system/node/node1/cpulist", "2-3");
  const auto g = m.groups({1, 2, 3}); // as in a container
  ASSERT_EQ(g.size(), 2U);
  EXPECT_EQ(g[0].cpus, (std::vector{1}));
  EXPECT_EQ(g[1].cpus, (std::vector{2, 3}));
  EXPECT_EQ(g[1].chip, 1);
  EXPECT_EQ(g[1].node, 1);
}

TEST(CpusTest, NothingIsKnown) {
  const Machine m;
  const auto g = m.groups({0, 1, 2});
  ASSERT_EQ(g.size(), 1U);
  EXPECT_EQ(g[0].count, 3U);
  EXPECT_EQ(g[0].cache, 0U);
}

TEST(CpusTest, AThreadMayPrefer) {
  for (const CpuKind k : {CpuKind::Slow, CpuKind::Fast}) {
    bool ok = false;
    std::thread([&] { ok = prefer_cpus(k).has_value(); }).join();
    EXPECT_TRUE(ok);
  }
}

TEST(TeamTest, EveryNumberOnce) {
  for (const size_t threads : {1U, 2U, 5U, 16U}) {
    Team team({.threads = threads});
    EXPECT_EQ(team.threads(), threads);
    for (const size_t n : {0U, 1U, 2U, 7U, 1000U, 30000U})
      for (const size_t grain : {0U, 1U, 3U, 100000U}) {
        std::vector<std::atomic<int>> seen(n);
        team.for_each(n, [&](size_t i) { ++seen[i]; }, grain);
        EXPECT_TRUE(std::ranges::all_of(seen, [](const auto &s) { return s == 1; }));
      }
  }
}

TEST(TeamTest, RangesAreNotSmallerThanAsked) {
  Team team({.threads = 4});
  std::atomic<size_t> all{0}, small{0};
  team.for_ranges(10007, [&](size_t from, size_t to) {
    all += to - from;
    if (to - from < 64 && to != 10007) ++small;
  }, 64);
  EXPECT_EQ(all, 10007U);
  EXPECT_EQ(small, 0U);
}

TEST(TeamTest, ReallyAtTheSameTime) {
  Team team({.threads = 4});
  std::atomic<int> here{0};
  std::atomic<bool> all{false};
  // Each waits for the others: alone nobody could end this.
  team.for_each(4, [&](size_t) {
    if (++here == 4) all = true;
    for (const auto end = std::chrono::steady_clock::now() + 20s; !all && std::chrono::steady_clock::now() < end;) std::this_thread::yield();
  });
  EXPECT_TRUE(all);
}

TEST(TeamTest, WakesThoseThatSleep) {
  Team team({.threads = 4, .busy_poll = 0ns});
  for (int round = 0; round < 20; ++round) {
    std::this_thread::sleep_for(2ms);
    std::atomic<int> here{0};
    team.for_each(4, [&](size_t) {
      ++here;
      for (const auto end = std::chrono::steady_clock::now() + 20s; here < 4 && std::chrono::steady_clock::now() < end;) std::this_thread::yield();
    });
    ASSERT_EQ(here, 4);
  }
}

TEST(TeamTest, TheSameSumWithAnyNumberOfThreads) {
  std::vector<double> v(100003);
  for (size_t i = 0; i < v.size(); ++i) v[i] = 1.0 / static_cast<double>(i + 1);
  const auto sum = [&](size_t threads) {
    Team team({.threads = threads});
    return team.reduce(v.size(), 0.0, [&](size_t from, size_t to) {
      return std::accumulate(v.begin() + static_cast<std::ptrdiff_t>(from), v.begin() + static_cast<std::ptrdiff_t>(to), 0.0);
    }, std::plus<>{});
  };
  const double one = sum(1);
  EXPECT_NEAR(one, 12.09, 0.01);
  for (const size_t t : {2U, 3U, 8U}) EXPECT_TRUE(sum(t) == one); // to the last bit
}

TEST(TeamTest, ReduceKeepsTheOrder) {
  Team team({.threads = 4});
  const std::string s = team.reduce(26, std::string("<"), [](size_t from, size_t to) {
    std::string part;
    for (size_t i = from; i < to; ++i) part += static_cast<char>('a' + i);
    return part;
  }, [](std::string a, const std::string &b) { return a + b; }, 3);
  EXPECT_EQ(s, "<abcdefghijklmnopqrstuvwxyz");
  EXPECT_EQ(team.reduce(0, 7, [](size_t, size_t) { return 1; }, std::plus<>{}), 7);
}

TEST(TeamTest, InvokeDoesAll) {
  Team team({.threads = 3});
  int a = 0, b = 0, c = 0;
  team.invoke([&] { a = 1; }, [&] { b = 2; }, [&] { return c = 3; });
  EXPECT_EQ(a + b + c, 6);
}

TEST(TeamTest, AnExceptionComesOut) {
  Team team({.threads = 4});
  std::atomic<int> done{0};
  EXPECT_THROW(team.for_each(1'000'000, [&](size_t i) {
    if (i == 5) throw std::runtime_error("no");
    ++done;
  }), std::runtime_error);
  EXPECT_LT(done, 1'000'000);
  done = 0;
  team.for_each(100, [&](size_t) { ++done; }); // and it goes on
  EXPECT_EQ(done, 100);
}

TEST(TeamTest, FromInsideAndFromManyThreads) {
  Team team({.threads = 4});
  std::atomic<size_t> n{0};
  team.for_each(20, [&](size_t) { team.for_each(50, [&](size_t) { team.for_each(3, [&](size_t) { ++n; }); }); });
  EXPECT_EQ(n, 3000U);
  n = 0;
  {
    std::vector<Thread> all;
    for (int t = 0; t < 12; ++t) // more than there are places
      all.emplace_back([&] { for (int i = 0; i < 300; ++i) team.for_each(20, [&](size_t) { ++n; }); });
  }
  EXPECT_EQ(n, size_t{12} * 300 * 20);
}

TEST(TeamTest, ACoroutineWaitsAndItsThreadDoesNot) {
  Team team({.threads = 3});
  Dispatcher d(1);
  std::thread t([&] { d.run(); });
  std::promise<int> result;
  std::promise<bool> threw;
  std::atomic<bool> other{false};
  d.spawn_on(0, [](Team &tm, std::promise<int> &r, std::promise<bool> &th, std::atomic<bool> &o) -> Task<void> {
    const auto mine = std::this_thread::get_id();
    const int sum = co_await tm.run([&] {
      for (const auto end = std::chrono::steady_clock::now() + 20s; !o && std::chrono::steady_clock::now() < end;) std::this_thread::yield();
      return tm.reduce(100, 0, [](size_t from, size_t to) { return static_cast<int>(to - from); }, std::plus<>{});
    });
    r.set_value(std::this_thread::get_id() == mine && o ? sum : -1);
    bool got = false;
    try {
      co_await tm.run([&] { tm.for_each(10, [](size_t) { throw std::runtime_error("no"); }); });
    } catch (const std::runtime_error &) {
      got = true;
    }
    th.set_value(got);
  }(team, result, threw, other));
  d.spawn_on(0, [](std::atomic<bool> &o) -> Task<void> { // only if the reactor is free
    o = true;
    co_return;
  }(other));
  EXPECT_EQ(result.get_future().get(), 100);
  EXPECT_TRUE(threw.get_future().get());
  EXPECT_EQ(d.drain(20s), 0U);
  d.stop();
  t.join();
}

TEST(TeamTest, ComesAndGoes) {
  for (int i = 0; i < 200; ++i) {
    Team team({.threads = 4});
    if (i % 2 != 0) team.for_each(8, [](size_t) {});
  }
}
