#pragma once

/**
 * @file qbuem/buf/concurrent_hash_map.hpp
 * @brief A hash map for several threads.
 * @ingroup qbuem_buf
 *
 * The keys are spread over 64 parts, each an open-addressing table with its own lock. Threads
 * wait for each other only if they use the same part at the same moment, and an operation holds
 * the lock for some ten nanoseconds. A part that gets too full doubles, which stops that part
 * only; give the constructor the expected number of entries to avoid it.
 *
 * A map that belongs to one thread needs none of this: use a plain one per reactor if you can.
 */

#include <qbuem/common.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <type_traits>
#include <utility>

namespace qbuem {

template <typename K, typename V, typename Hash = std::hash<K>, typename Equal = std::equal_to<K>>
class ConcurrentHashMap {
  static_assert(std::is_nothrow_move_constructible_v<K> && std::is_nothrow_move_constructible_v<V>);

public:
  explicit ConcurrentHashMap(size_t expected = 0) {
    if (expected != 0)
      for (Part &p : parts_) p.resize(std::bit_ceil(expected / kParts * 2 + 8));
  }
  ConcurrentHashMap(const ConcurrentHashMap &) = delete;
  ConcurrentHashMap &operator=(const ConcurrentHashMap &) = delete;

  /// Insert or replace. True if the key is new.
  bool put(K key, V value) {
    const uint64_t h = hash(key);
    Part &p = part(h);
    const std::lock_guard lock(p.mu);
    if (Entry *e = p.find(h, key)) {
      e->value = std::move(value);
      return false;
    }
    p.insert(h, Entry{std::move(key), std::move(value)});
    return true;
  }

  /// Insert unless the key is there. True if inserted.
  bool try_put(K key, V value) {
    const uint64_t h = hash(key);
    Part &p = part(h);
    const std::lock_guard lock(p.mu);
    if (p.find(h, key) != nullptr) return false;
    p.insert(h, Entry{std::move(key), std::move(value)});
    return true;
  }

  /// A copy of the value.
  [[nodiscard]] std::optional<V> get(const K &key) const {
    const uint64_t h = hash(key);
    const Part &p = part(h);
    const std::lock_guard lock(p.mu);
    if (const Entry *e = p.find(h, key)) return e->value;
    return std::nullopt;
  }

  /// Call `f(V &)` with the part locked: keep it short, and do not use the map in it. False if
  /// the key is not there.
  template <typename F>
  bool update(const K &key, F &&f) {
    const uint64_t h = hash(key);
    Part &p = part(h);
    const std::lock_guard lock(p.mu);
    Entry *e = p.find(h, key);
    if (e == nullptr) return false;
    std::forward<F>(f)(e->value);
    return true;
  }

  /// False if the key was not there.
  bool remove(const K &key) {
    const uint64_t h = hash(key);
    Part &p = part(h);
    const std::lock_guard lock(p.mu);
    Entry *e = p.find(h, key);
    if (e == nullptr) return false;
    p.erase(static_cast<size_t>(e - p.entries()));
    return true;
  }

  /// The parts are counted one after the other, so with other threads at work it is approximate.
  [[nodiscard]] size_t size() const {
    size_t n = 0;
    for (const Part &p : parts_) {
      const std::lock_guard lock(p.mu);
      n += p.count;
    }
    return n;
  }

private:
  static constexpr size_t kParts = 64;

  struct Entry {
    K key;
    V value;
  };

  struct alignas(64) Part {
    ~Part() { clear(); }

    [[nodiscard]] Entry *entries() const noexcept { return reinterpret_cast<Entry *>(memory.get()); }

    [[nodiscard]] Entry *find(uint64_t h, const K &key) const {
      if (size == 0) return nullptr;
      for (size_t i = h & (size - 1); tags[i] != 0; i = (i + 1) & (size - 1))
        if (tags[i] == tag(h) && Equal{}(entries()[i].key, key)) return entries() + i;
      return nullptr;
    }

    void insert(uint64_t h, Entry &&e) {
      if (count + count / 3 >= size) resize(std::max<size_t>(size * 2, 8)); // at most 3/4 full
      place(h, std::move(e));
      ++count;
    }

    void place(uint64_t h, Entry &&e) noexcept {
      size_t i = h & (size - 1);
      while (tags[i] != 0) i = (i + 1) & (size - 1);
      ::new (static_cast<void *>(entries() + i)) Entry(std::move(e));
      tags[i] = tag(h);
    }

    /// Entries behind the gap move up, so that searches need no markers for deleted ones.
    void erase(size_t gap) {
      std::destroy_at(entries() + gap);
      tags[gap] = 0;
      --count;
      for (size_t i = (gap + 1) & (size - 1); tags[i] != 0; i = (i + 1) & (size - 1)) {
        const size_t home = hash(entries()[i].key) & (size - 1);
        if (((i - home) & (size - 1)) < ((i - gap) & (size - 1))) continue; // its search starts after the gap
        ::new (static_cast<void *>(entries() + gap)) Entry(std::move(entries()[i]));
        tags[gap] = tags[i];
        std::destroy_at(entries() + i);
        tags[i] = 0;
        gap = i;
      }
    }

    void resize(size_t n) {
      Part bigger;
      bigger.memory.reset(static_cast<std::byte *>(::operator new[](n * sizeof(Entry), std::align_val_t{alignof(Entry)})));
      bigger.tags = std::make_unique<uint8_t[]>(n); // NOLINT(modernize-avoid-c-arrays)
      bigger.size = n;
      for (size_t i = 0; i < size; ++i)
        if (tags[i] != 0) bigger.place(hash(entries()[i].key), std::move(entries()[i]));
      std::swap(memory, bigger.memory);
      std::swap(tags, bigger.tags);
      std::swap(size, bigger.size);
    }

    void clear() noexcept {
      for (size_t i = 0; i < size; ++i)
        if (tags[i] != 0) std::destroy_at(entries() + i);
    }

    struct Delete {
      void operator()(std::byte *p) const noexcept { ::operator delete[](p, std::align_val_t{alignof(Entry)}); }
    };

    mutable std::mutex mu;
    size_t size = 0;
    size_t count = 0;
    std::unique_ptr<std::byte[], Delete> memory; // NOLINT(modernize-avoid-c-arrays)
    std::unique_ptr<uint8_t[]> tags;             // NOLINT(modernize-avoid-c-arrays) 0: free
  };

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
