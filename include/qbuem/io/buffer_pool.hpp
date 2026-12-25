#pragma once

/**
 * @file qbuem/io/buffer_pool.hpp
 * @brief A fixed number of buffers of one size, for any number of threads.
 * @ingroup qbuem_io_buffers
 *
 * Taking and returning a buffer is one compare-and-swap; neither allocates or blocks. A thread gets
 * the buffer that it has returned last, if there is one.
 */

#include <qbuem/common.hpp>
#include <qbuem/core/free_list.hpp>

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace qbuem {

/**
 * All buffers are part of the object: do not put a large pool on the stack.
 */
template <size_t BufSize, size_t Count>
class BufferPool {
  static_assert(Count < detail::FreeList<>::kNone);

public:
  /// One buffer of the pool.
  struct Buffer {
    /// The bytes. They are not cleared.
    alignas(64) std::byte data[BufSize]; // NOLINT(modernize-avoid-c-arrays)
    /// Where it belongs to.
    BufferPool *pool = nullptr;

    /// Give it back. It must not be used afterwards.
    void release() noexcept { pool->return_buffer(this); }

  private:
    friend class BufferPool;
    std::atomic<uint32_t> next_{detail::FreeList<>::kNone};
  };

  BufferPool() noexcept {
    for (Buffer &b : storage_) b.pool = this;
    free_.fill(static_cast<uint32_t>(Count), next_of());
  }
  BufferPool(const BufferPool &) = delete;
  BufferPool &operator=(const BufferPool &) = delete;

  /// Null if all are in use. The content is whatever was there before.
  [[nodiscard]] Buffer *acquire() noexcept {
    const uint32_t i = free_.pop(next_of());
    return i == detail::FreeList<>::kNone ? nullptr : &storage_[i];
  }

  /// @param buf From acquire() of this pool, and not returned yet.
  void return_buffer(Buffer *buf) noexcept {
    free_.push(static_cast<uint32_t>(buf - storage_), next_of());
  }

  /// Of interest for statistics only: other threads may be changing it.
  [[nodiscard]] size_t available() const noexcept { return free_.size(); }

private:
  auto next_of() noexcept {
    return [this](uint32_t i) -> std::atomic<uint32_t> & { return storage_[i].next_; };
  }

  Buffer storage_[Count]; // NOLINT(modernize-avoid-c-arrays)
  detail::FreeList<true> free_;
};

} // namespace qbuem
