#pragma once

/**
 * @file qbuem/tracing/trace_context.hpp
 * @brief The names of a trace and its spans, and the `traceparent` header that carries them.
 * @defgroup qbuem_tracing_trace_context TraceContext
 * @ingroup qbuem_tracing
 *
 * Follows W3C Trace Context (https://www.w3.org/TR/trace-context/).
 *
 * @code
 * auto parent = TraceContext::from_traceparent(req.header("traceparent"));
 * const TraceContext mine = parent ? parent->child_span() : TraceContext::generate();
 * call.header("traceparent", mine.to_traceparent()); // the next service is a child of mine
 * @endcode
 * @{
 */

#include <qbuem/common.hpp>
#include <qbuem/crypto/random_pool.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <string_view>
#include <system_error>

namespace qbuem::tracing {

/** @brief @p N random bytes that name something. All zero means that there is no name. */
template <size_t N>
struct TraceName {
  /// As they are sent, the first one first.
  std::array<uint8_t, N> bytes{};

  /// Is one of the bytes not 0?
  [[nodiscard]] bool is_valid() const noexcept {
    return std::ranges::any_of(bytes, [](uint8_t b) { return b != 0; });
  }
  bool operator==(const TraceName &) const = default;

  /**
   * @brief Write `2 * N` small hex digits and a NUL.
   * @param n Size of @p buf.
   * @returns Number of digits, 0 if @p buf is too small.
   */
  size_t to_chars(char *buf, size_t n) const noexcept {
    if (n < 2 * N + 1) return 0;
    for (const uint8_t b : bytes) {
      *buf++ = "0123456789abcdef"[b >> 4];
      *buf++ = "0123456789abcdef"[b & 15];
    }
    *buf = '\0';
    return 2 * N;
  }
  /// In hexadecimal, lower case.
  [[nodiscard]] std::string to_string() const {
    std::array<char, 2 * N + 1> buf; // NOLINT(cppcoreguidelines-pro-type-member-init)
    return {buf.data(), to_chars(buf.data(), buf.size())};
  }
  /** @brief Read exactly `2 * N` hex digits. @returns false if they are none. */
  [[nodiscard]] bool from_hex(std::string_view s) noexcept {
    if (s.size() != 2 * N) return false;
    const auto digit = [](char c) -> int {
      if (c >= '0' && c <= '9') return c - '0';
      if (c >= 'a' && c <= 'f') return c - 'a' + 10;
      return -1;
    };
    for (size_t i = 0; i < N; ++i) {
      const int high = digit(s[2 * i]);
      const int low = digit(s[2 * i + 1]);
      if (high < 0 || low < 0) return false;
      bytes[i] = static_cast<uint8_t>(high * 16 + low);
    }
    return true;
  }
};

/** @brief Names a trace: everything that one request causes, in all services. */
struct TraceId : TraceName<16> {
  /** @brief A new random name. @throws std::system_error if there are no random numbers. */
  static TraceId generate() {
    TraceId id;
    do crypto::pooled_random(id.bytes);
    while (!id.is_valid());
    return id;
  }
};

/** @brief Names a span: one piece of work in a trace. */
struct SpanId : TraceName<8> {
  /** @brief A new random name. @throws std::system_error if there are no random numbers. */
  static SpanId generate() {
    SpanId id;
    do crypto::pooled_random(id.bytes);
    while (!id.is_valid());
    return id;
  }
};

/** @brief What one span tells the next: the trace, itself, and whether the trace is recorded. */
struct TraceContext {
  /// The trace.
  TraceId trace_id;
  SpanId parent_span_id; ///< The span this context belongs to: the parent of those that get it.
  uint8_t flags = 1;     ///< Bit 0: the trace is recorded.

  /** @brief A new trace with its first span. */
  static TraceContext generate() { return {TraceId::generate(), SpanId::generate(), 1}; }

  /** @brief The same trace with a new span. */
  [[nodiscard]] TraceContext child_span() const { return {trace_id, SpanId::generate(), flags}; }

  /// Does the caller record this trace?
  [[nodiscard]] bool is_sampled() const noexcept { return (flags & 1) != 0; }

  /** @brief The header, e.g. `00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01`. */
  [[nodiscard]] std::string to_traceparent() const {
    std::array<char, kTraceparentSize> s; // NOLINT(cppcoreguidelines-pro-type-member-init)
    return std::string(to_traceparent(s));
  }

  /** @brief Size of the buffer for the other `to_traceparent()`: the header, and one byte more. */
  static constexpr size_t kTraceparentSize = 56;

  /** @brief The same into memory of yours. */
  [[nodiscard]] std::string_view to_traceparent(std::span<char, kTraceparentSize> s) const noexcept {
    s[2] = '-';
    s[0] = s[1] = '0';
    trace_id.to_chars(&s[3], 33);
    s[35] = '-';
    parent_span_id.to_chars(&s[36], 17);
    s[52] = '-';
    s[53] = "0123456789abcdef"[flags >> 4];
    s[54] = "0123456789abcdef"[flags & 15];
    return {s.data(), kLength};
  }

  /**
   * @brief Read a header, which may come from anyone.
   *
   * Of versions above 00 the known part is read, as the standard asks for. Only the flag for
   * recorded traces is kept: the others must not be passed on without knowing them.
   * @returns `invalid_argument` if it does not follow the standard.
   */
  [[nodiscard]] static Result<TraceContext> from_traceparent(std::string_view s) {
    const auto wrong = std::unexpected(std::make_error_code(std::errc::invalid_argument));
    TraceContext ctx;
    TraceName<1> version;
    TraceName<1> flags;
    if (s.size() < kLength || s[2] != '-' || s[35] != '-' || s[52] != '-') return wrong;
    if (!version.from_hex(s.substr(0, 2)) || version.bytes[0] == 0xFF) return wrong;
    if (s.size() > kLength && (version.bytes[0] == 0 || s[kLength] != '-')) return wrong;
    if (!ctx.trace_id.from_hex(s.substr(3, 32)) || !ctx.parent_span_id.from_hex(s.substr(36, 16)) ||
        !flags.from_hex(s.substr(53, 2)))
      return wrong;
    if (!ctx.trace_id.is_valid() || !ctx.parent_span_id.is_valid()) return wrong;
    ctx.flags = flags.bytes[0] & 1;
    return ctx;
  }

private:
  static constexpr size_t kLength = 55;
};

} // namespace qbuem::tracing

/** @} */
