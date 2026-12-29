#pragma once

/**
 * @file qbuem/core/ring_queue.hpp
 * @brief A queue in one piece of memory that is used again and again.
 *
 * `std::deque` takes and frees a block of memory every few elements, for as long as elements go
 * through it. This one takes memory only when it holds more than ever before. Unlike with a
 * deque, references do not survive a `push_back()`. Not for several threads.
 */

#include <algorithm>
#include <cstddef>
#include <memory>
#include <type_traits>
#include <utility>

namespace qbuem::detail {

template <typename T>
class RingQueue {
  static_assert(std::is_nothrow_move_constructible_v<T> && std::is_nothrow_destructible_v<T>);

public:
  RingQueue() = default;
  RingQueue(RingQueue &&o) noexcept
      : data_(std::exchange(o.data_, nullptr)), capacity_(std::exchange(o.capacity_, 0)), first_(std::exchange(o.first_, 0)),
        size_(std::exchange(o.size_, 0)) {}
  RingQueue &operator=(RingQueue &&o) noexcept {
    if (this != &o) {
      release();
      data_ = std::exchange(o.data_, nullptr);
      capacity_ = std::exchange(o.capacity_, 0);
      first_ = std::exchange(o.first_, 0);
      size_ = std::exchange(o.size_, 0);
    }
    return *this;
  }
  RingQueue(const RingQueue &) = delete;
  RingQueue &operator=(const RingQueue &) = delete;
  ~RingQueue() { release(); }

  [[nodiscard]] size_t size() const noexcept { return size_; }
  [[nodiscard]] bool empty() const noexcept { return size_ == 0; }
  [[nodiscard]] size_t capacity() const noexcept { return capacity_; }

  /// From the front.
  [[nodiscard]] T &operator[](size_t i) noexcept { return data_[(first_ + i) & (capacity_ - 1)]; }
  [[nodiscard]] const T &operator[](size_t i) const noexcept { return data_[(first_ + i) & (capacity_ - 1)]; }
  [[nodiscard]] T &front() noexcept { return (*this)[0]; }
  [[nodiscard]] const T &front() const noexcept { return (*this)[0]; }
  [[nodiscard]] T &back() noexcept { return (*this)[size_ - 1]; }

  /// The next push_back() until there are @p n need no memory. That for a few stays even if the queue is empty in between.
  void reserve(size_t n) {
    while (capacity_ < n) grow();
  }
  void push_back(T value) {
    if (size_ == capacity_) grow();
    std::construct_at(&(*this)[size_], std::move(value));
    ++size_;
  }
  void pop_front() noexcept {
    std::destroy_at(&front());
    first_ = (first_ + 1) & (capacity_ - 1);
    --size_;
    if (size_ == 0) shrink();
  }
  void pop_back() noexcept {
    std::destroy_at(&back());
    --size_;
    if (size_ == 0) shrink();
  }
  void clear() noexcept {
    while (size_ != 0) pop_back();
  }
  /// Remove all that @p is_unwanted says; the others keep their order.
  template <typename F>
  void erase_if(F is_unwanted) {
    size_t kept = 0;
    for (size_t i = 0; i < size_; ++i) {
      if (is_unwanted(std::as_const((*this)[i]))) continue;
      if (kept != i) (*this)[kept] = std::move((*this)[i]);
      ++kept;
    }
    while (size_ > kept) pop_back();
  }

private:
  static constexpr size_t kFirst = 8;
  static constexpr size_t kKeep = size_t{64} * 1024; ///< Bytes. An empty queue gives back more than that.

  void grow() {
    const size_t capacity = std::max(kFirst, capacity_ * 2);
    T *data = std::allocator<T>().allocate(capacity);
    for (size_t i = 0; i < size_; ++i) {
      std::construct_at(data + i, std::move((*this)[i]));
      std::destroy_at(&(*this)[i]);
    }
    free();
    data_ = data;
    capacity_ = capacity;
    first_ = 0;
  }
  void shrink() noexcept {
    if (capacity_ * sizeof(T) <= kKeep || capacity_ == kFirst) [[likely]] return;
    try {
      T *const few = std::allocator<T>().allocate(kFirst);
      free();
      data_ = few;
      capacity_ = kFirst;
    } catch (const std::bad_alloc &) {} // NOLINT(bugprone-empty-catch): it keeps what it has
  }
  void free() noexcept {
    if (data_ != nullptr) std::allocator<T>().deallocate(data_, capacity_);
    data_ = nullptr;
    capacity_ = first_ = 0;
  }
  void release() noexcept {
    clear();
    free();
  }

  T *data_ = nullptr;
  size_t capacity_ = 0; ///< A power of two.
  size_t first_ = 0;
  size_t size_ = 0;
};

} // namespace qbuem::detail
