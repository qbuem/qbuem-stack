#pragma once

/**
 * @file qbuem/crypto.hpp
 * @brief Small helpers for tokens: random bytes, CSRF tokens, safe comparison.
 * @defgroup qbuem_crypto Cryptography
 *
 * The algorithms themselves are in `qbuem/crypto/`; `qbuem/crypto/crypto.hpp` has
 * all of them.
 */

#include <array>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <string_view>

#include <qbuem/crypto/base64.hpp>
#include <qbuem/crypto/detail.hpp>
#include <qbuem/crypto/random.hpp>

namespace qbuem {

/**
 * @brief Whether two strings are the same, for secrets such as tokens and tags.
 *
 * The time depends on the lengths, not on where the strings differ, so it does not
 * help in guessing one character after the other. That lengths differ can be seen.
 */
[[nodiscard]] inline bool constant_time_equal(std::string_view a, std::string_view b) noexcept {
  return a.size() == b.size() && crypto::detail::same_bytes(a.data(), b.data(), a.size());
}

/** @brief Fills @p buf with random bytes. @throws std::system_error if it cannot. */
inline void random_fill(void *buf, size_t len) {
  if (auto r = crypto::random_fill({static_cast<uint8_t *>(buf), len}); !r)
    throw std::system_error(r.error(), "random_fill");
}

/** @brief @p n random bytes. @throws std::system_error if there are none. */
[[nodiscard]] inline std::string random_bytes(size_t n) {
  std::string out(n, '\0');
  random_fill(out.data(), n);
  return out;
}

/**
 * @brief A random token of at least @p bits bits in Base64url: 22 characters for 128.
 * @throws std::system_error if there are no random bytes.
 */
[[nodiscard]] inline std::string csrf_token(size_t bits = 128) {
  return crypto::base64url_encode(std::string_view(random_bytes((bits + 7) / 8)));
}

} // namespace qbuem
