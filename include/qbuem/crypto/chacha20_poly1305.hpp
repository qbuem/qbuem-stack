#pragma once

/**
 * @file qbuem/crypto/chacha20_poly1305.hpp
 * @brief Authenticated encryption with ChaCha20-Poly1305 (RFC 8439 §2.8).
 * @ingroup qbuem_crypto
 *
 * Runs in constant time on every processor, with no special instructions. With AES
 * instructions, AES-GCM is several times as fast (`AesGcm::create()` tells).
 *
 * @warning Never use a nonce twice with the same key: it gives away the XOR of both
 *          messages and lets others forge tags. Count, or use `seal_easy()`, which
 *          takes random nonces; with those, change the key before 2^32 messages.
 */

#include <array>
#include <cstdint>
#include <span>

#include <qbuem/crypto/chacha20.hpp>
#include <qbuem/crypto/poly1305.hpp>

namespace qbuem::crypto {

/// A key: 256 random bits.
using AeadKey = ChaCha20Key;     // 32 bytes
/// Never use one twice with the same key.
using AeadNonce = ChaCha20Nonce; // 12 bytes
/// Proves that nobody has changed the message.
using AeadTag = Poly1305Tag;     // 16 bytes

namespace detail::aead {

/** The counter of the blocks is 32 bits wide and starts at 1. */
inline constexpr uint64_t kMaxBytes = ((uint64_t{1} << 32) - 1) * 64;

/** The tag; the first 32 bytes of block 0 are the key for it. */
[[nodiscard]] inline AeadTag tag(const uint8_t *block0, std::span<const uint8_t> aad,
                                 std::span<const uint8_t> ciphertext) noexcept {
  Poly1305Key key;
  std::memcpy(key.data(), block0, key.size());
  Poly1305 mac{key};
  mac.update(aad);
  mac.pad();
  mac.update(ciphertext);
  mac.pad();
  std::array<uint8_t, 16> lengths;
  store<std::endian::little>(lengths.data(), static_cast<uint64_t>(aad.size()));
  store<std::endian::little>(lengths.data() + 8, static_cast<uint64_t>(ciphertext.size()));
  mac.update(lengths);
  const AeadTag out = mac.finalize();
  secure_zero(key);
  mac.wipe();
  return out;
}

/** A message that fits into four blocks with block 0, which are made all at once. */
using Small = std::array<uint8_t, 256>;
inline constexpr size_t kSmall = 192;

inline void seal(const AeadKey &key, const AeadNonce &nonce, std::span<const uint8_t> aad,
                 const uint8_t *src, uint8_t *dst, size_t len, AeadTag &out) noexcept {
  auto in = chacha::input(key.data(), nonce.data(), 0);
  Small t{};
  if (len <= kSmall) {
    if (len != 0)
      std::memcpy(t.data() + 64, src, len);
    chacha::xor_stream(in, t.data(), t.data(), len <= 64 ? 128 : t.size());
    if (len != 0)
      std::memcpy(dst, t.data() + 64, len);
  } else {
    chacha::block(in, t.data());
    in[12] = 1;
    chacha::xor_stream(in, src, dst, len);
  }
  out = tag(t.data(), aad, {dst, len});
  secure_zero(t);
}

[[nodiscard]] inline bool open(const AeadKey &key, const AeadNonce &nonce,
                               std::span<const uint8_t> aad, const uint8_t *src, uint8_t *dst,
                               size_t len, const AeadTag &expected) noexcept {
  auto in = chacha::input(key.data(), nonce.data(), 0);
  Small t{};
  const bool small = len <= kSmall;
  if (small) {
    if (len != 0)
      std::memcpy(t.data() + 64, src, len);
    chacha::xor_stream(in, t.data(), t.data(), len <= 64 ? 128 : t.size());
  } else {
    chacha::block(in, t.data());
  }
  const AeadTag right = tag(t.data(), aad, {src, len});
  const bool ok = same_bytes(right.data(), expected.data(), right.size());
  if (ok && small && len != 0) {
    std::memcpy(dst, t.data() + 64, len);
  } else if (ok && !small) {
    in[12] = 1;
    chacha::xor_stream(in, src, dst, len);
  }
  secure_zero(t);
  return ok;
}

} // namespace detail::aead

/**
 * @brief Encrypts @p plaintext into @p ciphertext, which may be the same memory.
 * @param aad Data that is not encrypted but has to be the same for opening.
 * @returns `errc::invalid_argument` if @p ciphertext is too short, or if the message
 *          is longer than 256 GiB.
 */
[[nodiscard]] inline Result<void>
chacha20_poly1305_seal(const AeadKey &key, const AeadNonce &nonce, std::span<const uint8_t> aad,
                       std::span<const uint8_t> plaintext, std::span<uint8_t> ciphertext,
                       AeadTag &tag) noexcept {
  if (ciphertext.size() < plaintext.size() || plaintext.size() > detail::aead::kMaxBytes)
    return detail::fail(std::errc::invalid_argument);
  detail::aead::seal(key, nonce, aad, plaintext.data(), ciphertext.data(), plaintext.size(), tag);
  return {};
}

/** @brief Encrypts in place and returns the tag. */
[[nodiscard]] inline AeadTag chacha20_poly1305_seal(const AeadKey &key, const AeadNonce &nonce,
                                                    std::span<const uint8_t> aad,
                                                    std::span<uint8_t> data) noexcept {
  AeadTag tag;
  detail::aead::seal(key, nonce, aad, data.data(), data.data(), data.size(), tag);
  return tag;
}

/**
 * @brief Checks the tag, then decrypts into @p plaintext, which may be the same memory.
 * @returns `errc::bad_message` if the tag is wrong; @p plaintext is then not written.
 */
[[nodiscard]] inline Result<void>
chacha20_poly1305_open(const AeadKey &key, const AeadNonce &nonce, std::span<const uint8_t> aad,
                       std::span<const uint8_t> ciphertext, const AeadTag &tag,
                       std::span<uint8_t> plaintext) noexcept {
  if (plaintext.size() < ciphertext.size() || ciphertext.size() > detail::aead::kMaxBytes)
    return detail::fail(std::errc::invalid_argument);
  if (!detail::aead::open(key, nonce, aad, ciphertext.data(), plaintext.data(), ciphertext.size(),
                          tag))
    return detail::fail(std::errc::bad_message);
  return {};
}

/** @brief Checks the tag, then decrypts in place. */
[[nodiscard]] inline Result<void> chacha20_poly1305_open(const AeadKey &key, const AeadNonce &nonce,
                                                         std::span<const uint8_t> aad,
                                                         std::span<uint8_t> data,
                                                         const AeadTag &tag) noexcept {
  return chacha20_poly1305_open(key, nonce, aad, std::span<const uint8_t>(data), tag, data);
}

} // namespace qbuem::crypto
