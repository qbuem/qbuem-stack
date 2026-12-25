#pragma once

/**
 * @file qbuem/crypto/siphash.hpp
 * @brief SipHash-2-4: a short hash that nobody can predict without the key.
 * @ingroup qbuem_crypto
 *
 * For tables whose keys come from strangers, and for short cookies. It has 64 bits, which is
 * too few to sign anything with: use HMAC for that.
 */

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

#include <qbuem/crypto/detail.hpp>

namespace qbuem::crypto {

/// 128 random bits.
using SipKey = std::array<uint64_t, 2>;

/// SipHash-2-4: a hash for tables with keys from strangers, who cannot aim at collisions without knowing @p key.
[[nodiscard]] inline uint64_t siphash(const SipKey &key, std::span<const uint8_t> data) noexcept {
  uint64_t a = key[0] ^ 0x736f6d6570736575ULL;
  uint64_t b = key[1] ^ 0x646f72616e646f6dULL;
  uint64_t c = key[0] ^ 0x6c7967656e657261ULL;
  uint64_t d = key[1] ^ 0x7465646279746573ULL;
  const auto rounds = [&](int n) {
    while (n-- != 0) {
      a += b, b = std::rotl(b, 13), b ^= a, a = std::rotl(a, 32);
      c += d, d = std::rotl(d, 16), d ^= c;
      a += d, d = std::rotl(d, 21), d ^= a;
      c += b, b = std::rotl(b, 17), b ^= c, c = std::rotl(c, 32);
    }
  };
  const auto add = [&](uint64_t word) {
    d ^= word;
    rounds(2);
    a ^= word;
  };
  const uint8_t *p = data.data();
  size_t n = data.size();
  for (; n >= 8; n -= 8, p += 8)
    add(detail::load<uint64_t, std::endian::little>(p));
  uint64_t last = static_cast<uint64_t>(data.size()) << 56;
  for (size_t i = 0; i < n; ++i)
    last |= static_cast<uint64_t>(p[i]) << (8 * i);
  add(last);
  c ^= 0xFF;
  rounds(4);
  return a ^ b ^ c ^ d;
}
/// The same for bytes of the other type.
[[nodiscard]] inline uint64_t siphash(const SipKey &key, std::span<const std::byte> data) noexcept {
  return siphash(key, std::span(reinterpret_cast<const uint8_t *>(data.data()), data.size()));
}
/// The same for a text.
[[nodiscard]] inline uint64_t siphash(const SipKey &key, std::string_view s) noexcept {
  return siphash(key, detail::bytes(s));
}

} // namespace qbuem::crypto
