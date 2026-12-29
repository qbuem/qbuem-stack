#pragma once

/**
 * @file qbuem/db/smart_cache.hpp
 * @brief SmartCache — a bounded cache for the threads of one process; reading takes no lock.
 * @defgroup qbuem_smart_cache Smart DB Cache
 * @ingroup qbuem_db
 *
 * For small values that are read much more often than written, such as rows of a database.
 *
 * @code
 * SmartCache<OrderBook, 1024> books;
 *
 * if (auto book = books.get("SAMSUNG")) return *book;             // a copy
 * OrderBook book = co_await load("SAMSUNG");
 * books.put("SAMSUNG", book, 5'000'000'000);                      // for five seconds
 * @endcode
 *
 * The entries are in sets of up to eight. A key can only be in one set; if that is full, the entry
 * written longest ago makes way, even when there is room elsewhere. A reader copies an entry and
 * then checks that it has not been written to meanwhile (a seqlock). Writers of the same set wait
 * for each other.
 *
 * It is not shared between processes: see `qbuem/shm/shm_channel.hpp` to tell others of changes.
 * @{
 */

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <functional>
#include <memory>
#include <optional>
#include <string_view>
#include <thread>
#include <type_traits>

#include <qbuem/core/cpu_hints.hpp>

namespace qbuem {

/** @brief What has happened in a `SmartCache` so far. */
struct SmartCacheStats {
  /// Found, and still valid.
  uint64_t hits = 0;
  /// Not found, or no longer valid.
  uint64_t misses = 0;
  /// Entries stored.
  uint64_t writes = 0;
  uint64_t evictions = 0;     ///< Entries that had to make way for another.
  uint64_t invalidations = 0; ///< Entries removed by `invalidate()` and `invalidate_all()`.
};

/**
 * @tparam V Trivially copyable.
 * @tparam Capacity Number of entries, at least: it is rounded up to whole sets.
 * @tparam KeyLen Longest key in bytes.
 */
template <typename V, size_t Capacity = 1024, size_t KeyLen = 64>
  requires std::is_trivially_copyable_v<V> && (Capacity > 0)
class SmartCache {
  static constexpr size_t kWays = Capacity < 8 ? Capacity : 8;
  static constexpr size_t kSets = (Capacity + kWays - 1) / kWays;

public:
  /// Entries that it has room for.
  static constexpr size_t kCapacity = kSets * kWays;

  SmartCache() : sets_(std::make_unique<Set[]>(kSets)) {} // NOLINT(modernize-avoid-c-arrays)
  SmartCache(const SmartCache &) = delete;
  SmartCache &operator=(const SmartCache &) = delete;

  /**
   * @brief Add an entry, or replace the one with this key.
   * @param ttl_ns How long it is valid, in nanoseconds. 0: until it is replaced.
   * @returns False if the key is longer than `KeyLen`: nothing is stored.
   */
  bool put(std::string_view key, const V &value, uint64_t ttl_ns = 0) noexcept {
    if (key.size() > KeyLen) return false;
    const uint64_t tag = tag_of(key);
    Record r{};
    if (ttl_ns != 0) {
      const uint64_t now = now_ns();
      r.expires = ttl_ns < UINT64_MAX - now ? now + ttl_ns : UINT64_MAX;
    }
    r.key_size = key.size();
    std::ranges::copy(key, r.key.begin());
    std::memcpy(&r.value, &value, sizeof(V));

    Set &set = set_of(tag);
    const Lock lock(set);
    r.written = ++set.writes;
    size_t way = find(set, tag, key);
    if (way == kWays) {
      uint64_t now = 0; // reading the clock takes longer than all the rest
      uint64_t oldest = UINT64_MAX;
      for (size_t w = 0; w < kWays && oldest != 0; ++w) {
        const Slot &slot = set.slots[w];
        uint64_t age = 0;
        if (set.tags[w].load(std::memory_order_relaxed) != 0) {
          if (now == 0 && slot.template field<&Record::expires>() != 0) now = now_ns();
          if (!is_over(slot, now)) age = slot.template field<&Record::written>();
        }
        if (age < oldest) {
          oldest = age;
          way = w;
        }
      }
      if (oldest != 0) count(&Counters::evictions);
    }
    set.slots[way].write(r);
    set.tags[way].store(tag, std::memory_order_release);
    count(&Counters::writes);
    return true;
  }

  /** @brief A copy of the value, unless there is none or its time is over. */
  [[nodiscard]] std::optional<V> get(std::string_view key) const noexcept {
    std::optional<V> value;
    if (key.size() <= KeyLen) {
      const uint64_t tag = tag_of(key);
      const Set &set = set_of(tag);
      for (size_t w = 0; w < kWays && !value; ++w) {
        if (set.tags[w].load(std::memory_order_acquire) != tag) continue;
        std::array<std::byte, sizeof(V)> bytes;
        uint64_t expires = 0;
        if (set.slots[w].find(key, expires, &bytes) && (expires == 0 || is_before(expires)))
          std::memcpy(static_cast<void *>(&value.emplace()), bytes.data(), sizeof(V));
      }
    }
    count(value ? &Counters::hits : &Counters::misses);
    return value;
  }

  /** @brief Remove an entry. A `get()` that is under way may still return it. */
  bool invalidate(std::string_view key) noexcept {
    if (key.size() > KeyLen) return false;
    const uint64_t tag = tag_of(key);
    Set &set = set_of(tag);
    const Lock lock(set);
    const size_t way = find(set, tag, key);
    if (way == kWays) return false;
    set.tags[way].store(0, std::memory_order_release);
    count(&Counters::invalidations);
    return true;
  }

  /// Remove all entries.
  void invalidate_all() noexcept {
    for (size_t i = 0; i < kSets; ++i) {
      const Lock lock(sets_[i]);
      for (auto &tag : sets_[i].tags)
        if (tag.exchange(0, std::memory_order_acq_rel) != 0) count(&Counters::invalidations);
    }
  }

  /** @brief Number of valid entries. Looks at all of them. */
  [[nodiscard]] size_t size() const noexcept {
    const uint64_t now = now_ns();
    size_t n = 0;
    for (size_t i = 0; i < kSets; ++i)
      for (size_t w = 0; w < kWays; ++w)
        if (sets_[i].tags[w].load(std::memory_order_acquire) != 0 && !is_over(sets_[i].slots[w], now)) ++n;
    return n;
  }

  /// The numbers so far. Other threads may be changing them.
  [[nodiscard]] SmartCacheStats stats() const noexcept {
    SmartCacheStats s;
    for (const Counters &c : counters_) {
      s.hits += c.hits.load(std::memory_order_relaxed);
      s.misses += c.misses.load(std::memory_order_relaxed);
      s.writes += c.writes.load(std::memory_order_relaxed);
      s.evictions += c.evictions.load(std::memory_order_relaxed);
      s.invalidations += c.invalidations.load(std::memory_order_relaxed);
    }
    return s;
  }
  /** @brief Hits per lookup, 0 to 1. */
  [[nodiscard]] double hit_rate() const noexcept {
    const SmartCacheStats s = stats();
    return s.hits + s.misses == 0 ? 0.0 : static_cast<double>(s.hits) / static_cast<double>(s.hits + s.misses);
  }

private:
  struct Record {
    uint64_t expires;
    uint64_t written;
    uint64_t key_size;
    std::array<char, (KeyLen + 7) / 8 * 8> key; ///< Zeros behind it.
    alignas(V) alignas(uint64_t) std::array<std::byte, sizeof(V)> value;
  };
  static_assert(std::is_trivially_copyable_v<Record>);

  /// A record that can be read while it is written: `seq` is odd meanwhile.
  class Slot {
    static constexpr size_t kWords = (sizeof(Record) + 7) / 8;
    std::atomic<uint64_t> seq_{0};
    std::array<std::atomic<uint64_t>, kWords> words_{};

  public:
    void write(const Record &r) noexcept { // with the lock of the set
      std::array<uint64_t, kWords> w{};
      std::memcpy(w.data(), &r, sizeof(r));
      const uint64_t seq = seq_.load(std::memory_order_relaxed);
      seq_.store(seq + 1, std::memory_order_relaxed);
      std::atomic_thread_fence(std::memory_order_release); // the words after seq
      for (size_t i = 0; i < kWords; ++i) words_[i].store(w[i], std::memory_order_relaxed);
      seq_.store(seq + 2, std::memory_order_release);
    }
    /// Is it the entry with this key? Reads only as much as is needed for that, and the value if `value` is given.
    bool find(std::string_view key, uint64_t &expires, std::array<std::byte, sizeof(V)> *value) const noexcept {
      constexpr size_t kKey = offsetof(Record, key) / 8;
      constexpr size_t kValue = offsetof(Record, value) / 8;
      constexpr size_t kValueWords = (sizeof(V) + 7) / 8;
      static_assert(offsetof(Record, expires) == 0 && offsetof(Record, key_size) == 16 && offsetof(Record, value) % 8 == 0);
      std::array<uint64_t, kValueWords> v; // NOLINT(cppcoreguidelines-pro-type-member-init)
      for (int tries = 0;; ++tries) {
        const uint64_t seq = seq_.load(std::memory_order_acquire);
        if (seq % 2 == 0) {
          uint64_t differs = words_[2].load(std::memory_order_relaxed) ^ key.size();
          size_t i = 0;
          for (; i + 8 <= key.size(); i += 8) {
            uint64_t k = 0;
            std::memcpy(&k, key.data() + i, 8);
            differs |= words_[kKey + i / 8].load(std::memory_order_relaxed) ^ k;
          }
          if (i < key.size()) {
            uint64_t k = 0;
            std::memcpy(&k, key.data() + i, key.size() - i);
            differs |= words_[kKey + i / 8].load(std::memory_order_relaxed) ^ k;
          }
          expires = words_[0].load(std::memory_order_relaxed);
          if (value != nullptr)
            for (size_t w = 0; w < kValueWords; ++w) v[w] = words_[kValue + w].load(std::memory_order_relaxed);
          std::atomic_thread_fence(std::memory_order_acquire); // the words before seq
          if (seq_.load(std::memory_order_relaxed) == seq) {
            if (differs != 0) return false;
            if (value != nullptr) std::memcpy(value->data(), v.data(), sizeof(V));
            return true;
          }
        }
        pause(tries);
      }
    }
    /// One of the numbers. May belong to another record already, unless the set is locked.
    template <uint64_t Record::*Field>
    [[nodiscard]] uint64_t field() const noexcept {
      static_assert(offsetof(Record, expires) == 0 && offsetof(Record, written) == 8);
      return words_[Field == &Record::expires ? 0 : 1].load(std::memory_order_relaxed);
    }
  };

  struct alignas(kCacheLineAlign) Set {
    std::array<std::atomic<uint64_t>, kWays> tags{}; ///< Hash of the key, 0 if there is no entry.
    std::atomic<bool> locked{false};
    uint64_t writes = 0; ///< With the lock.
    std::array<Slot, kWays> slots;
  };
  struct Lock { // held for some nanoseconds
    std::atomic<bool> &locked;
    explicit Lock(Set &s) noexcept : locked(s.locked) {
      for (int tries = 0; locked.exchange(true, std::memory_order_acquire); ++tries) pause(tries);
    }
    ~Lock() { locked.store(false, std::memory_order_release); }
    Lock(const Lock &) = delete;
    Lock &operator=(const Lock &) = delete;
  };
  struct alignas(kCacheLineSize) Counters {
    std::atomic<uint64_t> hits{0};
    std::atomic<uint64_t> misses{0};
    std::atomic<uint64_t> writes{0};
    std::atomic<uint64_t> evictions{0};
    std::atomic<uint64_t> invalidations{0};
  };

  static void pause(int tries) noexcept {
    if (tries < 64) cpu_pause();
    else std::this_thread::yield();
  }
  static uint64_t now_ns() noexcept {
    return static_cast<uint64_t>(std::chrono::nanoseconds(std::chrono::steady_clock::now().time_since_epoch()).count());
  }
  /// Exact. But the clock of the last tick, which takes a fraction of the time to read, is enough for
  /// what lasts much longer than such a clock can be behind.
  static bool is_before(uint64_t expires) noexcept {
#if defined(__linux__) || defined(__APPLE__)
#ifdef __linux__
    constexpr clockid_t kRough = CLOCK_MONOTONIC_COARSE;
#else
    constexpr clockid_t kRough = CLOCK_MONOTONIC_RAW_APPROX;
#endif
    constexpr uint64_t kBehind = 100'000'000;
    struct ::timespec t{};
    if (::clock_gettime(kRough, &t) == 0 &&
        static_cast<uint64_t>(t.tv_sec) * 1'000'000'000 + static_cast<uint64_t>(t.tv_nsec) + kBehind < expires)
      return true;
#endif
    return now_ns() < expires;
  }
  static bool is_over(const Slot &s, uint64_t now) noexcept {
    const uint64_t e = s.template field<&Record::expires>();
    return e != 0 && e <= now;
  }
  static uint64_t tag_of(std::string_view key) noexcept {
    return (std::hash<std::string_view>{}(key) * 0x9E3779B97F4A7C15ULL) | 1U;
  }
  Set &set_of(uint64_t tag) const noexcept { return sets_[((tag >> 32U) * kSets) >> 32U]; }
  static size_t find(const Set &set, uint64_t tag, std::string_view key) noexcept { // with the lock
    for (size_t w = 0; w < kWays; ++w) {
      if (set.tags[w].load(std::memory_order_relaxed) != tag) continue;
      uint64_t expires = 0;
      if (set.slots[w].find(key, expires, nullptr)) return w;
    }
    return kWays;
  }
  /// In a line that few threads share: counting must not cost more than the lookup.
  void count(std::atomic<uint64_t> Counters::*what) const noexcept {
    static std::atomic<size_t> threads{0};
    thread_local const size_t mine = threads.fetch_add(1, std::memory_order_relaxed);
    (counters_[mine % counters_.size()].*what).fetch_add(1, std::memory_order_relaxed);
  }

  std::unique_ptr<Set[]> sets_; // NOLINT(modernize-avoid-c-arrays)
  mutable std::array<Counters, 16> counters_;
};

} // namespace qbuem

/** @} */
