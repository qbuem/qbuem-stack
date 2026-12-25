#pragma once

/**
 * @file qbuem/crypto/hmac.hpp
 * @brief HMAC-SHA-256 and HMAC-SHA-512 (RFC 2104, FIPS 198-1).
 * @ingroup qbuem_crypto
 *
 * A context keeps the hash states after the key, so the key is hashed once and not
 * for every message: keep one if many messages have the same key.
 *
 * @code
 * HmacSha256 mac{key};
 * auto t1 = mac.compute(message1);
 * auto t2 = mac.compute(message2);
 *
 * bool ok = verify_hmac_sha256(key, message, tag); // compares in constant time
 * @endcode
 */

#include <array>
#include <concepts>
#include <cstdint>
#include <cstring>
#include <span>
#include <string_view>

#include <qbuem/crypto/detail.hpp>
#include <qbuem/crypto/sha256.hpp>
#include <qbuem/crypto/sha512.hpp>

namespace qbuem::crypto {

/** @brief A hash that HMAC can be built on. */
template <typename H>
concept HashContext = requires(H h, const H c, std::span<const uint8_t> s) {
  { H::kBlockSize } -> std::convertible_to<size_t>;
  { H::kDigestSize } -> std::convertible_to<size_t>;
  h.update(s);
  { c.finalize() } -> std::same_as<typename H::DigestType>;
};

/** @brief HMAC over the hash @p H for messages that come in parts. */
template <HashContext H>
class HmacContext {
public:
  /// Bytes that the hash works on at a time.
  static constexpr size_t kBlockSize = H::kBlockSize;
  /// Bytes of a tag.
  static constexpr size_t kDigestSize = H::kDigestSize;
  /// A tag.
  using DigestType = typename H::DigestType;

  /// @param key Of any length. As long as the tag, or longer, is best.
  explicit HmacContext(std::span<const uint8_t> key) noexcept {
    std::array<uint8_t, kBlockSize> pad{};
    if (key.size() > kBlockSize) {
      H h;
      h.update(key);
      DigestType d = h.finalize();
      std::memcpy(pad.data(), d.data(), d.size());
      secure_zero(d);
      secure_zero(h);
    } else if (!key.empty()) {
      std::memcpy(pad.data(), key.data(), key.size());
    }
    for (uint8_t &b : pad)
      b ^= 0x36;
    inner_key_.update(pad);
    for (uint8_t &b : pad)
      b ^= 0x36 ^ 0x5C;
    outer_key_.update(pad);
    secure_zero(pad);
    inner_ = inner_key_;
  }
  /// The same for a text.
  explicit HmacContext(std::string_view key) noexcept : HmacContext(detail::bytes(key)) {}

  /** @brief Starts a new message with the same key. */
  void reset() noexcept { inner_ = inner_key_; }

  /// The next part of the message.
  void update(std::span<const uint8_t> data) noexcept { inner_.update(data); }
  /// The same for a text.
  void update(std::string_view s) noexcept { inner_.update(s); }

  /** @brief The tag of what came so far. The context is not changed. */
  [[nodiscard]] DigestType finalize() const noexcept {
    H outer = outer_key_;
    outer.update(inner_.finalize());
    return outer.finalize();
  }

  /** @brief The tag of one message. */
  [[nodiscard]] DigestType compute(std::span<const uint8_t> msg) noexcept {
    reset();
    update(msg);
    return finalize();
  }
  /// The same for a text.
  [[nodiscard]] DigestType compute(std::string_view msg) noexcept {
    return compute(detail::bytes(msg));
  }

  /** @brief Clears the key. The context is of no use after this. */
  void wipe() noexcept { secure_zero(*this); }

  /** @brief The hash after the inner and the outer key block, for PBKDF2. */
  [[nodiscard]] const H &inner_key() const noexcept { return inner_key_; }
  /// The one after the outer key block.
  [[nodiscard]] const H &outer_key() const noexcept { return outer_key_; }

private:
  H inner_key_;
  H outer_key_;
  H inner_;
};

/** @brief HMAC-SHA-256. */
using HmacSha256 = HmacContext<Sha256Context>;
/** @brief HMAC-SHA-512. */
using HmacSha512 = HmacContext<Sha512Context>;

/** @brief The HMAC-SHA-256 tag of @p message. */
[[nodiscard]] inline Sha256Digest hmac_sha256(std::span<const uint8_t> key,
                                              std::span<const uint8_t> message) noexcept {
  HmacSha256 h{key};
  h.update(message);
  return h.finalize();
}
/// The same for texts.
[[nodiscard]] inline Sha256Digest hmac_sha256(std::string_view key,
                                              std::string_view message) noexcept {
  return hmac_sha256(detail::bytes(key), detail::bytes(message));
}

/** @brief The HMAC-SHA-512 tag of @p message. */
[[nodiscard]] inline Sha512Digest hmac_sha512(std::span<const uint8_t> key,
                                              std::span<const uint8_t> message) noexcept {
  HmacSha512 h{key};
  h.update(message);
  return h.finalize();
}
/// The same for texts.
[[nodiscard]] inline Sha512Digest hmac_sha512(std::string_view key,
                                              std::string_view message) noexcept {
  return hmac_sha512(detail::bytes(key), detail::bytes(message));
}

/** @brief Whether @p expected is the tag of @p message; compares in constant time. */
[[nodiscard]] inline bool verify_hmac_sha256(std::span<const uint8_t> key,
                                             std::span<const uint8_t> message,
                                             const Sha256Digest &expected) noexcept {
  const Sha256Digest d = hmac_sha256(key, message);
  return detail::same_bytes(d.data(), expected.data(), d.size());
}
/// The same for HMAC-SHA-512.
[[nodiscard]] inline bool verify_hmac_sha512(std::span<const uint8_t> key,
                                             std::span<const uint8_t> message,
                                             const Sha512Digest &expected) noexcept {
  const Sha512Digest d = hmac_sha512(key, message);
  return detail::same_bytes(d.data(), expected.data(), d.size());
}

} // namespace qbuem::crypto
