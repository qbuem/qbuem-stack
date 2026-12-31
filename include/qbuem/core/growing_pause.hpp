#pragma once

/**
 * @file qbuem/core/growing_pause.hpp
 * @brief How long to wait before the next try. For the library itself.
 * @ingroup qbuem_core
 */

#include <qbuem/crypto/random.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>

namespace qbuem::detail {

/// first * 2^times, but at most `longest`, whatever the numbers are.
template <typename Rep, typename Period>
[[nodiscard]] constexpr std::chrono::duration<Rep, Period> doubled(std::chrono::duration<Rep, Period> first, int64_t times,
                                                                   std::chrono::duration<Rep, Period> longest) noexcept {
  using Time = std::chrono::duration<Rep, Period>;
  times = std::max<int64_t>(times, 0);
  if (first.count() <= 0) return Time{0};
  if (times >= 62 || first.count() > (longest.count() >> times)) return longest;
  return std::min(Time{first.count() * (Rep{1} << times)}, longest);
}

/// Pauses that become twice as long each time, up to a limit. Each is between the half and the whole of that, so that not all who
/// have lost the same server come back at the same moment.
class GrowingPause {
public:
  GrowingPause(std::chrono::nanoseconds first, std::chrono::nanoseconds longest) noexcept
      : first_(std::clamp<std::chrono::nanoseconds>(first, std::chrono::nanoseconds(0), std::chrono::hours(1))),
        longest_(std::clamp<std::chrono::nanoseconds>(longest, first_, std::chrono::hours(1))), now_(first_) {}

  /// Needs no memory, and does not fail: without random numbers it is the half.
  [[nodiscard]] std::chrono::nanoseconds next() noexcept {
    std::array<uint8_t, 2> r{};
    (void)crypto::random_fill(r);
    const auto part = static_cast<int64_t>(r[0] | unsigned{r[1]} << 8U);
    const auto half = now_ / 2;
    now_ = std::min(now_ * 2, longest_);
    return half + half / 65536 * part + half % 65536 * part / 65536;
  }
  /// It has worked: the next one is short again.
  void reset() noexcept { now_ = first_; }

private:
  std::chrono::nanoseconds first_;
  std::chrono::nanoseconds longest_;
  std::chrono::nanoseconds now_;
};

} // namespace qbuem::detail
