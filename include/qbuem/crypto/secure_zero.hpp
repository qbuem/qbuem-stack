#pragma once

/**
 * @file qbuem/crypto/secure_zero.hpp
 * @brief Clears keys and other secrets from memory.
 * @ingroup qbuem_crypto
 *
 * The compiler may leave out a `memset` of memory that is not read again. This one
 * stays. It clears the memory it is given, not copies that the compiler has kept in
 * registers or on the stack.
 */

#include <cstddef>
#include <cstring>
#include <type_traits>

namespace qbuem::crypto {

/** @brief Sets @p n bytes at @p p to zero; the compiler cannot drop it. */
inline void secure_zero(void *p, std::size_t n) noexcept {
  if (n == 0)
    return;
  std::memset(p, 0, n);
  __asm__ volatile("" : : "r"(p) : "memory");
}

/** @brief Clears the bytes of an object, such as an array that holds a key. */
template <typename T>
  requires(std::is_trivially_copyable_v<T> && !std::is_pointer_v<T>)
inline void secure_zero(T &obj) noexcept {
  secure_zero(static_cast<void *>(&obj), sizeof(T));
}

} // namespace qbuem::crypto
