#pragma once

/**
 * @file qbuem/core/recycler.hpp
 * @brief Memory for small things that come and go all the time: coroutines, shared states.
 *
 * Each thread keeps some of what it gives back, by size, and takes from that first. No locks. A
 * block may be given back in another thread than the one that took it. What a thread keeps is
 * limited (`kKeptPerSize`, `kKeptBytes`) and is freed when the thread ends.
 *
 * With AddressSanitizer and ThreadSanitizer, or `QBUEM_NO_RECYCLER`, `recycled_new()` is
 * `operator new`, so that they see every use after the end.
 */

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <new>
#include <type_traits>
#include <utility>

#if !defined(QBUEM_NO_RECYCLER)
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
#define QBUEM_NO_RECYCLER 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer) || __has_feature(memory_sanitizer)
#define QBUEM_NO_RECYCLER 1
#endif
#endif
#endif

namespace qbuem::detail {

/// One per thread. Trivially destructible, so that it can be used until the very end of the thread.
class Recycler {
public:
  static constexpr size_t kStep = 64;
  static constexpr size_t kLargest = 2048;
  static constexpr uint32_t kKeptPerSize = 64;
  static constexpr size_t kKeptBytes = size_t{128} * 1024;

  constexpr Recycler() = default;

  void *take(size_t n) {
    if (n - 1 >= kLargest) return ::operator new(n); // 0 as well
    Kept &k = kept_[(n - 1) / kStep];
    if (k.first == nullptr) return ::operator new(rounded(n));
    Block *b = pop(k);
    --k.count;
    bytes_ -= rounded(n);
    return b;
  }
  /// @returns False if it does not keep it. @param n As in take().
  bool keep(void *p, size_t n) noexcept {
    if (n - 1 >= kLargest || is_over_) return false;
    Kept &k = kept_[(n - 1) / kStep];
    if (k.count == kKeptPerSize || bytes_ + rounded(n) > kKeptBytes) return false;
    k.first = ::new (p) Block{k.first};
    ++k.count;
    bytes_ += rounded(n);
    return true;
  }
  /// Free everything, and keep nothing from now on.
  void end() noexcept {
    is_over_ = true;
    for (Kept &k : kept_) {
      while (k.first != nullptr) ::operator delete(pop(k));
      k.count = 0;
    }
    bytes_ = 0;
  }
  [[nodiscard]] size_t bytes() const noexcept { return bytes_; }

private:
  struct Block {
    Block *next;
  };
  struct Kept {
    Block *first = nullptr;
    uint32_t count = 0;
  };
  static constexpr size_t rounded(size_t n) noexcept { return (n + kStep - 1) / kStep * kStep; }
  static Block *pop(Kept &k) noexcept {
    Block *b = k.first;
    k.first = b->next;
    return b;
  }

  std::array<Kept, kLargest / kStep> kept_{};
  size_t bytes_ = 0;
  bool is_over_ = false;
};

struct ThreadRecycler {
  static inline constinit thread_local Recycler memory{};
  static inline constinit thread_local bool will_end = false;
  struct AtEnd {
    AtEnd() = default;
    AtEnd(const AtEnd &) = delete;
    AtEnd &operator=(const AtEnd &) = delete;
    ~AtEnd() { memory.end(); }
  };
  [[gnu::noinline]] static void remember_the_end() {
    will_end = true;
    static thread_local const AtEnd at_end;
    (void)at_end;
  }
};

// Not inline: a coroutine may be in another thread after a co_await, and the compiler must not use
// the address of a thread's memory that it had before.
[[gnu::noinline]] inline void *recycled_new(size_t n) {
#ifdef QBUEM_NO_RECYCLER
  return ::operator new(n);
#else
  return ThreadRecycler::memory.take(n);
#endif
}
/// @param n As in `recycled_new()`.
[[gnu::noinline]] inline void recycled_delete(void *p, [[maybe_unused]] size_t n) noexcept {
#ifndef QBUEM_NO_RECYCLER
  if (!ThreadRecycler::will_end) [[unlikely]] ThreadRecycler::remember_the_end();
  if (ThreadRecycler::memory.keep(p, n)) return;
#endif
  ::operator delete(p);
}

/// For `std::allocate_shared()`.
template <typename T>
struct RecyclingAllocator {
  static_assert(alignof(T) <= __STDCPP_DEFAULT_NEW_ALIGNMENT__);
  using value_type = T;
  RecyclingAllocator() = default;
  template <typename U>
  RecyclingAllocator(const RecyclingAllocator<U> & /*other*/) noexcept {} // NOLINT(google-explicit-constructor)
  T *allocate(size_t n) { return static_cast<T *>(recycled_new(n * sizeof(T))); }
  void deallocate(T *p, size_t n) noexcept { recycled_delete(p, n * sizeof(T)); }
  template <typename U>
  bool operator==(const RecyclingAllocator<U> & /*other*/) const noexcept { return true; }
};

/// As `std::make_shared()`, for what comes and goes with every message.
template <typename T, typename... Args>
[[nodiscard]] std::shared_ptr<T> recycled_shared(Args &&...args) {
  return std::allocate_shared<T>(RecyclingAllocator<std::remove_const_t<T>>(), std::forward<Args>(args)...);
}

/// A base for classes that are made with `new`, or `std::make_unique()`, for every message.
struct Recycled {
  static void *operator new(size_t n) { return recycled_new(n); }
  static void operator delete(void *p, size_t n) noexcept { recycled_delete(p, n); }
};

} // namespace qbuem::detail
