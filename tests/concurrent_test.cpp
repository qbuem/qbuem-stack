// What several threads use at once: channels, pools, the hash map. Meant to be run under
// ThreadSanitizer and AddressSanitizer as well.

#include <gtest/gtest.h>

#include <qbuem/buf/concurrent_hash_map.hpp>
#include <qbuem/buf/generation_pool.hpp>
#include <qbuem/core/arena.hpp>
#include <qbuem/core/dispatcher.hpp>
#include <qbuem/core/huge_pages.hpp>
#include <qbuem/io/buffer_pool.hpp>
#include <qbuem/pipeline/async_channel.hpp>
#include <qbuem/pipeline/priority_channel.hpp>
#include <qbuem/pipeline/spsc_channel.hpp>

#include <atomic>
#include <chrono>
#include <cstring>
#include <memory>
#include <random>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

using namespace qbuem;
using namespace std::chrono_literals;

namespace {

#if defined(__SANITIZE_THREAD__) || defined(__SANITIZE_ADDRESS__)
constexpr int kScale = 1;
#elif defined(__has_feature)
#if __has_feature(thread_sanitizer) || __has_feature(address_sanitizer)
constexpr int kScale = 1;
#else
constexpr int kScale = 5;
#endif
#else
constexpr int kScale = 5;
#endif

/// Running reactors.
struct Threads {
  explicit Threads(size_t n) : dispatcher(n), thread([this] { dispatcher.run(); }) {}
  ~Threads() {
    dispatcher.stop();
    thread.join();
  }
  Dispatcher dispatcher;
  std::thread thread;
};

template <typename F>
bool eventually(F &&f, std::chrono::seconds limit = 60s) {
  const auto end = std::chrono::steady_clock::now() + limit;
  while (!f()) {
    if (std::chrono::steady_clock::now() > end) return false;
    std::this_thread::sleep_for(200us);
  }
  return true;
}

template <typename Channel>
Task<void> send_all(Channel &c, uint64_t from, uint64_t n, std::atomic<int> &done, std::atomic<int> &errors) {
  for (uint64_t i = 0; i < n; ++i)
    if (!co_await c.send(std::make_unique<uint64_t>(from + i))) errors.fetch_add(1);
  done.fetch_add(1);
}

template <typename Channel>
Task<void> receive_all(Channel &c, std::atomic<uint64_t> &sum, std::atomic<uint64_t> &count, std::atomic<int> &done) {
  while (auto item = co_await c.recv()) {
    sum.fetch_add(**item, std::memory_order_relaxed);
    count.fetch_add(1, std::memory_order_relaxed);
  }
  done.fetch_add(1);
}

template <typename Channel>
void every_item_arrives_once(size_t capacity, int senders, int receivers, uint64_t each) {
  Channel channel(capacity);
  std::atomic<int> sent{0};
  std::atomic<int> received{0};
  std::atomic<int> errors{0};
  std::atomic<uint64_t> sum{0};
  std::atomic<uint64_t> count{0};
  {
    Threads t(4);
    for (int i = 0; i < receivers; ++i)
      t.dispatcher.spawn_on(static_cast<size_t>(i) % 4, receive_all(channel, sum, count, received));
    for (int i = 0; i < senders; ++i)
      t.dispatcher.spawn_on(static_cast<size_t>(i + 1) % 4,
                            send_all(channel, static_cast<uint64_t>(i) * each, each, sent, errors));
    ASSERT_TRUE(eventually([&] { return sent == senders; })) << "senders are stuck, received " << count;
    channel.close();
    ASSERT_TRUE(eventually([&] { return received == receivers; })) << "receivers are stuck, received " << count;
  }
  const uint64_t n = static_cast<uint64_t>(senders) * each;
  EXPECT_EQ(errors, 0);
  EXPECT_EQ(count, n);
  EXPECT_EQ(sum, n * (n - 1) / 2);
}

using Item = std::unique_ptr<uint64_t>;

} // namespace

// The smallest capacity makes both sides wait nearly every time.
TEST(Channels, AsyncTinyManyToMany) { every_item_arrives_once<AsyncChannel<Item>>(2, 8, 8, 4000 * kScale); }
TEST(Channels, AsyncLargeManyToMany) { every_item_arrives_once<AsyncChannel<Item>>(256, 8, 3, 8000 * kScale); }
TEST(Channels, AsyncOneToOne) { every_item_arrives_once<AsyncChannel<Item>>(2, 1, 1, 30000 * kScale); }
TEST(Channels, PriorityManyToMany) { every_item_arrives_once<PriorityChannel<Item>>(2, 6, 6, 4000 * kScale); }
TEST(Channels, SpscTiny) { every_item_arrives_once<SpscChannel<Item>>(2, 1, 1, 30000 * kScale); }
TEST(Channels, SpscLarge) { every_item_arrives_once<SpscChannel<Item>>(1024, 1, 1, 60000 * kScale); }

TEST(Channels, SenderAndReceiverOfOneThreadTakeTurns) {
  every_item_arrives_once<SpscChannel<Item>>(2, 1, 1, 1000);
  AsyncChannel<int> c(2);
  std::atomic<int> got{0};
  Threads t(1);
  t.dispatcher.spawn([](AsyncChannel<int> &ch) -> Task<void> {
    for (int i = 0; i < 10000; ++i) (void)co_await ch.send(i);
    ch.close();
  }(c));
  t.dispatcher.spawn([](AsyncChannel<int> &ch, std::atomic<int> &n) -> Task<void> {
    int expected = 0;
    while (auto i = co_await ch.recv()) {
      if (*i != expected++) co_return;
      n.fetch_add(1);
    }
  }(c, got));
  EXPECT_TRUE(eventually([&] { return got == 10000; })) << got;
}

template <typename Channel>
class Closing : public testing::Test {};
using ChannelTypes = testing::Types<AsyncChannel<Item>, PriorityChannel<Item>>;
TYPED_TEST_SUITE(Closing, ChannelTypes);

// Whatever send() reported as sent has to come out, wherever the close falls.
TYPED_TEST(Closing, LosesNothing) {
  Threads t(4);
  for (int round = 0; round < 100 * kScale; ++round) {
    TypeParam c(4);
    std::atomic<uint64_t> accepted{0};
    std::atomic<uint64_t> count{0};
    std::atomic<uint64_t> sum{0};
    std::atomic<int> done{0};
    for (size_t i = 0; i < 3; ++i)
      t.dispatcher.spawn_on(i, [](TypeParam &ch, std::atomic<uint64_t> &ok, std::atomic<int> &d) -> Task<void> {
        for (;;) {
          if (!co_await ch.send(std::make_unique<uint64_t>(1))) break;
          ok.fetch_add(1);
        }
        d.fetch_add(1);
      }(c, accepted, done));
    for (size_t i = 0; i < 2; ++i) t.dispatcher.spawn_on(3 - i, receive_all(c, sum, count, done));
    std::this_thread::sleep_for(std::chrono::microseconds(round % 7 * 50));
    c.close();
    ASSERT_TRUE(eventually([&] { return done == 5; })) << "round " << round;
    ASSERT_EQ(accepted, count) << "round " << round;
  }
}

TEST(Channels, WhatIsLeftIsDestroyed) {
  auto counted = std::make_shared<int>(0);
  {
    AsyncChannel<std::shared_ptr<int>> a(8);
    SpscChannel<std::shared_ptr<int>> b(8);
    PriorityChannel<std::shared_ptr<int>> c(8);
    for (int i = 0; i < 5; ++i) {
      EXPECT_TRUE(a.try_send(counted));
      EXPECT_TRUE(b.try_send(counted));
      EXPECT_TRUE(c.try_send(counted, Priority::Low));
    }
    (void)a.try_recv(); // and none is kept in its slot after it was received
    EXPECT_EQ(counted.use_count(), 15);
  }
  EXPECT_EQ(counted.use_count(), 1);
}

TEST(Channels, PriorityWakesForEveryLevel) {
  PriorityChannel<int> c(4);
  std::atomic<int> got{0};
  Threads t(1);
  t.dispatcher.spawn([](PriorityChannel<int> &ch, std::atomic<int> &n) -> Task<void> {
    while (auto i = co_await ch.recv()) n.store(*i);
  }(c, got));
  std::this_thread::sleep_for(10ms); // it waits by now
  EXPECT_TRUE(c.try_send(7, Priority::Low));
  EXPECT_TRUE(eventually([&] { return got == 7; }, 5s));
  EXPECT_TRUE(c.try_send(8, Priority::Normal));
  EXPECT_TRUE(eventually([&] { return got == 8; }, 5s));
  c.close(); // or it would wait for ever
  EXPECT_TRUE(eventually([&] { return t.dispatcher.in_flight() == 0; }, 5s));
}

TEST(Pools, NoBufferIsGivenOutTwice) {
  auto pool = std::make_unique<BufferPool<64, 4>>();
  std::atomic<int> twice{0};
  std::array<std::atomic<int>, 4> users{};
  std::vector<std::thread> threads;
  for (int t = 0; t < 6; ++t)
    threads.emplace_back([&] {
      for (int i = 0; i < 100000 * kScale; ++i) {
        auto *b = pool->acquire();
        if (b == nullptr) continue;
        b->data[0] = std::byte(i); // seen by ThreadSanitizer if shared
        auto &u = users[static_cast<size_t>((reinterpret_cast<uintptr_t>(b) / sizeof(*b)) % 4)];
        if (u.fetch_add(1) != 0) twice.fetch_add(1);
        u.fetch_sub(1);
        b->release();
      }
    });
  for (auto &t : threads) t.join();
  EXPECT_EQ(twice, 0);
  EXPECT_EQ(pool->available(), 4u);
}

TEST(Pools, GenerationsUnderContention) {
  struct Object {
    std::atomic<int> *alive;
    explicit Object(std::atomic<int> &a) : alive(&a) { alive->fetch_add(1); }
    Object(const Object &) = delete;
    Object &operator=(const Object &) = delete;
    ~Object() { alive->fetch_sub(1); }
  };
  std::atomic<int> alive{0};
  std::atomic<int> wrong{0};
  {
    GenerationPool<Object> pool(8);
    std::vector<std::thread> threads;
    for (int t = 0; t < 4; ++t)
      threads.emplace_back([&] {
        for (int i = 0; i < 50000 * kScale; ++i) {
          auto o = pool.emplace(alive);
          if (!o) continue;
          if (pool.resolve(o->handle) != o->ptr) wrong.fetch_add(1);
          pool.release(o->handle);
          pool.release(o->handle); // must not free it for whoever has the slot by now
          if (pool.resolve(o->handle) != nullptr) wrong.fetch_add(1);
        }
      });
    for (auto &t : threads) t.join();
    EXPECT_EQ(alive, 0);
    ASSERT_TRUE(pool.emplace(alive));
    EXPECT_EQ(alive, 1);
  }
  EXPECT_EQ(alive, 0) << "the pool destroys what is left";
  EXPECT_EQ(wrong, 0);
}

TEST(Pools, GenerationPoolSurvivesAThrowingConstructor) {
  struct Throws {
    explicit Throws(bool now) {
      if (now) throw std::runtime_error("no");
    }
  };
  GenerationPool<Throws> pool(1);
  EXPECT_THROW((void)pool.emplace(true), std::runtime_error);
  EXPECT_TRUE(pool.emplace(false).has_value());
}

TEST(Pools, HugeBuffersOfAnySize) {
  auto check = []<size_t N, size_t C>(std::type_identity<HugeBufferPool<N, C>>) {
    HugeBufferPool<N, C> pool;
    std::vector<std::span<std::byte>> all;
    for (size_t i = 0; i < C; ++i) all.push_back(pool.acquire());
    EXPECT_TRUE(pool.acquire().empty());
    for (auto b : all) {
      ASSERT_EQ(b.size(), N);
      b.front() = b.back() = std::byte{1};
      pool.release(b);
    }
    EXPECT_EQ(pool.available(), C);
  };
  check(std::type_identity<HugeBufferPool<4096, 3>>{});
  check(std::type_identity<HugeBufferPool<(size_t{2} << 20), 2>>{});
  check(std::type_identity<HugeBufferPool<5'000'000, 2>>{});
}

TEST(HashMap, BehavesLikeUnorderedMap) {
  ConcurrentHashMap<std::string, std::string> map;
  std::unordered_map<std::string, std::string> model;
  std::mt19937 rng(7);
  for (int i = 0; i < 60000 * kScale; ++i) {
    const std::string key = "key " + std::to_string(rng() % 3000);
    switch (rng() % 5) {
    case 0:
    case 1: {
      const std::string value = std::to_string(i) + " a value that needs the heap";
      ASSERT_EQ(map.put(key, value), !model.contains(key));
      model[key] = value;
      break;
    }
    case 2: ASSERT_EQ(map.remove(key), model.erase(key) == 1); break;
    case 3: ASSERT_EQ(map.try_put(key, "x"), model.try_emplace(key, "x").second); break;
    default: {
      const auto got = map.get(key);
      const auto it = model.find(key);
      ASSERT_EQ(got.has_value(), it != model.end());
      if (got) ASSERT_EQ(*got, it->second);
    }
    }
  }
  EXPECT_EQ(map.size(), model.size());
}

TEST(HashMap, OneWinnerPerKey) {
  ConcurrentHashMap<uint64_t, int> map(16);
  std::atomic<int> put{0};
  std::atomic<int> removed{0};
  std::vector<std::thread> threads;
  for (int t = 0; t < 4; ++t)
    threads.emplace_back([&, t] {
      std::mt19937 rng(static_cast<unsigned>(t));
      for (int i = 0; i < 50000 * kScale; ++i) {
        const uint64_t key = rng() % 64;
        if (rng() % 2 == 0) put += map.try_put(key, t) ? 1 : 0;
        else removed += map.remove(key) ? 1 : 0;
      }
    });
  for (auto &t : threads) t.join();
  EXPECT_EQ(static_cast<size_t>(put - removed), map.size());
  for (uint64_t k = 0; k < 64; ++k) (void)map.remove(k);
  EXPECT_EQ(map.size(), 0u);
}

TEST(HashMap, UpdateIsAtomic) {
  ConcurrentHashMap<int, int> map;
  EXPECT_FALSE(map.update(1, [](int &) {}));
  EXPECT_TRUE(map.put(1, 0));
  std::vector<std::thread> threads;
  for (int t = 0; t < 4; ++t)
    threads.emplace_back([&] {
      for (int i = 0; i < 20000; ++i) map.update(1, [](int &v) { ++v; });
    });
  for (auto &t : threads) t.join();
  EXPECT_EQ(map.get(1), 80000);
}

TEST(Memory, ArenaKeepsAlignmentAndBounds) {
  std::mt19937 rng(3);
  Arena arena(64);
  for (int round = 0; round < 50; ++round) {
    for (int i = 0; i < 100; ++i) {
      const size_t size = rng() % 300;
      const size_t alignment = size_t{1} << (rng() % 13);
      void *p = arena.allocate(size, alignment);
      ASSERT_EQ(reinterpret_cast<uintptr_t>(p) % alignment, 0u);
      std::memset(p, 0x5a, size); // checked by AddressSanitizer
    }
    arena.reset();
  }
  EXPECT_THROW((void)arena.allocate(SIZE_MAX - 8), std::bad_alloc);
}

TEST(Memory, MovedFromCanBeUsed) {
  Arena a(128);
  auto *p = static_cast<int *>(a.allocate(sizeof(int)));
  *p = 5;
  Arena b(std::move(a));
  EXPECT_EQ(*p, 5);
  EXPECT_NE(a.allocate(16), nullptr); // NOLINT(bugprone-use-after-move)

  FixedPoolResource<32> pool(2);
  void *slot = pool.allocate();
  FixedPoolResource<32> other(std::move(pool));
  EXPECT_EQ(pool.allocate(), nullptr); // NOLINT(bugprone-use-after-move)
  EXPECT_EQ(other.used(), 1u);
  other.deallocate(slot);
  EXPECT_EQ(other.available(), 2u);
  FixedPoolResource<32> none(0);
  EXPECT_EQ(none.allocate(), nullptr);
}
