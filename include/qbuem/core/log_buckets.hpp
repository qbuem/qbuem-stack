#pragma once

/**
 * @file qbuem/core/log_buckets.hpp
 * @brief The buckets of a histogram that knows every value to an eighth.
 * @ingroup qbuem_core
 *
 * Eight buckets for each doubling, from 0 to 2^33: in nanoseconds that is up to 8.6 seconds.
 */

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>

namespace qbuem::detail {

struct LogBuckets {
  static constexpr unsigned kEnd = 33;
  static constexpr size_t kCount = (kEnd - 2) * 8 + 1; ///< The last is for everything from 2^33 on.

  [[nodiscard]] static constexpr size_t of(uint64_t v) noexcept {
    if (v < 8) return static_cast<size_t>(v);
    const auto top = static_cast<unsigned>(std::bit_width(v)) - 1;
    if (top >= kEnd) return kCount - 1;
    return (top - 2) * size_t{8} + static_cast<size_t>((v >> (top - 3)) & 7U);
  }
  /// The largest value in the bucket.
  [[nodiscard]] static constexpr uint64_t upper(size_t i) noexcept {
    if (i < 8) return i;
    if (i >= kCount - 1) return UINT64_MAX;
    return ((uint64_t{9} + i % 8) << (i / 8 - 1)) - 1;
  }

  /**
   * @brief The upper end of the bucket with the value that a share of `p` (0 to 1) does not exceed.
   * @param counts One number per bucket, as many as `kCount`.
   * @returns At most an eighth more than the value. 0 without any.
   */
  template <typename Counts>
  [[nodiscard]] static uint64_t percentile(const Counts &counts, double p) noexcept {
    uint64_t total = 0;
    for (size_t i = 0; i < kCount; ++i) total += counts[i];
    if (total == 0) return 0;
    const auto rank = std::max<uint64_t>(static_cast<uint64_t>(std::ceil(static_cast<double>(total) * p)), 1);
    uint64_t seen = 0;
    for (size_t i = 0; i < kCount; ++i)
      if ((seen += counts[i]) >= rank) return upper(i);
    return UINT64_MAX;
  }
};

} // namespace qbuem::detail
