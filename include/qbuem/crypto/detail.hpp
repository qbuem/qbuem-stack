#pragma once

/**
 * @file qbuem/crypto/detail.hpp
 * @brief What the crypto headers share: the result type, byte loads and stores,
 *        a comparison that takes the same time whatever it finds, and what the
 *        processor can do.
 *
 * A program is usually compiled for the oldest processor it has to run on. The
 * instructions for AES, SHA and wide vectors are therefore looked up at run time,
 * and functions that use them are compiled for them by an attribute. Where the
 * compiler may use them everywhere, as on Apple silicon, nothing is looked up.
 *
 * @ingroup qbuem_crypto
 */

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <span>
#include <string_view>
#include <system_error>

#include <qbuem/crypto/secure_zero.hpp>

#if defined(__x86_64__)
#  include <cpuid.h>
#  include <immintrin.h>
#  define QBUEM_CRYPTO_X86 1
#  define QBUEM_TARGET_SHA2 __attribute__((target("sha,sse4.1,ssse3")))
#  define QBUEM_TARGET_AES __attribute__((target("aes,pclmul,sse4.1,ssse3")))
#  define QBUEM_TARGET_SSSE3 __attribute__((target("ssse3")))
#  define QBUEM_TARGET_AVX2 __attribute__((target("avx2")))
#elif defined(__aarch64__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
#  include <arm_neon.h>
#  define QBUEM_CRYPTO_ARM 1
#  if defined(__clang__)
#    define QBUEM_TARGET_SHA2 __attribute__((target("sha2")))
#    define QBUEM_TARGET_SHA512 __attribute__((target("sha3")))
#    define QBUEM_TARGET_AES __attribute__((target("aes")))
#  else
#    define QBUEM_TARGET_SHA2 __attribute__((target("+crypto")))
#    define QBUEM_TARGET_SHA512 __attribute__((target("arch=armv8.2-a+sha3")))
#    define QBUEM_TARGET_AES __attribute__((target("+crypto")))
#  endif
#  if defined(__linux__)
#    include <sys/auxv.h>
#  endif
#endif

namespace qbuem::crypto {

/** @brief A value, or the reason why there is none. */
template <typename T>
using Result = std::expected<T, std::error_code>;

namespace detail {

[[nodiscard]] inline std::unexpected<std::error_code> fail(std::errc e) noexcept {
  return std::unexpected(std::make_error_code(e));
}

[[nodiscard]] inline std::span<const uint8_t> bytes(std::string_view s) noexcept {
  return {reinterpret_cast<const uint8_t *>(s.data()), s.size()};
}

// ─── Loads and stores ────────────────────────────────────────────────────────

template <typename T, std::endian Order>
[[nodiscard]] inline T load(const uint8_t *p) noexcept {
  T v;
  std::memcpy(&v, p, sizeof(T));
  return std::endian::native == Order ? v : std::byteswap(v);
}

template <std::endian Order, typename T>
inline void store(uint8_t *p, T v) noexcept {
  if (std::endian::native != Order)
    v = std::byteswap(v);
  std::memcpy(p, &v, sizeof(T));
}

// ─── Comparison ──────────────────────────────────────────────────────────────

/** Whether @p n bytes are the same, in a time that depends on @p n only. */
[[nodiscard]] inline bool same_bytes(const void *a, const void *b, size_t n) noexcept {
  const auto *x = static_cast<const uint8_t *>(a);
  const auto *y = static_cast<const uint8_t *>(b);
  uint64_t diff = 0;
  size_t i = 0;
  for (; i + 8 <= n; i += 8)
    diff |= load<uint64_t, std::endian::native>(x + i) ^ load<uint64_t, std::endian::native>(y + i);
  for (; i < n; ++i)
    diff |= static_cast<uint64_t>(x[i] ^ y[i]);
  // The compiler must not find out that only "zero or not" matters.
  __asm__ volatile("" : "+r"(diff));
  return diff == 0;
}

// ─── The processor ───────────────────────────────────────────────────────────

struct Cpu {
  bool aes = false;    ///< AES and carry-less multiplication
  bool sha256 = false; ///< SHA-256
  bool sha512 = false; ///< SHA-512
  bool ssse3 = false;
  bool avx2 = false;
};

[[nodiscard]] inline Cpu probe_cpu() noexcept {
  Cpu c;
#if defined(QBUEM_CRYPTO_X86)
  unsigned a = 0;
  unsigned b = 0;
  unsigned cx = 0;
  unsigned d = 0;
  if (__get_cpuid(1, &a, &b, &cx, &d) == 0)
    return c;
  c.ssse3 = (cx & (1U << 9)) != 0;
  const bool sse41 = (cx & (1U << 19)) != 0;
  c.aes = (cx & (1U << 25)) != 0 && (cx & (1U << 1)) != 0 && c.ssse3 && sse41;
  const bool osxsave = (cx & (1U << 27)) != 0;
  if (__get_cpuid_count(7, 0, &a, &b, &cx, &d) != 0) {
    c.sha256 = (b & (1U << 29)) != 0 && c.ssse3 && sse41;
    if (osxsave && (b & (1U << 5)) != 0) {
      unsigned lo = 0;
      unsigned hi = 0;
      __asm__ volatile("xgetbv" : "=a"(lo), "=d"(hi) : "c"(0));
      c.avx2 = (lo & 6U) == 6U; // the system saves the wide registers
    }
  }
#elif defined(QBUEM_CRYPTO_ARM) && defined(__linux__)
  const unsigned long hw = getauxval(AT_HWCAP);
  c.aes = (hw & (1UL << 3)) != 0 && (hw & (1UL << 4)) != 0; // AES, PMULL
  c.sha256 = (hw & (1UL << 6)) != 0;
  c.sha512 = (hw & (1UL << 21)) != 0;
#elif defined(QBUEM_CRYPTO_ARM)
#  if defined(__ARM_FEATURE_AES)
  c.aes = true;
#  endif
#  if defined(__ARM_FEATURE_SHA2)
  c.sha256 = true;
#  endif
#  if defined(__ARM_FEATURE_SHA512)
  c.sha512 = true;
#  endif
#endif
  return c;
}

[[nodiscard]] inline const Cpu &cpu() noexcept {
  static const Cpu c = probe_cpu();
  return c;
}

/** The features, without a look-up where the compiler already relies on them. */
[[nodiscard]] inline bool has_aes() noexcept {
#if defined(__ARM_FEATURE_AES) || (defined(__AES__) && defined(__PCLMUL__) && defined(__SSE4_1__))
  return true;
#else
  return cpu().aes;
#endif
}
[[nodiscard]] inline bool has_sha256() noexcept {
#if defined(__ARM_FEATURE_SHA2) || (defined(__SHA__) && defined(__SSE4_1__))
  return true;
#else
  return cpu().sha256;
#endif
}
[[nodiscard]] inline bool has_sha512() noexcept {
#if defined(__ARM_FEATURE_SHA512)
  return true;
#else
  return cpu().sha512;
#endif
}

} // namespace detail
} // namespace qbuem::crypto
