// Channels and queues with batches: everything arrives once and in order, whatever is mixed.

#include <gtest/gtest.h>
#include <qbuem/core/awaiters.hpp>
#include <qbuem/core/dispatcher.hpp>
#include <qbuem/pipeline/async_channel.hpp>
#include <qbuem/pipeline/spsc_channel.hpp>

#include <atomic>
#include <deque>
#include <future>
#include <memory>
#include <random>
#include <thread>
#include <vector>

using namespace qbuem;
using namespace std::chrono_literals;

namespace {

using Item = std::unique_ptr<uint64_t>; // so that ASan sees one that is lost or there twice

template <typename C>
class Batches : public testing::Test {};
using Kinds = testing::Types<AsyncChannel<Item>, SpscChannel<Item>, SpscQueue<Item>>;
TYPED_TEST_SUITE(Batches, Kinds);

TYPED_TEST(Batches, LikeADeque) {
  for (const size_t capacity : {2UL, 4UL, 64UL}) {
    std::mt19937 rng(static_cast<unsigned>(capacity));
    TypeParam channel(capacity);
    std::deque<uint64_t> model;
    uint64_t next = 0;
    for (int step = 0; step < 20'000; ++step) {
      const size_t n = rng() % (capacity + 3);
      std::vector<Item> items(n);
      switch (rng() % 4) {
      case 0: {
        const bool sent = channel.try_send(std::make_unique<uint64_t>(next));
        ASSERT_EQ(sent, model.size() < capacity);
        if (sent) model.push_back(next++);
        break;
      }
      case 1: {
        for (size_t i = 0; i < n; ++i) items[i] = std::make_unique<uint64_t>(next + i);
        const size_t sent = channel.send_batch(items);
        ASSERT_EQ(sent, std::min(n, capacity - model.size()));
        for (size_t i = 0; i < n; ++i) ASSERT_EQ(items[i] == nullptr, i < sent) << "the others stay where they are";
        for (size_t i = 0; i < sent; ++i) model.push_back(next++);
        break;
      }
      case 2: {
        const auto item = channel.try_recv();
        ASSERT_EQ(item.has_value(), !model.empty());
        if (!item) break;
        ASSERT_EQ(**item, model.front());
        model.pop_front();
        break;
      }
      default: {
        const size_t got = channel.try_recv_batch(items);
        ASSERT_EQ(got, std::min(n, model.size()));
        for (size_t i = 0; i < got; ++i) {
          ASSERT_EQ(*items[i], model.front());
          model.pop_front();
        }
      }
      }
      ASSERT_EQ(channel.size_approx(), model.size());
    }
  } // with items still inside
}

TYPED_TEST(Batches, FromThreadToThread) {
  TypeParam channel(64);
  constexpr uint64_t kItems = 200'000;
  std::jthread sender([&] {
    std::mt19937 rng(1);
    std::vector<Item> items;
    for (uint64_t next = 0; next < kItems;) {
      items.clear();
      const size_t n = std::min<uint64_t>(1 + rng() % 100, kItems - next);
      for (size_t i = 0; i < n; ++i) items.push_back(std::make_unique<uint64_t>(next + i));
      for (size_t sent = 0; sent < n;) {
        const size_t more = channel.send_batch(std::span(items).subspan(sent));
        sent += more;
        if (more == 0) std::this_thread::yield();
      }
      next += n;
    }
  });
  std::mt19937 rng(2);
  std::vector<Item> got(100);
  for (uint64_t next = 0; next < kItems;) {
    const size_t n = channel.try_recv_batch(std::span(got).first(1 + rng() % 100));
    for (size_t i = 0; i < n; ++i) ASSERT_EQ(*got[i], next++);
    if (n == 0) std::this_thread::yield();
  }
  EXPECT_FALSE(channel.try_recv());
}

// Several senders and receivers. Each sender's items arrive in order at each receiver.
TEST(AsyncChannelBatches, SeveralOnBothSides) {
  AsyncChannel<uint64_t> channel(32);
  constexpr uint64_t kEach = 50'000;
  constexpr uint64_t kSenders = 3;
  std::atomic<uint64_t> received{0};
  std::atomic<uint64_t> sum{0};
  {
    std::vector<std::jthread> threads;
    for (uint64_t s = 0; s < kSenders; ++s) {
      threads.emplace_back([&, s] {
        std::mt19937 rng(static_cast<unsigned>(s));
        std::array<uint64_t, 40> items{};
        for (uint64_t next = 0; next < kEach;) {
          const size_t n = std::min<uint64_t>(1 + rng() % items.size(), kEach - next);
          for (size_t i = 0; i < n; ++i) items[i] = s << 32 | (next + i);
          const size_t sent = rng() % 4 == 0 ? static_cast<size_t>(channel.try_send(items[0])) : channel.send_batch(std::span(items).first(n));
          next += sent;
          if (sent == 0) std::this_thread::yield();
        }
      });
      threads.emplace_back([&, s] {
        std::mt19937 rng(static_cast<unsigned>(s) + 9);
        std::array<uint64_t, kSenders> after{};
        std::array<uint64_t, 40> got{};
        while (received < kSenders * kEach) {
          const size_t n = channel.try_recv_batch(got, 1 + rng() % got.size());
          for (size_t i = 0; i < n; ++i) {
            const uint64_t from = got[i] >> 32;
            const uint64_t number = got[i] & UINT32_MAX;
            EXPECT_GE(number, after[from]);
            after[from] = number + 1;
            sum += number;
          }
          received += n;
          if (n == 0) std::this_thread::yield();
        }
      });
    }
  }
  EXPECT_EQ(received, kSenders * kEach);
  EXPECT_EQ(sum, kSenders * (kEach * (kEach - 1) / 2));
}

// Coroutines that wait are woken by batches: one for each item, and for each place.
template <typename C>
Task<void> batches_one_way(C &channel, std::promise<uint64_t> &sum, uint64_t items) {
  uint64_t total = 0;
  for (uint64_t i = 0; i < items; ++i) {
    const std::optional<uint64_t> item = co_await channel.recv();
    total += item.value_or(1U << 30);
  }
  sum.set_value(total);
}
template <typename C>
void wakes_who_waits() {
  constexpr uint64_t kItems = 30'000;
  C channel(16);
  Dispatcher d(1);
  std::promise<uint64_t> sum;
  d.spawn(batches_one_way(channel, sum, kItems));
  std::jthread loop([&] { d.run(); });
  std::array<uint64_t, 24> items{};
  std::mt19937 rng(4);
  for (uint64_t next = 0; next < kItems;) {
    const size_t n = std::min<uint64_t>(1 + rng() % items.size(), kItems - next);
    for (size_t i = 0; i < n; ++i) items[i] = next + i;
    next += channel.send_batch(std::span(items).first(n));
    if (rng() % 64 == 0) std::this_thread::sleep_for(20us); // so that it falls asleep
  }
  auto f = sum.get_future();
  EXPECT_EQ(f.wait_for(20s), std::future_status::ready);
  if (f.valid()) {
    EXPECT_EQ(f.get(), kItems * (kItems - 1) / 2);
  }
  d.stop();
}
TEST(AsyncChannelBatches, WakeWhoWaits) { wakes_who_waits<AsyncChannel<uint64_t>>(); }
TEST(SpscChannelBatches, WakeWhoWaits) { wakes_who_waits<SpscChannel<uint64_t>>(); }

TEST(AsyncChannelBatches, ManyWaitingSendersAndReceivers) {
  AsyncChannel<int> channel(4);
  Dispatcher d(1);
  std::atomic<int> done{0};
  std::array<int, 4> four{1, 2, 3, 4};
  ASSERT_EQ(channel.send_batch(four), 4U);
  for (int i = 0; i < 4; ++i)
    d.spawn([](AsyncChannel<int> &c, std::atomic<int> &n) -> Task<void> { // these find it full
      EXPECT_TRUE((co_await c.send(5)).has_value());
      ++n;
    }(channel, done));
  std::jthread loop([&] { d.run(); });
  std::this_thread::sleep_for(20ms);
  EXPECT_EQ(done, 0);
  std::array<int, 4> got{};
  EXPECT_EQ(channel.try_recv_batch(got), 4U);
  for (int i = 0; i < 2000 && done < 4; ++i) std::this_thread::sleep_for(1ms);
  EXPECT_EQ(done, 4) << "four places, so all four go on";
  d.stop();
}

} // namespace
