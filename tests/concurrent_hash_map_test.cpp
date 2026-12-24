/**
 * @file concurrent_hash_map_test.cpp
 * @brief ConcurrentHashMap: against a plain map, and with readers and writers at the same time.
 */

#include <qbuem/buf/concurrent_hash_map.hpp>

#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <random>
#include <stdexcept>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

using namespace qbuem;

namespace {

/// Every part follows from the first: a mixture of two of them is noticed.
struct Wide {
  std::array<uint64_t, 8> v{};
  Wide() = default;
  explicit Wide(uint64_t n) {
    for (size_t i = 0; i < v.size(); ++i) v[i] = n * (i + 1);
  }
  [[nodiscard]] bool good() const { return *this == Wide(v[0]); }
  bool operator==(const Wide &) const = default;
};
enum class Color : uint8_t { Red };

template <typename K, typename V, typename MakeKey, typename MakeValue>
void against_a_map(MakeKey key, MakeValue value, size_t expected) {
  std::mt19937 random(5);
  ConcurrentHashMap<K, V> map(expected);
  std::unordered_map<K, V> model;
  for (int i = 0; i < 60'000; ++i) {
    // It grows, shrinks to nothing, and grows again.
    const bool shrinks = i / 10'000 % 2 == 1;
    const K k = key(random() % 2000);
    const V v = value(random());
    switch (random() % 6) {
    case 0:
      if (shrinks) break;
      ASSERT_EQ(map.put(k, v), model.insert_or_assign(k, v).second);
      break;
    case 1:
      if (shrinks) break;
      ASSERT_EQ(map.try_put(k, v), model.try_emplace(k, v).second);
      break;
    case 2: ASSERT_EQ(map.remove(k), model.erase(k) == 1); break;
    case 3: {
      const auto it = model.find(k);
      ASSERT_EQ(map.update(k, [&](V &x) { x = v; }), it != model.end());
      if (it != model.end()) it->second = v;
      break;
    }
    default: {
      const auto it = model.find(k);
      const auto got = map.get(k);
      ASSERT_EQ(got.has_value(), it != model.end());
      ASSERT_EQ(map.visit(k, [&](const V &x) { ASSERT_EQ(x, it->second); }), it != model.end());
      if (got) ASSERT_EQ(*got, it->second);
    }
    }
    ASSERT_EQ(map.size(), model.size());
  }
  for (const auto &[k, v] : model) ASSERT_EQ(map.get(k), v);
}

} // namespace

TEST(ConcurrentHashMap, AgainstAMap) {
  const auto number = [](uint64_t n) { return n; };
  for (const size_t expected : {0, 1, 5000}) {
    against_a_map<uint64_t, uint64_t>(number, number, expected);
    against_a_map<uint32_t, uint32_t>([](auto n) { return uint32_t(n); }, [](auto n) { return uint32_t(n); }, expected);
    against_a_map<uint8_t, uint8_t>([](auto n) { return uint8_t(n); }, [](auto n) { return uint8_t(n); }, expected);
    against_a_map<int16_t, Wide>([](auto n) { return int16_t(n); }, [](auto n) { return Wide(n); }, expected);
    against_a_map<std::string, std::string>([](auto n) { return "a key that is longer " + std::to_string(n); },
                                            [](auto n) { return std::to_string(n) + " and a value that is longer"; }, expected);
    against_a_map<std::string, int>([](auto n) { return std::to_string(n); }, [](auto n) { return int(n); }, expected);
  }
}

TEST(ConcurrentHashMap, KindsOfKeys) {
  static_assert(ConcurrentHashMap<int, Wide>::kReadsWithoutLock);
  static_assert(!ConcurrentHashMap<std::string_view, int>::kReadsWithoutLock); // cannot be read at once
  static_assert(!ConcurrentHashMap<int, std::string>::kReadsWithoutLock);
  static_assert(!ConcurrentHashMap<int, std::array<Wide, 2>>::kReadsWithoutLock);
  ConcurrentHashMap<Color, int> colors;
  colors.put(Color::Red, 1);
  EXPECT_EQ(colors.get(Color::Red), 1);
  int a = 0;
  ConcurrentHashMap<int *, bool> pointers;
  EXPECT_FALSE(pointers.get(&a));
  pointers.put(&a, true);
  pointers.put(nullptr, false);
  EXPECT_EQ(pointers.get(&a), true);
  EXPECT_EQ(pointers.get(nullptr), false);
}

struct CountsCopies {
  int id = 0;
  static inline int copies = 0;
  explicit CountsCopies(int i) : id(i) {}
  CountsCopies(const CountsCopies &o) : id(o.id) { ++copies; }
  CountsCopies(CountsCopies &&) noexcept = default;
  CountsCopies &operator=(const CountsCopies &) = default;
  CountsCopies &operator=(CountsCopies &&) noexcept = default;
  ~CountsCopies() = default;
  bool operator==(const CountsCopies &o) const { return id == o.id; }
};
struct HashOfId {
  size_t operator()(const CountsCopies &k) const noexcept { return static_cast<size_t>(k.id); }
};

// A key may be a long text: it is copied when it is new, and not to change a value.
TEST(ConcurrentHashMap, CopiesAKeyOnlyWhenItIsNew) {
  ConcurrentHashMap<CountsCopies, int, HashOfId> m;
  const CountsCopies key(1);
  CountsCopies::copies = 0;
  EXPECT_TRUE(m.put(key, 1));
  EXPECT_EQ(CountsCopies::copies, 1);
  EXPECT_FALSE(m.put(key, 2));
  EXPECT_FALSE(m.try_put(key, 3));
  EXPECT_EQ(CountsCopies::copies, 1);
  EXPECT_TRUE(m.put(CountsCopies(2), 4));
  EXPECT_TRUE(m.try_put(CountsCopies(3), 5));
  EXPECT_EQ(CountsCopies::copies, 1);
  EXPECT_EQ(m.get(key), 2);
  EXPECT_EQ(m.size(), 3U);

  ConcurrentHashMap<std::string, int> texts;
  EXPECT_TRUE(texts.put("a literal", 1)); // these still compile, and mean the same
  EXPECT_FALSE(texts.put({"a literal"}, 2));
  std::string moved = "a text that is too long to be stored in place";
  EXPECT_TRUE(texts.put(std::move(moved), 3));
  EXPECT_EQ(texts.get("a text that is too long to be stored in place"), 3);
}

TEST(ConcurrentHashMap, AnExceptionLeavesItUnlocked) {
  ConcurrentHashMap<int, std::string> texts;
  ConcurrentHashMap<int, int> numbers;
  texts.put(1, "one");
  numbers.put(1, 1);
  EXPECT_THROW(texts.visit(1, [](const auto &) { throw std::runtime_error("no"); }), std::runtime_error);
  EXPECT_THROW(numbers.update(1, [](int &v) { v = 2, throw std::runtime_error("no"); }), std::runtime_error);
  EXPECT_EQ(texts.get(1), "one");
  EXPECT_EQ(numbers.get(1), 1);
}

// Readers never see a mixture, a value of another key, or miss a key that is always there, while tables grow and
// entries move.
template <typename V, typename Make, typename Good>
void readers_and_writers(Make make, Good good) {
  for (int round = 0; round < 6; ++round) {
    ConcurrentHashMap<uint64_t, V> map; // small, so that it grows meanwhile
    constexpr uint64_t kStay = 200;
    for (uint64_t k = 0; k < kStay; ++k) map.put(k, make(k, 0));
    std::atomic<bool> end{false};
    std::atomic<int> bad{0};
    std::vector<std::jthread> threads;
    for (uint64_t t = 0; t < 2; ++t)
      threads.emplace_back([&, t] {
        std::mt19937_64 random(t);
        while (!end) {
          const uint64_t k = random() % kStay;
          const auto v = map.get(k);
          if (!v || !good(k, *v)) ++bad;
          const uint64_t other = kStay + random() % 20'000;
          if (const auto w = map.get(other); w && !good(other, *w)) ++bad;
        }
      });
    {
      std::vector<std::jthread> writers;
      for (uint64_t t = 0; t < 2; ++t)
        writers.emplace_back([&, t] {
          std::mt19937_64 random(100 + t);
          for (uint64_t i = 1; i < 30'000; ++i) {
            const uint64_t k = kStay + random() % 20'000;
            if (i % 3 == 0) map.remove(k);
            else map.put(k, make(k, i));
            map.update(random() % kStay, [&](V &v) { v = make(good.key_of(v), i); });
          }
        });
    }
    end = true;
    threads.clear();
    EXPECT_EQ(bad, 0);
  }
}

TEST(ConcurrentHashMap, ReadersWithoutALock) {
  struct Good {
    static uint64_t key_of(const Wide &v) { return v.v[0] >> 32U; }
    bool operator()(uint64_t k, const Wide &v) const { return v.good() && key_of(v) == k; }
  };
  readers_and_writers<Wide>([](uint64_t k, uint64_t i) { return Wide(k << 32U | i); }, Good{});
}

TEST(ConcurrentHashMap, ReadersWithALock) {
  struct Good {
    static uint64_t key_of(const std::string &v) { return std::stoull(v); }
    bool operator()(uint64_t k, const std::string &v) const { return v.ends_with(" is the key of this") && key_of(v) == k; }
  };
  readers_and_writers<std::string>([](uint64_t k, uint64_t) { return std::to_string(k) + " is the key of this"; }, Good{});
}

TEST(ConcurrentHashMap, CountsExactly) {
  ConcurrentHashMap<int, uint64_t> map;
  for (int k = 0; k < 10; ++k) map.put(k, 0);
  {
    std::vector<std::jthread> threads;
    for (int t = 0; t < 4; ++t)
      threads.emplace_back([&] {
        for (int i = 0; i < 20'000; ++i) map.update(i % 10, [](uint64_t &n) { ++n; });
      });
  }
  for (int k = 0; k < 10; ++k) EXPECT_EQ(map.get(k), 8000U);
}
