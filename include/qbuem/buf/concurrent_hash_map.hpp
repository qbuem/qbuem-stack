#pragma once

/**
 * @file qbuem/buf/concurrent_hash_map.hpp
 * @brief A hash map for several threads.
 * @ingroup qbuem_buf
 *
 * The keys are spread over 64 parts, each an open-addressing table with its own lock. Threads that write wait for
 * each other only if they use the same part at the same moment, and an operation holds the lock for some nanoseconds.
 *
 * If the key is a number, an enum or a pointer, and the value can be copied byte by byte and has at most 64 bytes,
 * readers take no lock and write nothing that is shared: any number of them do not hold each other up. They look at
 * a version before and after, and read again if there was a writer. Else they take the lock too.
 *
 * A part that gets too full doubles, which stops the writers of that part only; give the constructor the expected
 * number of entries to avoid it. For readers without a lock the smaller tables stay until the map is destroyed, all
 * together less than the last one.
 *
 * A map that belongs to one thread needs none of this: use a plain one per reactor if you can.
 */

#include <qbuem/common.hpp>
#include <qbuem/core/cpu_hints.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <new>
#include <optional>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

namespace qbuem {

/// A hash map for any number of threads. See the top of this file.
template <typename K, typename V, typename Hash = std::hash<K>, typename Equal = std::equal_to<K>>
class ConcurrentHashMap {
  static_assert(std::is_nothrow_move_constructible_v<K> && std::is_nothrow_move_constructible_v<V>);

public:
  /** @brief Whether readers do without a lock. */
  static constexpr bool kReadsWithoutLock = (std::is_integral_v<K> || std::is_enum_v<K> || std::is_pointer_v<K>) &&
                                            sizeof(K) <= 8 && std::is_same_v<Equal, std::equal_to<K>> &&
                                            std::is_trivially_copyable_v<V> && sizeof(V) <= 64;

  /// @param expected About so many fit without growing.
  explicit ConcurrentHashMap(size_t expected = 0) {
    if (expected != 0)
      for (Part &p : parts_) p.resize(std::bit_ceil(expected / kParts * 2 + 8));
  }
  ConcurrentHashMap(const ConcurrentHashMap &) = delete;
  ConcurrentHashMap &operator=(const ConcurrentHashMap &) = delete;

  /// Insert or replace. True if the key is new: only then it is copied.
  bool put(const K &key, V value) { return put_as(key, std::move(value)); }
  /// @overload
  bool put(K &&key, V value) { return put_as(std::move(key), std::move(value)); }

  /// Insert unless the key is there. True if inserted: only then the key is copied.
  bool try_put(const K &key, V value) { return try_put_as(key, std::move(value)); }
  /// @overload
  bool try_put(K &&key, V value) { return try_put_as(std::move(key), std::move(value)); }

  /// A copy of the value.
  [[nodiscard]] std::optional<V> get(const K &key) const {
    const uint64_t h = hash(key);
    const Part &p = part(h);
    if constexpr (kReadsWithoutLock) {
      Copy copy;
      if (p.read(h, key, copy)) return copy.entry().value;
    } else {
      const Lock lock(p);
      if (const size_t i = p.find(h, key); i != kNowhere) return p.table.entry(i).value;
    }
    return std::nullopt;
  }

  /// Call `f(const V &)`, for values that you do not want to copy. False if the key is not there. As in update(),
  /// keep it short, and do not use the map in it.
  template <typename F>
  bool visit(const K &key, F &&f) const {
    const uint64_t h = hash(key);
    const Part &p = part(h);
    if constexpr (kReadsWithoutLock) {
      Copy copy;
      if (!p.read(h, key, copy)) return false;
      const Entry e = copy.entry();
      std::forward<F>(f)(e.value);
    } else {
      const Lock lock(p);
      const size_t i = p.find(h, key);
      if (i == kNowhere) return false;
      std::forward<F>(f)(std::as_const(p.table.entry(i).value));
    }
    return true;
  }

  /// Call `f(V &)` with the part locked: keep it short, and do not use the map in it. False if
  /// the key is not there.
  template <typename F>
  bool update(const K &key, F &&f) {
    const uint64_t h = hash(key);
    Part &p = part(h);
    const Lock lock(p);
    const size_t i = p.find(h, key);
    if (i == kNowhere) return false;
    if constexpr (kReadsWithoutLock) {
      Entry e = p.table.read(i);
      std::forward<F>(f)(e.value);
      p.table.write(i, e);
    } else {
      std::forward<F>(f)(p.table.entry(i).value);
    }
    return true;
  }

  /// False if the key was not there.
  bool remove(const K &key) {
    const uint64_t h = hash(key);
    Part &p = part(h);
    const Lock lock(p);
    const size_t i = p.find(h, key);
    if (i == kNowhere) return false;
    p.erase(i);
    return true;
  }

  /// The parts are counted one after the other, so with other threads at work it is approximate.
  [[nodiscard]] size_t size() const noexcept {
    size_t n = 0;
    for (const Part &p : parts_) n += p.count.load(std::memory_order_relaxed);
    return n;
  }

private:
  static constexpr size_t kParts = 64;
  static constexpr size_t kNowhere = SIZE_MAX;

  struct Entry {
    K key;
    V value;
  };
  // Readers without a lock may see an entry that is being written, so it consists of words that are each read and
  // written at once. What they have read counts only if there was no writer.
  static constexpr size_t kWord = std::min<size_t>(alignof(Entry), 8);
  using Word = std::conditional_t<kWord == 8, uint64_t, std::conditional_t<kWord == 4, uint32_t, std::conditional_t<kWord == 2, uint16_t, uint8_t>>>;
  static constexpr size_t kWords = sizeof(Entry) / kWord;
  struct Copy {
    std::array<Word, kWords> words; // NOLINT(cppcoreguidelines-pro-type-member-init)
    [[nodiscard]] Entry entry() const noexcept { return std::bit_cast<Entry>(words); }
  };
  static constexpr size_t kKeyWords = (sizeof(K) + kWord - 1) / kWord;

  /// Where the entries are. A single word, because one that is read together with the size of another would lead
  /// a reader astray: an address, and in its last bits the logarithm of the size.
  class Table {
  public:
    static constexpr size_t kAlign = std::max<size_t>(64, alignof(Entry));
    Table() = default;
    static Table make(size_t size) {
      Table t;
      auto *at = static_cast<std::byte *>(::operator new[](entries_at(size) + size * sizeof(Entry), std::align_val_t{kAlign}));
      for (size_t i = 0; i < size; ++i) ::new (static_cast<void *>(at + i)) std::atomic<uint8_t>(0);
      if constexpr (kReadsWithoutLock)
        for (size_t i = 0; i < size * kWords; ++i) ::new (static_cast<void *>(at + entries_at(size) + i * kWord)) std::atomic<Word>(0);
      t.word_ = reinterpret_cast<uintptr_t>(at) | static_cast<uintptr_t>(std::countr_zero(size));
      return t;
    }
    void free() const noexcept {
      if (word_ != 0) ::operator delete[](at(), std::align_val_t{kAlign});
    }
    [[nodiscard]] size_t size() const noexcept { return word_ == 0 ? 0 : size_t{1} << (word_ & 63U); }
    /// 0: free.
    [[nodiscard]] std::atomic<uint8_t> &tag(size_t i) const noexcept { return reinterpret_cast<std::atomic<uint8_t> *>(at())[i]; }

    // With a lock:
    [[nodiscard]] Entry &entry(size_t i) const noexcept
      requires(!kReadsWithoutLock)
    {
      return reinterpret_cast<Entry *>(at() + entries_at(size()))[i];
    }
    // Without:
    template <size_t N = kWords>
    void read(size_t i, Copy &into) const noexcept {
      for (size_t w = 0; w < N; ++w) into.words[w] = word(i, w).load(std::memory_order_relaxed);
    }
    [[nodiscard]] Entry read(size_t i) const noexcept {
      Copy c;
      read(i, c);
      return c.entry();
    }
    [[nodiscard]] K key(size_t i) const noexcept {
      if constexpr (kReadsWithoutLock) {
        std::array<Word, kKeyWords> words; // NOLINT(cppcoreguidelines-pro-type-member-init)
        for (size_t w = 0; w < kKeyWords; ++w) words[w] = word(i, w).load(std::memory_order_relaxed);
        K k;
        std::memcpy(static_cast<void *>(&k), words.data(), sizeof(K));
        return k;
      }
    }
    void write(size_t i, const Entry &e) const noexcept {
      std::array<Word, kWords> words; // NOLINT(cppcoreguidelines-pro-type-member-init)
      std::memcpy(words.data(), &e, sizeof(Entry));
      for (size_t w = 0; w < kWords; ++w) word(i, w).store(words[w], std::memory_order_relaxed);
    }

  private:
    static size_t entries_at(size_t size) noexcept { return (size + alignof(Entry) - 1) / alignof(Entry) * alignof(Entry); }
    [[nodiscard]] std::byte *at() const noexcept { return reinterpret_cast<std::byte *>(word_ & ~uintptr_t{63}); } // NOLINT(performance-no-int-to-ptr)
    [[nodiscard]] std::atomic<Word> &word(size_t i, size_t w) const noexcept {
      return reinterpret_cast<std::atomic<Word> *>(at() + entries_at(size()))[i * kWords + w];
    }
    uintptr_t word_ = 0;
  };

  struct alignas(kCacheLineAlign) Part {
    ~Part() {
      if constexpr (!kReadsWithoutLock)
        for (size_t i = 0; i < table.size(); ++i)
          if (table.tag(i).load(std::memory_order_relaxed) != 0) std::destroy_at(&table.entry(i));
      table.free();
      for (const Table &t : old) t.free();
    }

    /// Without a lock. True if the key is there: then `copy` is its entry.
    bool read(uint64_t h, const K &key, Copy &copy) const noexcept {
      for (int tries = 0;; ++tries) {
        const uint64_t before = version.load(std::memory_order_acquire);
        if (before % 2 == 0) {
          const Table t = shared_table.load(std::memory_order_acquire);
          const size_t mask = t.size() - 1; // if there is none the loop ends at once
          bool found = false;
          for (size_t n = 0, i = h & mask; n <= mask && mask != SIZE_MAX; ++n, i = (i + 1) & mask) {
            const uint8_t there = t.tag(i).load(std::memory_order_relaxed);
            if (there == 0) break;
            if (there != ConcurrentHashMap::tag(h) || t.key(i) != key) continue;
            t.read(i, copy);
            found = true;
            break;
          }
          std::atomic_thread_fence(std::memory_order_acquire); // all of that before this:
          if (version.load(std::memory_order_relaxed) == before) return found;
        }
        pause(tries);
      }
    }

    // The rest with the lock.
    [[nodiscard]] size_t find(uint64_t h, const K &key) const {
      const size_t size = table.size();
      if (size == 0) return kNowhere;
      for (size_t i = h & (size - 1);; i = (i + 1) & (size - 1)) {
        const uint8_t there = table.tag(i).load(std::memory_order_relaxed);
        if (there == 0) return kNowhere;
        if (there == ConcurrentHashMap::tag(h) && is_at(i, key)) return i;
      }
    }

    void insert(uint64_t h, Entry &&e) {
      const size_t n = count.load(std::memory_order_relaxed);
      if (n + n / 3 >= table.size()) resize(std::max<size_t>(table.size() * 2, 8)); // at most 3/4 full
      place(table, h, std::move(e));
      count.store(n + 1, std::memory_order_relaxed);
    }

    /// Entries behind the gap move up, so that searches need no markers for deleted ones.
    void erase(size_t gap) {
      const size_t mask = table.size() - 1;
      if constexpr (!kReadsWithoutLock) std::destroy_at(&table.entry(gap));
      for (size_t i = (gap + 1) & mask; table.tag(i).load(std::memory_order_relaxed) != 0; i = (i + 1) & mask) {
        const size_t home = hash_at(i) & mask;
        if (((i - home) & mask) < ((i - gap) & mask)) continue; // its search starts after the gap
        if constexpr (kReadsWithoutLock) {
          table.write(gap, table.read(i));
        } else {
          ::new (static_cast<void *>(&table.entry(gap))) Entry(std::move(table.entry(i)));
          std::destroy_at(&table.entry(i));
        }
        table.tag(gap).store(table.tag(i).load(std::memory_order_relaxed), std::memory_order_relaxed);
        gap = i;
      }
      table.tag(gap).store(0, std::memory_order_relaxed);
      count.store(count.load(std::memory_order_relaxed) - 1, std::memory_order_relaxed);
    }

    void resize(size_t n) {
      if constexpr (kReadsWithoutLock) old.reserve(old.size() + 1);
      const Table bigger = Table::make(n);
      for (size_t i = 0; i < table.size(); ++i) {
        if (table.tag(i).load(std::memory_order_relaxed) == 0) continue;
        if constexpr (kReadsWithoutLock) {
          place(bigger, hash_at(i), table.read(i));
        } else {
          place(bigger, hash_at(i), std::move(table.entry(i)));
          std::destroy_at(&table.entry(i));
        }
      }
      if constexpr (kReadsWithoutLock) {
        if (table.size() != 0) old.push_back(table); // somebody may be reading it
        shared_table.store(bigger, std::memory_order_release);
      } else {
        table.free();
      }
      table = bigger;
    }

    mutable std::atomic<uint64_t> version{0}; ///< Odd while somebody has the lock.
    std::atomic<Table> shared_table{};        ///< The same as `table`, for readers without the lock.
    Table table;
    std::atomic<size_t> count{0};
    std::vector<Table> old;

  private:
    [[nodiscard]] bool is_at(size_t i, const K &key) const {
      if constexpr (kReadsWithoutLock) return table.key(i) == key;
      else return Equal{}(table.entry(i).key, key);
    }
    [[nodiscard]] uint64_t hash_at(size_t i) const {
      if constexpr (kReadsWithoutLock) return hash(table.key(i));
      else return hash(table.entry(i).key);
    }
    static void place(Table t, uint64_t h, Entry &&e) noexcept { // NOLINT(cppcoreguidelines-rvalue-reference-param-not-moved)
      const size_t mask = t.size() - 1;
      size_t i = h & mask;
      while (t.tag(i).load(std::memory_order_relaxed) != 0) i = (i + 1) & mask;
      if constexpr (kReadsWithoutLock) t.write(i, e);
      else ::new (static_cast<void *>(&t.entry(i))) Entry(std::move(e));
      t.tag(i).store(tag(h), std::memory_order_relaxed);
    }
  };

  class Lock {
  public:
    explicit Lock(const Part &p) noexcept : version_(p.version) {
      for (int tries = 0;; ++tries) {
        at_ = version_.load(std::memory_order_relaxed);
        if (at_ % 2 == 0 && version_.compare_exchange_weak(at_, at_ + 1, std::memory_order_acquire, std::memory_order_relaxed)) break;
        pause(tries);
      }
      if constexpr (kReadsWithoutLock) std::atomic_thread_fence(std::memory_order_release); // that before all changes
    }
    ~Lock() { version_.store(at_ + 2, std::memory_order_release); }
    Lock(const Lock &) = delete;
    Lock &operator=(const Lock &) = delete;

  private:
    std::atomic<uint64_t> &version_;
    uint64_t at_ = 0;
  };

  template <typename Key>
  bool put_as(Key &&key, V &&value) {
    const uint64_t h = hash(key);
    Part &p = part(h);
    const Lock lock(p);
    const size_t i = p.find(h, key);
    if (i == kNowhere) {
      p.insert(h, Entry{std::forward<Key>(key), std::move(value)});
      return true;
    }
    if constexpr (kReadsWithoutLock) p.table.write(i, Entry{key, std::move(value)});
    else p.table.entry(i).value = std::move(value);
    return false;
  }

  template <typename Key>
  bool try_put_as(Key &&key, V &&value) {
    const uint64_t h = hash(key);
    Part &p = part(h);
    const Lock lock(p);
    if (p.find(h, key) != kNowhere) return false;
    p.insert(h, Entry{std::forward<Key>(key), std::move(value)});
    return true;
  }

  /// Who has the lock is through in some nanoseconds, unless its thread has lost the processor.
  static void pause(int tries) noexcept {
    if (tries < 64) cpu_pause();
    else if (tries < 128) std::this_thread::yield();
    else std::this_thread::sleep_for(std::chrono::microseconds(50));
  }

  /// std::hash of a number is the number itself; this spreads it over all bits.
  static uint64_t hash(const K &key) {
    uint64_t h = Hash{}(key);
    h = (h ^ (h >> 32)) * 0xd6e8feb86659fd93ULL;
    h = (h ^ (h >> 32)) * 0xd6e8feb86659fd93ULL;
    return h ^ (h >> 32);
  }
  static uint8_t tag(uint64_t h) noexcept { return static_cast<uint8_t>((h >> 50) | 0x80U); }
  Part &part(uint64_t h) noexcept { return parts_[h >> 58]; }
  const Part &part(uint64_t h) const noexcept { return parts_[h >> 58]; }

  std::array<Part, kParts> parts_;
};

} // namespace qbuem
