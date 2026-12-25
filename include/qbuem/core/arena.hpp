#pragma once

/**
 * @file qbuem/core/arena.hpp
 * @brief Memory for many objects that end together, and for many of the same size.
 * @defgroup qbuem_memory Memory
 * @ingroup qbuem_core
 *
 * Neither class may be used by several threads at once.
 * @{
 */

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <new>
#include <utility>
#include <vector>

namespace qbuem {

/**
 * @brief Hands out memory by moving a pointer. All of it is given back at once with reset().
 *
 * Destructors of objects placed in it are not called.
 */
class Arena {
public:
  /// @param initial_size Bytes of the first block, and of the others, at least 64.
  explicit Arena(size_t initial_size = 64 * 1024) : block_size_(std::max<size_t>(initial_size, 64)) {
    add_block(block_size_);
  }
  ~Arena() = default;
  Arena(const Arena &) = delete;
  Arena &operator=(const Arena &) = delete;
  /// The other one is empty afterwards and can still be used.
  Arena(Arena &&o) noexcept { take(o); }
  Arena &operator=(Arena &&o) noexcept {
    if (this != &o) take(o);
    return *this;
  }

  /**
   * @param alignment A power of two.
   * @throws std::bad_alloc
   */
  [[nodiscard]] void *allocate(size_t size, size_t alignment = alignof(std::max_align_t)) {
    for (;;) {
      const size_t padding = -reinterpret_cast<uintptr_t>(next_) & (alignment - 1);
      const auto left = static_cast<size_t>(end_ - next_);
      if (padding <= left && size <= left - padding) [[likely]] {
        std::byte *p = next_ + padding;
        next_ = p + size;
        return p;
      }
      next_block(size, alignment);
    }
  }

  /// Start again. The blocks are kept.
  void reset() noexcept {
    if (!blocks_.empty()) use_block(0);
  }

  /// Blocks that it has got from the system and keeps.
  [[nodiscard]] size_t block_count() const noexcept { return blocks_.size(); }

private:
  struct Block {
    std::unique_ptr<std::byte[]> memory; // NOLINT(modernize-avoid-c-arrays)
    size_t size = 0;
  };

  void take(Arena &o) noexcept {
    blocks_ = std::exchange(o.blocks_, {});
    block_size_ = o.block_size_;
    current_ = std::exchange(o.current_, 0);
    next_ = std::exchange(o.next_, nullptr);
    end_ = std::exchange(o.end_, nullptr);
  }

  [[gnu::noinline]] void next_block(size_t size, size_t alignment) {
    if (size > SIZE_MAX / 4 || alignment > SIZE_MAX / 4) throw std::bad_alloc{};
    const size_t need = size + alignment - 1;
    for (size_t i = current_ + 1; i < blocks_.size(); ++i)
      if (blocks_[i].size >= need) return use_block(i);
    add_block(std::max(need, block_size_));
  }

  void add_block(size_t size) {
    blocks_.push_back({std::make_unique_for_overwrite<std::byte[]>(size), size}); // NOLINT(modernize-avoid-c-arrays)
    use_block(blocks_.size() - 1);
  }

  void use_block(size_t i) noexcept {
    current_ = i;
    next_ = blocks_[i].memory.get();
    end_ = next_ + blocks_[i].size;
  }

  std::vector<Block> blocks_;
  size_t block_size_ = 0;
  size_t current_ = 0;
  std::byte *next_ = nullptr;
  std::byte *end_ = nullptr;
};

/**
 * @brief A fixed number of slots of one size. A free slot holds the pointer to the next.
 */
template <size_t ObjectSize, size_t Alignment = alignof(std::max_align_t)>
class FixedPoolResource {
  static_assert(Alignment != 0 && (Alignment & (Alignment - 1)) == 0, "a power of two");
  static constexpr size_t kAlign = std::max(Alignment, alignof(void *));
  static constexpr size_t kSlotSize = (std::max(ObjectSize, sizeof(void *)) + kAlign - 1) & ~(kAlign - 1);

public:
  /// @param capacity Slots. All the memory is taken here. @throws std::bad_alloc
  explicit FixedPoolResource(size_t capacity) : capacity_(capacity) {
    if (capacity > SIZE_MAX / kSlotSize) throw std::bad_alloc{};
    storage_.reset(static_cast<std::byte *>(::operator new[](kSlotSize * capacity, std::align_val_t{kAlign})));
    for (size_t i = capacity; i-- > 0;) free_ = ::new (storage_.get() + i * kSlotSize) Free{free_};
  }
  ~FixedPoolResource() = default;
  FixedPoolResource(const FixedPoolResource &) = delete;
  FixedPoolResource &operator=(const FixedPoolResource &) = delete;
  /// The other one has no slots afterwards.
  FixedPoolResource(FixedPoolResource &&o) noexcept { take(o); }
  FixedPoolResource &operator=(FixedPoolResource &&o) noexcept {
    if (this != &o) take(o);
    return *this;
  }

  /// Null if all are in use.
  [[nodiscard]] void *allocate() noexcept {
    if (free_ == nullptr) [[unlikely]] return nullptr;
    ++used_;
    return std::exchange(free_, free_->next);
  }

  /// Give a slot back. Null is ignored.
  void deallocate(void *p) noexcept {
    if (p == nullptr) return;
    free_ = ::new (p) Free{free_};
    --used_;
  }

  /// Slots in total.
  [[nodiscard]] size_t capacity() const noexcept { return capacity_; }
  /// Slots given out.
  [[nodiscard]] size_t used() const noexcept { return used_; }
  /// Slots left.
  [[nodiscard]] size_t available() const noexcept { return capacity_ - used_; }

private:
  struct Free {
    Free *next;
  };
  struct Delete {
    void operator()(std::byte *p) const noexcept { ::operator delete[](p, std::align_val_t{kAlign}); }
  };

  void take(FixedPoolResource &o) noexcept {
    capacity_ = std::exchange(o.capacity_, 0);
    used_ = std::exchange(o.used_, 0);
    free_ = std::exchange(o.free_, nullptr);
    storage_ = std::move(o.storage_);
  }

  size_t capacity_ = 0;
  size_t used_ = 0;
  Free *free_ = nullptr;
  std::unique_ptr<std::byte[], Delete> storage_; // NOLINT(modernize-avoid-c-arrays)
};

} // namespace qbuem

/** @} */
