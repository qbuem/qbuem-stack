#pragma once

/**
 * @file qbuem/crypto/random_pool.hpp
 * @brief Random numbers in small portions, for ids, sampling and jitter.
 * @ingroup qbuem_crypto
 *
 * The bytes come from the kernel, 512 at a time and per thread, so most calls copy a few
 * bytes. They cannot be guessed, which is right for identifiers. For keys use
 * `crypto::random_fill()`: bytes that wait here for their use could be read from memory,
 * and a child made with `fork()` would hand out the same ones as its parent.
 */

#include <array>
#include <cstdint>
#include <cstring>
#include <span>
#include <system_error>

#include <qbuem/crypto/random.hpp>

namespace qbuem::crypto {

/** @brief Fill @p out from the pool of this thread. @throws std::system_error without a source. */
inline void pooled_random(std::span<uint8_t> out) {
  struct Pool {
    std::array<uint8_t, 512> bytes{};
    size_t used = 512;
  };
  thread_local Pool pool;
  if (pool.bytes.size() - pool.used < out.size()) {
    if (out.size() > pool.bytes.size()) {
      if (auto r = random_fill(out); !r) throw std::system_error(r.error(), "pooled_random");
      return;
    }
    if (auto r = random_fill(pool.bytes); !r) throw std::system_error(r.error(), "pooled_random");
    pool.used = 0;
  }
  std::memcpy(out.data(), pool.bytes.data() + pool.used, out.size());
  pool.used += out.size();
}

/** @brief A random number of 64 bits from the pool. */
[[nodiscard]] inline uint64_t pooled_random_u64() {
  std::array<uint8_t, 8> raw; // NOLINT(cppcoreguidelines-pro-type-member-init)
  pooled_random(raw);
  uint64_t v = 0;
  std::memcpy(&v, raw.data(), raw.size());
  return v;
}

/** @brief A random number from 0 to @p limit, both possible. Its bias is below 2^-32 for limits below 2^32. */
[[nodiscard]] inline uint64_t pooled_random_up_to(uint64_t limit) {
  const uint64_t v = pooled_random_u64();
  return limit == UINT64_MAX ? v : v % (limit + 1);
}

} // namespace qbuem::crypto
