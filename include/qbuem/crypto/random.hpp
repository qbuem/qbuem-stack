#pragma once

/**
 * @file qbuem/crypto/random.hpp
 * @brief Random bytes for keys, nonces and tokens.
 * @ingroup qbuem_crypto
 *
 * They come from the kernel: `getrandom(2)` on Linux, `arc4random_buf(3)` on macOS
 * and the BSDs. It mixes in what the processor offers (RDRAND, RNDR), so there is
 * nothing to gain from asking the processor directly. A call costs some 200 ns.
 *
 * @code
 * auto key = random_bytes<32>();
 * if (!key) return key.error();
 * @endcode
 */

#include <array>
#include <cerrno>
#include <cstdint>
#include <span>
#include <system_error>

#include <qbuem/crypto/detail.hpp>

#if defined(__linux__)
#  include <sys/random.h>
#else
#  include <cstdlib>
#endif

namespace qbuem::crypto {

/** @brief Fills @p buf. An error means that the kernel has no such call. */
[[nodiscard]] inline Result<void> random_fill(std::span<uint8_t> buf) noexcept {
#if defined(__linux__)
  while (!buf.empty()) {
    const ssize_t n = ::getrandom(buf.data(), buf.size(), 0);
    if (n < 0) {
      if (errno == EINTR)
        continue;
      return std::unexpected(std::error_code(errno, std::system_category()));
    }
    buf = buf.subspan(static_cast<size_t>(n));
  }
#else
  ::arc4random_buf(buf.data(), buf.size());
#endif
  return {};
}

/** @brief @p N random bytes. */
template <size_t N>
[[nodiscard]] inline Result<std::array<uint8_t, N>> random_bytes() noexcept {
  std::array<uint8_t, N> out;
  if (auto r = random_fill(out); !r)
    return std::unexpected(r.error());
  return out;
}

} // namespace qbuem::crypto
