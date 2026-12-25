#pragma once

/**
 * @file qbuem/core/unique_function.hpp
 * @brief Move-only callable that keeps small targets inline.
 * @ingroup qbuem_core
 */

#include <cstddef>
#include <functional>
#include <new>
#include <type_traits>
#include <utility>

namespace qbuem {

template <typename Signature, std::size_t Inline = 32, bool Heap = true>
class UniqueFunction;

/**
 * @brief Like `std::function`, but move-only and with a guaranteed inline size.
 *
 * A target of up to `Inline` bytes is stored in the object and never allocates: a coroutine
 * handle with a pointer or two, a `shared_ptr`, a `std::function`. A larger one goes to the
 * heap. `inplace_function` refuses to compile in that case; use it where that is what you want.
 */
template <typename R, typename... Args, std::size_t Inline, bool Heap>
class UniqueFunction<R(Args...), Inline, Heap> {
  template <typename F>
  static constexpr bool kInline = sizeof(F) <= Inline && alignof(F) <= alignof(std::max_align_t) &&
                                  std::is_nothrow_move_constructible_v<F>;

public:
  UniqueFunction() noexcept = default;
  /// No function.
  UniqueFunction(std::nullptr_t) noexcept {} // NOLINT(google-explicit-constructor)

  /** @brief Wrap a callable. An empty `std::function` or null pointer gives an empty object. */
  template <typename F, typename D = std::decay_t<F>>
    requires(!std::is_same_v<D, UniqueFunction> && std::is_invocable_r_v<R, D &, Args...>)
  UniqueFunction(F &&f) noexcept(kInline<D> && std::is_nothrow_constructible_v<D, F>) { // NOLINT(google-explicit-constructor)
    static_assert(Heap || kInline<D>, "too large for this function object, or its move constructor may throw");
    if constexpr (requires(const D &d) { d == nullptr; }) {
      if (f == nullptr) return;
    }
    if constexpr (kInline<D>) ::new (static_cast<void *>(buf_)) D(std::forward<F>(f));
    else ::new (static_cast<void *>(buf_)) D *(new D(std::forward<F>(f)));
    ops_ = &kOps<D>;
  }

  UniqueFunction(UniqueFunction &&o) noexcept { take(o); }
  UniqueFunction &operator=(UniqueFunction &&o) noexcept {
    if (this != &o) {
      reset();
      take(o);
    }
    return *this;
  }
  UniqueFunction(const UniqueFunction &) = delete;
  UniqueFunction &operator=(const UniqueFunction &) = delete;
  ~UniqueFunction() { reset(); }

  /// Is there a function?
  [[nodiscard]] explicit operator bool() const noexcept { return ops_ != nullptr; }

  /** @pre The object is not empty. */
  R operator()(Args... args) { return ops_->call(buf_, std::forward<Args>(args)...); }

  /// Destroy the function.
  void reset() noexcept {
    if (const Ops *ops = std::exchange(ops_, nullptr)) ops->destroy(buf_);
  }

private:
  struct Ops {
    R (*call)(void *, Args &&...);
    void (*move)(void *to, void *from) noexcept;
    void (*destroy)(void *) noexcept;
  };

  template <typename D>
  static D &target(void *p) noexcept {
    if constexpr (kInline<D>) return *std::launder(static_cast<D *>(p));
    else return **std::launder(static_cast<D **>(p));
  }

  template <typename D>
  static constexpr Ops kOps{
      [](void *p, Args &&...args) -> R {
        if constexpr (std::is_void_v<R>) std::invoke(target<D>(p), std::forward<Args>(args)...);
        else return std::invoke(target<D>(p), std::forward<Args>(args)...);
      },
      [](void *to, void *from) noexcept {
        if constexpr (kInline<D>) {
          ::new (to) D(std::move(target<D>(from)));
          target<D>(from).~D();
        } else {
          ::new (to) D *(&target<D>(from));
        }
      },
      [](void *p) noexcept {
        if constexpr (kInline<D>) target<D>(p).~D();
        else delete &target<D>(p);
      }};

  void take(UniqueFunction &o) noexcept {
    if (o.ops_ != nullptr) {
      o.ops_->move(buf_, o.buf_);
      ops_ = std::exchange(o.ops_, nullptr);
    }
  }

  alignas(std::max_align_t) std::byte buf_[Inline]; // NOLINT(modernize-avoid-c-arrays)
  const Ops *ops_ = nullptr;
};

} // namespace qbuem
