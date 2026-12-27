// CPUs and NUMA nodes, performance counters, ticker, Slab, FreeList, UniqueFunction.

#include "test.hpp"

#include <qbuem/core/free_list.hpp>
#include <qbuem/core/striped.hpp>
#include <qbuem/core/micro_ticker.hpp>
#include <qbuem/core/numa.hpp>
#include <qbuem/core/perf_counters.hpp>
#include <qbuem/core/recycler.hpp>
#include <qbuem/core/ring_queue.hpp>
#include <qbuem/core/slab.hpp>
#include <qbuem/core/tick_loop.hpp>
#include <qbuem/core/unique_function.hpp>

#include <algorithm>
#include <atomic>
#include <deque>
#include <map>
#include <memory>
#include <random>
#include <thread>
#include <vector>

using namespace qbuem;
using namespace std::chrono_literals;

namespace {

// Against a deque: the same steps, the same contents.
TEST(RingQueue, LikeADeque) {
  std::mt19937 rng(11);
  detail::RingQueue<std::unique_ptr<int>> ring;
  std::deque<int> model;
  int next = 0;
  for (int step = 0; step < 60'000; ++step) {
    const bool grows = step / 5'000 % 2 == 0; // to some hundreds, and back to nothing
    const auto what = rng() % 100;
    if (what < (grows ? 60U : 35U)) {
      ring.push_back(std::make_unique<int>(next));
      model.push_back(next++);
    } else if (what < 90 && !model.empty()) {
      EXPECT_EQ(*ring.front(), model.front());
      ring.pop_front();
      model.pop_front();
    } else if (what < 97 && !model.empty()) {
      EXPECT_EQ(*ring.back(), model.back());
      ring.pop_back();
      model.pop_back();
    } else if (what == 98) {
      const int unwanted = static_cast<int>(rng() % 5);
      ring.erase_if([&](const auto &p) { return *p % 5 == unwanted; });
      std::erase_if(model, [&](int v) { return v % 5 == unwanted; });
    } else if (what == 99) {
      detail::RingQueue<std::unique_ptr<int>> other(std::move(ring));
      ring.push_back(nullptr); // what was moved from can be used
      ring = std::move(other);
    }
    ASSERT_EQ(ring.size(), model.size());
    ASSERT_EQ(ring.empty(), model.empty());
    if (step % 64 == 0)
      for (size_t i = 0; i < model.size(); ++i) ASSERT_EQ(*ring[i], model[i]);
  }
  ring.clear();
  EXPECT_TRUE(ring.empty());
}

// Blocks of every size are taken, filled and given back in any order: no two overlap.
TEST(Recycler, KeepsBlocksApart) {
  auto recycler = std::make_unique<detail::Recycler>();
  struct Piece {
    unsigned char *at;
    size_t size;
    unsigned char mark;
  };
  std::vector<Piece> pieces;
  std::mt19937 rng(3);
  const auto give_back = [&](size_t i) {
    const Piece p = pieces[i];
    ASSERT_TRUE(std::all_of(p.at, p.at + p.size, [&](unsigned char c) { return c == p.mark; }));
    if (!recycler->keep(p.at, p.size)) ::operator delete(p.at);
    pieces[i] = pieces.back();
    pieces.pop_back();
  };
  for (int step = 0; step < 50'000; ++step) {
    if (pieces.size() < 300 && rng() % 2 == 0) {
      const size_t n = 1 + rng() % 2'200; // also larger than it keeps
      const Piece p{static_cast<unsigned char *>(recycler->take(n)), n, static_cast<unsigned char>(rng())};
      ASSERT_EQ(reinterpret_cast<uintptr_t>(p.at) % __STDCPP_DEFAULT_NEW_ALIGNMENT__, 0U);
      std::fill_n(p.at, n, p.mark);
      pieces.push_back(p);
    } else if (!pieces.empty()) {
      give_back(rng() % pieces.size());
    }
    ASSERT_LE(recycler->bytes(), detail::Recycler::kKeptBytes);
  }
  while (!pieces.empty()) give_back(pieces.size() - 1);
  EXPECT_GT(recycler->bytes(), 0U);
  recycler->end();
  EXPECT_EQ(recycler->bytes(), 0U);
  void *late = recycler->take(100);
  EXPECT_FALSE(recycler->keep(late, 100)) << "the thread has ended";
  ::operator delete(late);
}

TEST(Recycler, FromThreadToThread) {
  std::vector<std::shared_ptr<int>> made(1'000);
  for (int round = 0; round < 20; ++round) {
    std::jthread([&] {
      for (auto &p : made) p = std::allocate_shared<int>(detail::RecyclingAllocator<int>(), round);
    }).join();
    std::jthread([&] {
      for (auto &p : made) {
        EXPECT_EQ(*p, round);
        p.reset();
      }
    }).join();
  }
}

TEST(RingQueue, MemoryStaysUnlessThereIsMuch) {
  detail::RingQueue<uint64_t> ring;
  ring.push_back(0);
  const size_t small = ring.capacity();
  for (uint64_t i = 1; i < 1'000; ++i) {
    ring.push_back(i);
    ring.pop_front();
  }
  EXPECT_EQ(ring.capacity(), small);
  for (uint64_t i = 0; i < 20'000; ++i) ring.push_back(i);
  while (!ring.empty()) ring.pop_front();
  EXPECT_LE(ring.capacity(), small) << "160 KB are not kept for a queue with nothing in it";
  EXPECT_GT(ring.capacity(), 0U) << "whoever has reserved memory for one can rely on it";
}

TEST(Cpus, Lists) {
  using V = std::vector<int>;
  EXPECT_EQ(detail::parse_cpu_list("0"), V{0});
  EXPECT_EQ(detail::parse_cpu_list("0-3,8,10-11\n"), (V{0, 1, 2, 3, 8, 10, 11}));
  EXPECT_EQ(detail::parse_cpu_list(""), V{});
  EXPECT_EQ(detail::parse_cpu_list(",,x,-1,3-1,5-,99999999999,0-99999999,7"), V{7});
}

TEST(Cpus, Pinning) {
  EXPECT_GE(numa_node_count(), 1);
  const auto map = cpu_to_numa_map();
  EXPECT_GE(map.size(), std::thread::hardware_concurrency());
  for (const int node : map) EXPECT_LT(node, numa_node_count());
  EXPECT_FALSE(pin_thread_to_cpu(-1));
  EXPECT_FALSE(pin_thread_to_cpu(1 << 20));
  const auto cpus = allowed_cpus();
#ifdef __linux__
  ASSERT_FALSE(cpus.empty());
  std::jthread([&] {
    EXPECT_TRUE(pin_thread_to_cpu(cpus.back()));
    EXPECT_EQ(allowed_cpus(), std::vector<int>{cpus.back()});
  }).join();
#else
  EXPECT_TRUE(cpus.empty());
  EXPECT_EQ(pin_thread_to_cpu(0).error(), std::errc::not_supported);
#endif

  const size_t workers = cpus.size() + 1; // one more than there are
  Dispatcher d(workers);
  EXPECT_FALSE(pin_reactor_to_cpu(d, workers, 0));
  EXPECT_FALSE(pin_reactor_to_cpu(d, 0, 1 << 20));
  EXPECT_EQ(auto_numa_bind(d), cpus.size());
  std::vector<std::vector<int>> seen(workers);
  std::atomic<size_t> done{0};
  for (size_t i = 0; i < workers; ++i)
    d.post_to(i, [&, i] {
      seen[i] = allowed_cpus();
      ++done;
    });
  std::jthread t([&] { d.run(); });
  while (done < workers) std::this_thread::sleep_for(1ms);
  d.stop();
  t.join();
  std::vector<int> used;
  for (size_t i = 0; i < cpus.size(); ++i) {
    ASSERT_EQ(seen[i].size(), 1U);
    used.push_back(seen[i][0]);
  }
  std::ranges::sort(used);
  EXPECT_EQ(used, cpus) << "each a CPU of its own";
  EXPECT_EQ(seen.back(), cpus) << "not pinned";
}

TEST(PerfCounters, Count) {
  PerfCounters p;
  uint64_t first = 0;
  for (int round = 1; round <= 2; ++round) {
    p.start();
    std::atomic<uint64_t> sum{0};
    for (int i = 0; i < 3'000'000 * round; ++i) sum.fetch_add(1, std::memory_order_relaxed);
    const auto s = p.stop();
    if (p.available()) {
      EXPECT_GT(s.instructions, 6'000'000U * static_cast<unsigned>(round));
      EXPECT_GT(s.ipc(), 0.01);
      EXPECT_LT(s.ipc(), 20);
    } else {
      EXPECT_EQ(s.ipc(), s.cycles == 0 ? 0 : s.ipc());
    }
    if (round == 1) first = s.cpu_time_ns;
    else if (first != 0) EXPECT_GT(s.cpu_time_ns, 100'000U);
  }
  RecordProperty("cpu_time_ns", static_cast<int>(first));
  RecordProperty("hardware", p.available() ? "yes" : "no");
}

TEST(Ticks, StopBeforeRun) {
  MicroTicker t(1h);
  t.stop();
  EXPECT_FALSE(t.running());
  t.run([](uint64_t) { ADD_FAILURE(); });
  TickLoop l({.interval = 1h});
  l.stop();
  l.run_pinned([](TickInfo) { ADD_FAILURE(); });
  // It counts once.
  MicroTicker again(1ms);
  again.stop();
  again.run([](uint64_t) { ADD_FAILURE(); });
  uint64_t last = 0;
  again.run([&](uint64_t i) {
    last = i;
    EXPECT_TRUE(again.running());
    if (i == 3) again.stop();
  });
  EXPECT_EQ(last, 3U);
}

TEST(Ticks, StopWhileWaiting) {
  MicroTicker t(1h);
  TickLoop l({.interval = 1h});
  std::jthread a([&] { t.run([](uint64_t) { ADD_FAILURE(); }); });
  std::jthread b([&] { l.run_pinned([](TickInfo) { ADD_FAILURE(); }); });
  std::this_thread::sleep_for(20ms);
  const auto begin = std::chrono::steady_clock::now();
  t.stop();
  l.stop();
  a.join();
  b.join();
  EXPECT_LT(std::chrono::steady_clock::now() - begin, 5s);
}

TEST(Ticks, NeverEarlyAndMissedOnesAreLeftOut) {
  MicroTicker t(2ms);
  const auto begin = std::chrono::steady_clock::now();
  t.run([&](uint64_t i) {
    EXPECT_GE(std::chrono::steady_clock::now() - begin, 2ms * static_cast<int64_t>(i + 1));
    if (i == 5) std::this_thread::sleep_for(20ms);
    if (i == 10) t.stop();
  });
  EXPECT_GE(std::chrono::steady_clock::now() - begin, 6 * 2ms + 20ms + 5 * 2ms) << "it does not hurry afterwards";
}

TEST(Ticks, PercentilesAreNotAboveTheLargest) {
  TickLoop l({.interval = 10ms});
  const auto t0 = TickLoop::Clock::now();
  l.advance(t0, [](TickInfo) {});
  l.advance(t0 + 10ms + 1234ns, [](TickInfo) {});
  EXPECT_EQ(l.stats().max_lateness_ns, 1234U);
  EXPECT_EQ(l.stats().jitter_p999_ns, 1234U);
}

TEST(Slab, AgainstAMap) {
  std::mt19937 rng(4);
  detail::Slab<std::shared_ptr<int>, 8> slab;
  std::map<uint32_t, int> model;
  std::map<uint32_t, uint32_t> generations;
  for (int i = 0; i < 50'000; ++i) {
    if (rng() % 100 < (i / 5000 % 2 == 0 ? 60U : 40U)) {
      const uint32_t at = slab.allocate(400);
      if (at == slab.kNone) {
        EXPECT_EQ(model.size(), 400U);
        continue;
      }
      EXPECT_FALSE(model.contains(at));
      EXPECT_EQ(slab[at], nullptr) << "a new object";
      if (generations.contains(at)) { EXPECT_GT(slab.generation(at), generations[at]); }
      generations[at] = slab.generation(at);
      slab[at] = std::make_shared<int>(i);
      model[at] = i;
    } else if (!model.empty()) {
      const auto it = std::next(model.begin(), static_cast<long>(rng() % model.size()));
      EXPECT_EQ(*slab[it->first], it->second);
      const std::weak_ptr<int> gone = slab[it->first];
      slab.free(it->first);
      EXPECT_TRUE(gone.expired());
      EXPECT_FALSE(slab.used(it->first));
      model.erase(it);
    }
    ASSERT_EQ(slab.size(), model.size());
  }
  EXPECT_FALSE(slab.used(1'000'000));
}

TEST(FreeList, EverySlotHasOneOwner) {
  constexpr uint32_t kSlots = 16;
  detail::FreeList<> list;
  std::vector<std::atomic<uint32_t>> next(kSlots);
  std::vector<std::atomic<int>> owners(kSlots);
  const auto next_of = [&](uint32_t i) -> std::atomic<uint32_t> & { return next[i]; };
  EXPECT_EQ(list.pop(next_of), list.kNone);
  for (uint32_t i = 0; i < kSlots; ++i) list.push(i, next_of);
  {
    std::vector<std::jthread> threads;
    for (int t = 0; t < 4; ++t)
      threads.emplace_back([&] {
        for (int i = 0; i < 50'000; ++i) {
          const uint32_t a = list.pop(next_of);
          const uint32_t b = list.pop(next_of);
          for (const uint32_t s : {a, b})
            if (s != list.kNone) EXPECT_EQ(owners[s].fetch_add(1), 0);
          for (const uint32_t s : {a, b})
            if (s != list.kNone) {
              owners[s].fetch_sub(1);
              list.push(s, next_of);
            }
        }
      });
  }
  std::vector<bool> seen(kSlots);
  for (uint32_t i = 0; i < kSlots; ++i) {
    const uint32_t s = list.pop(next_of);
    ASSERT_NE(s, list.kNone);
    EXPECT_FALSE(seen[s]);
    seen[s] = true;
  }
  EXPECT_EQ(list.pop(next_of), list.kNone);
}

TEST(FreeList, IsNeverEmptyWhileSomethingIsFree) {
  // As many slots as threads, and each holds one at a time: there is one for everybody, wherever it was returned.
  constexpr uint32_t kThreads = 6;
  detail::FreeList<true> list;
  std::vector<std::atomic<uint32_t>> next(kThreads);
  const auto next_of = [&](uint32_t i) -> std::atomic<uint32_t> & { return next[i]; };
  list.fill(kThreads, next_of);
  EXPECT_EQ(list.size(), kThreads);
  std::atomic<int> failed{0};
  std::atomic<uint32_t> given{detail::FreeList<>::kNone}; // some are returned by another thread
  {
    std::vector<std::jthread> threads;
    for (uint32_t t = 0; t < kThreads; ++t)
      threads.emplace_back([&, t] {
        for (uint32_t i = 0; i < 100'000; ++i) {
          uint32_t s = list.pop(next_of);
          if (s == list.kNone) {
            ++failed;
            continue;
          }
          if ((i + t) % 3 == 0) s = given.exchange(s);
          if (s != list.kNone) list.push(s, next_of);
          if ((i + t) % 3 == 0 && (s = given.exchange(list.kNone)) != list.kNone) list.push(s, next_of);
        }
      });
  }
  EXPECT_EQ(list.size(), kThreads);
  EXPECT_EQ(failed, 0);
}

TEST(Striped, CountersAddUp) {
  detail::StripedCounters<3> c;
  const detail::StripedCounterView<3> second(c, 1);
  {
    std::vector<std::jthread> threads;
    for (int t = 0; t < 12; ++t) // more than there are stripes
      threads.emplace_back([&] {
        for (int i = 0; i < 20'000; ++i) {
          const auto mine = c.own();
          mine.add(0);
          mine.add(1, 3);
        }
      });
  }
  EXPECT_EQ(c.sum(0), 240'000U);
  EXPECT_EQ(second.load(), 720'000U);
  EXPECT_EQ(c.sum(2), 0U);
  c.reset();
  EXPECT_EQ(second, 0U);
}

TEST(Striped, WritersAreAlone) {
  detail::StripedMutex m;
  std::array<int, 4> all{}; // always the same number, for readers
  std::vector<std::jthread> threads;
  for (int t = 0; t < 10; ++t)
    threads.emplace_back([&, t] {
      for (int i = 0; i < 5000; ++i) {
        if (t < 2) {
          const std::lock_guard lock(m);
          for (int &x : all) ++x;
        } else {
          const std::lock_guard lock(m.for_reading());
          for (const int x : all) ASSERT_EQ(x, all[0]);
        }
      }
    });
  threads.clear();
  EXPECT_EQ(all[3], 10'000);
}

TEST(FreeList, AThreadGetsWhatItReturned) {
  detail::FreeList<> list;
  std::vector<std::atomic<uint32_t>> next(100);
  const auto next_of = [&](uint32_t i) -> std::atomic<uint32_t> & { return next[i]; };
  list.fill(100, next_of);
  const uint32_t a = list.pop(next_of);
  const uint32_t b = list.pop(next_of);
  list.push(a, next_of);
  list.push(b, next_of);
  EXPECT_EQ(list.pop(next_of), b);
  EXPECT_EQ(list.pop(next_of), a);
  for (int i = 0; i < 98; ++i) EXPECT_NE(list.pop(next_of), list.kNone); // from all of the stacks
  EXPECT_EQ(list.pop(next_of), list.kNone);
}

TEST(UniqueFunction, OwnsWhatItCalls) {
  const auto counter = std::make_shared<int>(0);
  using F = UniqueFunction<int(int)>;
  {
    F small = [counter](int x) { return ++*counter + x; };
    F large = [counter, big = std::array<int, 100>{1, 2, 3}](int x) mutable { return big[1] += x; };
    F only = [p = std::make_unique<int>(9)](int x) { return *p + x; };
    EXPECT_EQ(counter.use_count(), 3);
    EXPECT_EQ(small(10), 11);
    EXPECT_EQ(large(5), 7);
    F moved = std::move(large);
    EXPECT_FALSE(large); // NOLINT(bugprone-use-after-move)
    EXPECT_EQ(moved(5), 12) << "with its state";
    moved = std::move(only);
    EXPECT_EQ(counter.use_count(), 2);
    EXPECT_EQ(moved(1), 10);
    F &self = moved;
    moved = std::move(self);
    EXPECT_EQ(moved(1), 10);
    small.reset();
    EXPECT_EQ(counter.use_count(), 1);
    EXPECT_FALSE(small);
  }
  EXPECT_FALSE(F(nullptr));
  EXPECT_FALSE(F(std::function<int(int)>{}));
  EXPECT_FALSE(F(static_cast<int (*)(int)>(nullptr)));
  UniqueFunction<void(std::unique_ptr<int>)> takes = [](const std::unique_ptr<int> &p) { EXPECT_EQ(*p, 3); };
  takes(std::make_unique<int>(3));
}

} // namespace
