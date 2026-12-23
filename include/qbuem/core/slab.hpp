#pragma once

/**
 * @file qbuem/core/slab.hpp
 * @brief Objects addressed by index, in chunks that never move.
 * @ingroup qbuem_memory
 */

#include <cstddef>
#include <cstdint>
#include <memory>
#include <new>
#include <vector>

namespace qbuem::detail {

/**
 * @brief Grows one chunk at a time and reuses freed entries, oldest first.
 *
 * Every entry has a generation that changes when it is freed. An (index, generation)
 * pair therefore stops matching once its object is gone, even if the entry is used again.
 * Not thread-safe.
 */
template <typename T, size_t ChunkSize = 64>
class Slab {
  static_assert((ChunkSize & (ChunkSize - 1)) == 0, "ChunkSize must be a power of two");

public:
  static constexpr uint32_t kNone = 0xFFFFFFFFU;

  /// @returns The index of a value-initialized object, or kNone if there is no memory.
  [[nodiscard]] uint32_t allocate(uint32_t limit = kNone) noexcept {
    if (free_head_ == kNone && !grow(limit)) return kNone;
    const uint32_t i = free_head_;
    Entry &e = entry(i);
    free_head_ = e.next_free;
    if (free_head_ == kNone) free_tail_ = kNone;
    e.used = true;
    ++size_;
    return i;
  }

  void free(uint32_t i) noexcept {
    Entry &e = entry(i);
    e.value = T{};
    e.used = false;
    ++e.generation;
    e.next_free = kNone;
    if (free_tail_ == kNone) free_head_ = i;
    else entry(free_tail_).next_free = i;
    free_tail_ = i;
    --size_;
  }

  [[nodiscard]] T &operator[](uint32_t i) noexcept { return entry(i).value; }
  [[nodiscard]] const T &operator[](uint32_t i) const noexcept { return entry(i).value; }
  [[nodiscard]] uint32_t generation(uint32_t i) const noexcept { return entry(i).generation; }
  [[nodiscard]] bool used(uint32_t i) const noexcept { return i < capacity() && entry(i).used; }
  [[nodiscard]] size_t size() const noexcept { return size_; }
  [[nodiscard]] size_t capacity() const noexcept { return chunks_.size() * ChunkSize; }

private:
  struct Entry {
    T value{};
    uint32_t generation = 1;
    uint32_t next_free = kNone;
    bool used = false;
  };

  Entry &entry(uint32_t i) noexcept { return chunks_[i / ChunkSize][i % ChunkSize]; }
  [[nodiscard]] const Entry &entry(uint32_t i) const noexcept { return chunks_[i / ChunkSize][i % ChunkSize]; }

  bool grow(uint32_t limit) noexcept {
    const size_t first = capacity();
    if (first + ChunkSize > limit) return false;
    try {
      chunks_.push_back(std::make_unique<Entry[]>(ChunkSize)); // NOLINT(modernize-avoid-c-arrays)
    } catch (const std::bad_alloc &) {
      return false;
    }
    for (size_t k = 0; k + 1 < ChunkSize; ++k)
      chunks_.back()[k].next_free = static_cast<uint32_t>(first + k + 1);
    free_head_ = static_cast<uint32_t>(first);
    free_tail_ = static_cast<uint32_t>(first + ChunkSize - 1);
    return true;
  }

  std::vector<std::unique_ptr<Entry[]>> chunks_; // NOLINT(modernize-avoid-c-arrays)
  uint32_t free_head_ = kNone;
  uint32_t free_tail_ = kNone;
  size_t size_ = 0;
};

} // namespace qbuem::detail
