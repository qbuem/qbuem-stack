#pragma once

/**
 * @file qbuem/buf/inplace_function.hpp
 * @brief A function object that never allocates: what does not fit does not compile.
 * @ingroup qbuem_buf
 *
 * @code
 * inplace_function<void(int)> f = [this, handle](int fd) { resume(fd); };
 * @endcode
 *
 * It can be moved, not copied. `UniqueFunction` is the same but puts what does not fit on the heap.
 */

#include <qbuem/core/unique_function.hpp>

#include <cstddef>

namespace qbuem {

/** @tparam Capacity How large the callable may be, in bytes. */
template <typename Signature, std::size_t Capacity = 48>
using inplace_function = UniqueFunction<Signature, Capacity, false>;

} // namespace qbuem
