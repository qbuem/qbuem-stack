/**
 * @file smart_cache_example.cpp
 * @brief SmartCache: values of a slow source, kept for the threads of this process.
 */

#include <qbuem/compat/print.hpp>
#include <qbuem/db/smart_cache.hpp>

#include <atomic>
#include <chrono>
#include <string>
#include <thread>
#include <vector>

using namespace std::chrono_literals;

struct OrderBook {
  int64_t bid;
  int64_t ask;
};

static std::atomic<int> loads{0};

static OrderBook load(std::string_view symbol) { // a database query, in earnest
  ++loads;
  std::this_thread::sleep_for(2ms);
  const auto bid = static_cast<int64_t>(symbol.size()) * 1000;
  return {bid, bid + 1};
}

int main() {
  constexpr uint64_t kTtl = 50'000'000; // 50 ms
  qbuem::SmartCache<OrderBook, 1024> cache;

  const auto lookup = [&](std::string_view symbol) {
    if (const auto hit = cache.get(symbol)) return *hit;
    const OrderBook book = load(symbol);
    cache.put(symbol, book, kTtl);
    return book;
  };

  const std::vector<std::string> symbols{"SAMSUNG", "NAVER", "KAKAO", "HYUNDAI"};
  std::atomic<uint64_t> wrong{0};
  {
    std::vector<std::jthread> threads;
    for (int t = 0; t < 4; ++t)
      threads.emplace_back([&] {
        for (size_t i = 0; i < 200'000; ++i) {
          const OrderBook b = lookup(symbols[i % symbols.size()]);
          if (b.ask != b.bid + 1) ++wrong;
        }
      });
  }
  const auto s = cache.stats();
  std::println("{} lookups, {} loads, hit rate {:.4f}, inconsistent values: {}", s.hits + s.misses, loads.load(),
               cache.hit_rate(), wrong.load());

  cache.invalidate("NAVER"); // it has changed in the database
  std::println("NAVER after invalidate(): {}", cache.get("NAVER") ? "there" : "gone");
  std::this_thread::sleep_for(60ms);
  std::println("entries after their time is over: {}", cache.size());
  return wrong == 0 ? 0 : 1;
}
