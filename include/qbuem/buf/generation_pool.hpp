#pragma once

/**
 * @file qbuem/buf/generation_pool.hpp
 * @brief A fixed number of objects, referred to by handles that notice when the object is gone.
 * @ingroup qbuem_buf
 *
 * A handle is a slot number and the slot's generation. The generation changes whenever the slot
 * is given back, so an old handle finds nothing instead of the slot's next object.
 *
 * @code
 * GenerationPool<Session> sessions(1024);
 * auto s = sessions.emplace(user);          // {handle, ptr}, or nothing if the pool is full
 * if (Session *p = sessions.resolve(s->handle)) p->touch();
 * sessions.release(s->handle);              // destroys it; doing it twice is harmless
 * @endcode
 *
 * emplace() and release() may be called by any thread. resolve() tells whether the object lives
 * at that moment; what keeps another thread from releasing it afterwards is up to the program.
 */

#include <qbuem/common.hpp>
#include <qbuem/core/free_list.hpp>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <new>
#include <optional>
#include <stdexcept>
#include <type_traits>
#include <utility>

namespace qbuem {

/// 64 bits, can be passed around freely. One that is default constructed refers to nothing.
class GenerationHandle {
public:
  /// The number of a handle that refers to nothing.
  static constexpr uint64_t kNull = UINT64_MAX;

  GenerationHandle() noexcept = default;
  /// For the slot with that index in that generation.
  GenerationHandle(uint32_t index, uint32_t gen) noexcept : raw_(uint64_t{gen} << 32 | index) {}

  /// The number of the slot.
  [[nodiscard]] uint32_t index() const noexcept { return static_cast<uint32_t>(raw_); }
  /// Which use of the slot is meant.
  [[nodiscard]] uint32_t gen() const noexcept { return static_cast<uint32_t>(raw_ >> 32); }
  /// Does it refer to anything? The object may be gone all the same, see GenerationPool::resolve().
  [[nodiscard]] bool valid() const noexcept { return raw_ != kNull; }

  bool operator==(const GenerationHandle &) const noexcept = default;

private:
  uint64_t raw_ = kNull;
};

/// A fixed number of slots for objects, whose handles notice when the object is gone. See the top of this file.
template <typename T>
class GenerationPool {
public:
  /// A new object and its handle.
  struct AcquireResult {
    /// To find it again, or to release it.
    GenerationHandle handle;
    /// The object itself, valid until it is released.
    T *ptr;
  };

  /// @throws std::invalid_argument unless 1 <= capacity < 2^32 - 1
  explicit GenerationPool(size_t capacity) : capacity_(capacity) {
    if (capacity == 0 || capacity >= detail::FreeList<>::kNone) throw std::invalid_argument("GenerationPool: capacity");
    slots_ = std::make_unique<Slot[]>(capacity); // NOLINT(modernize-avoid-c-arrays)
    free_.fill(static_cast<uint32_t>(capacity), next_of());
  }
  /// Destroys the objects that are left.
  ~GenerationPool() {
    if constexpr (!std::is_trivially_destructible_v<T>)
      for_each_live([](GenerationHandle, T &object) { object.~T(); });
  }
  GenerationPool(const GenerationPool &) = delete;
  GenerationPool &operator=(const GenerationPool &) = delete;

  /// Construct a `T(args...)` in a free slot. Nothing if there is none.
  template <class... Args>
  [[nodiscard]] std::optional<AcquireResult> emplace(Args &&...args) {
    const uint32_t i = free_.pop(next_of());
    if (i == detail::FreeList<>::kNone) return std::nullopt;
    Slot &s = slots_[i];
    T *object = nullptr;
    if constexpr (std::is_nothrow_constructible_v<T, Args...>) {
      object = ::new (static_cast<void *>(s.storage)) T(std::forward<Args>(args)...);
    } else {
      try {
        object = ::new (static_cast<void *>(s.storage)) T(std::forward<Args>(args)...);
      } catch (...) {
        free_.push(i, next_of());
        throw;
      }
    }
    const uint32_t generation = s.generation.load(std::memory_order_relaxed) + 1; // even: in use
    s.generation.store(generation, std::memory_order_release);
    return AcquireResult{GenerationHandle{i, generation}, object};
  }

  /// emplace() without arguments.
  [[nodiscard]] std::optional<AcquireResult> acquire() { return emplace(); }

  /// Destroy the object and free its slot. Nothing happens if the handle is old or null.
  void release(GenerationHandle handle) noexcept {
    if (handle.index() >= capacity_ || (handle.gen() & 1U) != 0) return;
    Slot &s = slots_[handle.index()];
    uint32_t expected = handle.gen();
    if (!s.generation.compare_exchange_strong(expected, expected + 1, std::memory_order_acq_rel,
                                              std::memory_order_relaxed))
      return;
    object_in(s)->~T();
    free_.push(handle.index(), next_of());
  }

  /// The same as release().
  void destroy(GenerationHandle handle) noexcept { release(handle); }

  /// The object, or null if it is gone.
  [[nodiscard]] T *resolve(GenerationHandle handle) noexcept {
    if (handle.index() >= capacity_ || (handle.gen() & 1U) != 0) return nullptr;
    Slot &s = slots_[handle.index()];
    return s.generation.load(std::memory_order_acquire) == handle.gen() ? object_in(s) : nullptr;
  }

  /// Call `f(GenerationHandle, T &)` for every object, while no other thread uses the pool.
  template <class F>
  void for_each_live(F &&f) {
    for (size_t i = 0; i < capacity_; ++i) {
      const uint32_t generation = slots_[i].generation.load(std::memory_order_acquire);
      if ((generation & 1U) == 0) f(GenerationHandle{static_cast<uint32_t>(i), generation}, *object_in(slots_[i]));
    }
  }

  /// Slots in total.
  [[nodiscard]] size_t capacity() const noexcept { return capacity_; }

private:
  struct Slot {
    alignas(T) std::byte storage[sizeof(T)]; // NOLINT(modernize-avoid-c-arrays)
    std::atomic<uint32_t> generation{1};     // odd: free
    std::atomic<uint32_t> next{detail::FreeList<>::kNone};
  };

  static T *object_in(Slot &s) noexcept { return std::launder(reinterpret_cast<T *>(s.storage)); }
  auto next_of() noexcept {
    return [this](uint32_t i) -> std::atomic<uint32_t> & { return slots_[i].next; };
  }

  size_t capacity_;
  std::unique_ptr<Slot[]> slots_; // NOLINT(modernize-avoid-c-arrays)
  detail::FreeList<> free_;
};

} // namespace qbuem
