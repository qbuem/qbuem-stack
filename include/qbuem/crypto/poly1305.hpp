#pragma once

/**
 * @file qbuem/crypto/poly1305.hpp
 * @brief The Poly1305 one-time authenticator (RFC 8439).
 * @ingroup qbuem_crypto
 *
 * @warning A key is for one message. Two tags with the same key give the key away.
 *          `chacha20_poly1305_seal()` makes a new one for every nonce.
 *
 * The time depends on the length of the message only.
 */

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <span>

#include <qbuem/crypto/detail.hpp>

namespace qbuem::crypto {

/// For one message only.
using Poly1305Key = std::array<uint8_t, 32>;
/// Proves that nobody has changed the message.
using Poly1305Tag = std::array<uint8_t, 16>;

namespace detail::poly {

__extension__ using u128 = unsigned __int128;

/** The number so far, h, and the two halves of the key, r and s, in 64-bit words. */
struct State {
  uint64_t h0 = 0;
  uint64_t h1 = 0;
  uint64_t h2 = 0; // a few bits
  uint64_t r0 = 0;
  uint64_t r1 = 0;
  uint64_t s0 = 0;
  uint64_t s1 = 0;
};

inline void init(State &st, const uint8_t *key) noexcept {
  st.r0 = load<uint64_t, std::endian::little>(key) & 0x0FFFFFFC0FFFFFFFULL;
  st.r1 = load<uint64_t, std::endian::little>(key + 8) & 0x0FFFFFFC0FFFFFFCULL;
  st.s0 = load<uint64_t, std::endian::little>(key + 16);
  st.s1 = load<uint64_t, std::endian::little>(key + 24);
}

/** h = (h + block + high * 2^128) * r mod 2^130 - 5, for each block; h stays below 2^131. */
inline void blocks(State &st, const uint8_t *p, size_t n, uint64_t high) noexcept {
  uint64_t h0 = st.h0;
  uint64_t h1 = st.h1;
  uint64_t h2 = st.h2;
  const uint64_t r0 = st.r0;
  const uint64_t r1 = st.r1;
  // r1 is a multiple of 4, so r1 * 2^128 is r1 / 4 * 2^130, which is r1 / 4 * 5.
  const uint64_t f1 = r1 + (r1 >> 2);
  for (; n != 0; --n, p += 16) {
    u128 t = static_cast<u128>(h0) + load<uint64_t, std::endian::little>(p);
    h0 = static_cast<uint64_t>(t);
    t = static_cast<u128>(h1) + load<uint64_t, std::endian::little>(p + 8) +
        static_cast<uint64_t>(t >> 64);
    h1 = static_cast<uint64_t>(t);
    h2 += static_cast<uint64_t>(t >> 64) + high;

    const u128 d0 = static_cast<u128>(h0) * r0 + static_cast<u128>(h1) * f1;
    u128 d1 = static_cast<u128>(h0) * r1 + static_cast<u128>(h1) * r0 + h2 * f1;
    const uint64_t d2 = h2 * r0;

    d1 += static_cast<uint64_t>(d0 >> 64);
    const uint64_t top = d2 + static_cast<uint64_t>(d1 >> 64);
    // What is above bit 130 comes back in at the bottom, times 5.
    t = static_cast<u128>(static_cast<uint64_t>(d0)) + (top >> 2) + (top & ~uint64_t{3});
    h0 = static_cast<uint64_t>(t);
    t = static_cast<u128>(static_cast<uint64_t>(d1)) + static_cast<uint64_t>(t >> 64);
    h1 = static_cast<uint64_t>(t);
    h2 = (top & 3) + static_cast<uint64_t>(t >> 64);
  }
  st.h0 = h0;
  st.h1 = h1;
  st.h2 = h2;
}

[[nodiscard]] inline Poly1305Tag finish(const State &st) noexcept {
  // g = h + 5; if that reaches 2^130, h was not below 2^130 - 5, and g is the rest.
  u128 t = static_cast<u128>(st.h0) + 5;
  const auto g0 = static_cast<uint64_t>(t);
  t = static_cast<u128>(st.h1) + static_cast<uint64_t>(t >> 64);
  const auto g1 = static_cast<uint64_t>(t);
  const uint64_t g2 = st.h2 + static_cast<uint64_t>(t >> 64);
  const uint64_t use_g = uint64_t{0} - ((g2 >> 2) != 0 ? uint64_t{1} : uint64_t{0});
  const uint64_t h0 = (st.h0 & ~use_g) | (g0 & use_g);
  const uint64_t h1 = (st.h1 & ~use_g) | (g1 & use_g);
  t = static_cast<u128>(h0) + st.s0;
  Poly1305Tag tag;
  store<std::endian::little>(tag.data(), static_cast<uint64_t>(t));
  store<std::endian::little>(tag.data() + 8, h1 + st.s1 + static_cast<uint64_t>(t >> 64));
  return tag;
}

} // namespace detail::poly

/** @brief Poly1305 over a message that comes in parts. */
class Poly1305 {
public:
  /// @param key For this message only.
  explicit Poly1305(const Poly1305Key &key) noexcept { detail::poly::init(st_, key.data()); }

  /// The next part of the message.
  void update(std::span<const uint8_t> data) noexcept {
    if (data.empty())
      return;
    const uint8_t *p = data.data();
    size_t n = data.size();
    if (held_ != 0) {
      const size_t take = std::min(n, 16 - held_);
      std::memcpy(buf_.data() + held_, p, take);
      held_ += take;
      if (held_ < 16)
        return;
      detail::poly::blocks(st_, buf_.data(), 1, 1);
      held_ = 0;
      p += take;
      n -= take;
    }
    detail::poly::blocks(st_, p, n / 16, 1);
    p += n / 16 * 16;
    n %= 16;
    if (n != 0) {
      std::memcpy(buf_.data(), p, n);
      held_ = n;
    }
  }

  /** @brief Zeros up to the next multiple of 16 bytes, as the AEAD wants them. */
  void pad() noexcept {
    if (held_ == 0)
      return;
    std::memset(buf_.data() + held_, 0, 16 - held_);
    detail::poly::blocks(st_, buf_.data(), 1, 1);
    held_ = 0;
  }

  /** @brief The tag of what came so far. The object is not changed. */
  [[nodiscard]] Poly1305Tag finalize() const noexcept {
    detail::poly::State st = st_;
    if (held_ != 0) {
      std::array<uint8_t, 16> last{};
      std::memcpy(last.data(), buf_.data(), held_);
      last[held_] = 1;
      detail::poly::blocks(st, last.data(), 1, 0);
    }
    return detail::poly::finish(st);
  }

  /** @brief Clears the key. The object is of no use after this. */
  void wipe() noexcept {
    secure_zero(st_);
    secure_zero(buf_);
  }

private:
  detail::poly::State st_;
  std::array<uint8_t, 16> buf_{};
  size_t held_ = 0;
};

/** @brief The tag of @p message. */
[[nodiscard]] inline Poly1305Tag poly1305(const Poly1305Key &key,
                                          std::span<const uint8_t> message) noexcept {
  Poly1305 mac{key};
  mac.update(message);
  return mac.finalize();
}

/** @brief Whether @p expected is the tag of @p message; compares in constant time. */
[[nodiscard]] inline bool poly1305_verify(const Poly1305Key &key, std::span<const uint8_t> message,
                                          const Poly1305Tag &expected) noexcept {
  const Poly1305Tag tag = poly1305(key, message);
  return detail::same_bytes(tag.data(), expected.data(), tag.size());
}

} // namespace qbuem::crypto
