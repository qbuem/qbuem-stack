#pragma once

/**
 * @file qbuem/server/websocket_handler.hpp
 * @brief RFC 6455 WebSocket handler — HTTP/1.1 upgrade handshake and frame processing
 * @defgroup qbuem_websocket_handler WebSocket Handler
 * @ingroup qbuem_server
 *
 * This header provides the core implementation of the RFC 6455 WebSocket protocol.
 *
 * ### Key features
 * - **HTTP/1.1 upgrade handshake**: Generates `101 Switching Protocols` response.
 * - **`Sec-WebSocket-Accept` computation**: SHA-1 + Base64 key derivation per RFC 6455 §4.2.2.
 * - **Frame encoding/decoding**: Variable-length payload, masking support (RFC 6455 §5.3).
 * - **Control frames**: Automatic Ping/Pong/Close handling.
 * - **Message handler injection**: Delivers received frames to the application via a constructor callback.
 *
 * ### SHA-1 note
 * SHA-1 is required for the `Sec-WebSocket-Accept` computation in the WebSocket handshake.
 * This implementation includes an inline SHA-1 based on RFC 3174 with no external dependencies,
 * used exclusively for the handshake and not for TLS security purposes.
 *
 * @{
 */

#include <qbuem/common.hpp>
#include <qbuem/crypto.hpp>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <unistd.h>
#include <utility>
#include <vector>

// x86 AVX2/SSE2 or ARM NEON: vectorised XOR masking
#if defined(__AVX2__)
#  include <immintrin.h>
#  define QBUEM_WS_AVX2 1
#elif defined(__SSE2__)
#  include <emmintrin.h>
#  define QBUEM_WS_SSE2 1
#elif defined(__ARM_NEON)
#  include <arm_neon.h>
#  define QBUEM_WS_NEON 1
#endif

namespace qbuem {

// ─── WsFrame ─────────────────────────────────────────────────────────────────

/**
 * @brief RFC 6455 WebSocket frame.
 *
 * The basic data unit of the WebSocket protocol.
 * Frames decoded by `WebSocketHandler` are delivered to the application callback.
 *
 * ### Multi-frame messages (fragmentation)
 * - First frame: `fin == false`, opcode == Text or Binary.
 * - Intermediate frames: `fin == false`, opcode == Continuation.
 * - Last frame: `fin == true`, opcode == Continuation.
 */
struct WsFrame {
  /**
   * @brief WebSocket frame opcode (RFC 6455 §5.2).
   */
  enum class Opcode : uint8_t {
    Continuation = 0x0, ///< Continuation of a previous frame (fragmentation)
    Text         = 0x1, ///< UTF-8 text data
    Binary       = 0x2, ///< Arbitrary binary data
    Close        = 0x8, ///< Connection close request
    Ping         = 0x9, ///< Ping (keepalive check)
    Pong         = 0xA, ///< Response to a Ping
  };

  /** @brief Opcode indicating the frame type. */
  Opcode opcode{Opcode::Text};

  /** @brief Whether this is the final frame. false means it is part of a multi-frame message. */
  bool fin{true};

  /**
   * @brief RSV1/RSV2/RSV3 reserved bits (RFC 6455 §5.2).
   *
   * Must be 0 unless an extension that defines them was negotiated. A strict
   * server (e.g. `WsServer`) closes the connection with code 1002 if any RSV
   * bit is set without a matching extension. Decoded by `decode_frame()`.
   */
  bool rsv1{false};
  bool rsv2{false}; ///< @see rsv1
  bool rsv3{false}; ///< @see rsv1

  /** @brief Whether the payload is masked. Must be true for client → server direction. */
  bool masked{false};

  /** @brief Frame payload data. Already unmasked if masking was applied. */
  std::vector<uint8_t> payload;
};

// ─── WebSocketHandler ─────────────────────────────────────────────────────────

/**
 * @brief The WebSocket wire format: frames and the handshake key.
 *
 * Only functions, no I/O. The server is `WsServer`, or `App::ws()`.
 */
class WebSocketHandler {
public:
  /**
   * @brief XOR-mask a buffer in-place using RFC 6455 §5.3 masking.
   *
   * Applies `out[i] = src[i] ^ key[i % 4]` for all bytes.
   * On AArch64 uses 16-byte NEON chunks for a 4× throughput increase.
   *
   * @param src  Source buffer (may equal dst for in-place).
   * @param dst  Destination buffer.
   * @param len  Number of bytes.
   * @param key  4-byte masking key.
   */
  static void xor_mask(const uint8_t* src, uint8_t* dst, size_t len,
                       const std::array<uint8_t, 4>& key) noexcept {
#if defined(QBUEM_WS_AVX2)
    // Broadcast 4-byte RFC 6455 key to 32 bytes; process 32 bytes/iteration.
    const uint32_t key32 = key[0]
        | (static_cast<uint32_t>(key[1]) <<  8)
        | (static_cast<uint32_t>(key[2]) << 16)
        | (static_cast<uint32_t>(key[3]) << 24);
    const __m256i vkey256 = _mm256_set1_epi32(static_cast<int>(key32));
    size_t i = 0;
    for (; i + 32 <= len; i += 32) {
      const __m256i chunk = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(src + i));
      _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst + i),
                          _mm256_xor_si256(chunk, vkey256));
    }
    // 16-byte tail: extract lower 128 bits (zero-cost cast, no instruction emitted)
    const __m128i vkey128 = _mm256_castsi256_si128(vkey256);
    for (; i + 16 <= len; i += 16) {
      const __m128i chunk = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + i));
      _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + i),
                       _mm_xor_si128(chunk, vkey128));
    }
    for (; i < len; ++i) dst[i] = src[i] ^ key[i & 3];

#elif defined(QBUEM_WS_SSE2)
    // Broadcast 4-byte RFC 6455 key to 16 bytes; process 16 bytes/iteration.
    const uint32_t key32 = key[0]
        | (static_cast<uint32_t>(key[1]) <<  8)
        | (static_cast<uint32_t>(key[2]) << 16)
        | (static_cast<uint32_t>(key[3]) << 24);
    const __m128i vkey = _mm_set1_epi32(static_cast<int>(key32));
    size_t i = 0;
    for (; i + 16 <= len; i += 16) {
      const __m128i chunk = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + i));
      _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + i),
                       _mm_xor_si128(chunk, vkey));
    }
    for (; i < len; ++i) dst[i] = src[i] ^ key[i & 3];

#elif defined(QBUEM_WS_NEON)
    // AArch64 NEON: expand 4-byte key to 16 bytes; process 16 bytes/iteration.
    alignas(16) uint8_t key16[16];
    for (int i = 0; i < 16; ++i) key16[i] = key[i & 3];
    const uint8x16_t vkey = vld1q_u8(key16);
    size_t i = 0;
    for (; i + 16 <= len; i += 16) {
      const uint8x16_t chunk = vld1q_u8(src + i);
      vst1q_u8(dst + i, veorq_u8(chunk, vkey));
    }
    for (; i < len; ++i) dst[i] = src[i] ^ key[i & 3];

#else
    for (size_t i = 0; i < len; ++i) dst[i] = src[i] ^ key[i % 4];
#endif
  }

  /**
   * @brief Encodes a WsFrame as a byte sequence in RFC 6455 §5.2 format.
   *
   * Server → client direction uses no masking (mask == false).
   * Use mask == true when client → server direction is required.
   *
   * @param frame Frame to encode.
   * @param mask  Whether to mask the payload.
   * @returns Encoded WebSocket frame bytes.
   */
  static std::vector<uint8_t> encode_frame(const WsFrame& frame, bool mask = false) {
    std::array<uint8_t, 4> key{};
    if (mask) qbuem::random_fill(key.data(), key.size()); // must not be predictable
    std::vector<uint8_t> out(kMaxHeaderBytes + frame.payload.size());
    const size_t n = encode_header(out.data(), frame.opcode, frame.payload.size(), frame.fin, mask, key);
    if (mask) xor_mask(frame.payload.data(), out.data() + n, frame.payload.size(), key);
    else if (!frame.payload.empty()) std::memcpy(out.data() + n, frame.payload.data(), frame.payload.size());
    out.resize(n + frame.payload.size());
    return out;
  }


  /**
   * @brief Encodes only the RFC 6455 §5.2 frame header into a caller buffer.
   *
   * Writes the FIN/RSV/opcode byte, the MASK/length byte(s), and (when
   * `mask == true`) the 4-byte masking key. The payload is **not** written —
   * the caller sends `out[0..n)` and the payload as two segments via
   * `::writev` (zero gather copy). This is the zero-allocation send path used
   * by `WsServer`.
   *
   * @param out          Output buffer; must hold at least `kMaxHeaderBytes` (14) bytes.
   * @param opcode       Frame opcode.
   * @param payload_len  Length of the payload that will follow the header.
   * @param fin          FIN bit (true for an unfragmented or final frame).
   * @param mask         Whether the payload will be masked (server→client: false).
   * @param key          4-byte masking key, used only when `mask == true`.
   * @returns Number of header bytes written to @p out (2, 4, 10, +4 if masked).
   */
  static constexpr size_t kMaxHeaderBytes = 14;

  static size_t encode_header(uint8_t* out, WsFrame::Opcode opcode,
                              uint64_t payload_len, bool fin = true,
                              bool mask = false,
                              const std::array<uint8_t, 4>& key = {}) noexcept {
    size_t n = 0;
    out[n++] = static_cast<uint8_t>((fin ? 0x80u : 0x00u) |
                                    (std::to_underlying(opcode) & 0x0Fu));

    const uint8_t mask_bit = mask ? 0x80u : 0x00u;
    if (payload_len < 126) {
      out[n++] = static_cast<uint8_t>(mask_bit | payload_len);
    } else if (payload_len <= 0xFFFF) {
      out[n++] = static_cast<uint8_t>(mask_bit | 126u);
      out[n++] = static_cast<uint8_t>(payload_len >> 8);
      out[n++] = static_cast<uint8_t>(payload_len & 0xFF);
    } else {
      out[n++] = static_cast<uint8_t>(mask_bit | 127u);
      for (int i = 7; i >= 0; --i)
        out[n++] = static_cast<uint8_t>((payload_len >> (i * 8)) & 0xFF);
    }
    if (mask) {
      out[n++] = key[0];
      out[n++] = key[1];
      out[n++] = key[2];
      out[n++] = key[3];
    }
    return n;
  }

  /// The beginning of a frame.
  struct Header {
    WsFrame::Opcode opcode{};
    bool fin = false;
    uint8_t rsv = 0;                  ///< The three reserved bits; 0 unless an extension is in use.
    bool masked = false;
    std::array<uint8_t, 4> key{};
    size_t size = 0;                  ///< Bytes before the payload.
    uint64_t payload = 0;             ///< Bytes of the payload.
  };

  /**
   * @brief Read the header of a frame.
   *
   * @returns Its size, 0 if there is more to come, or -1 if the length is not written as the
   *          standard demands (in the shortest form, below 2^63).
   */
  static int parse_header(std::span<const uint8_t> data, Header& h) noexcept {
    if (data.size() < 2) return 0;
    h.fin    = (data[0] & 0x80u) != 0;
    h.rsv    = static_cast<uint8_t>(data[0] >> 4 & 0x7u);
    h.opcode = static_cast<WsFrame::Opcode>(data[0] & 0x0Fu);
    h.masked = (data[1] & 0x80u) != 0;
    const unsigned len = data[1] & 0x7Fu;
    const size_t extra = len < 126 ? 0 : len == 126 ? 2 : 8;
    h.size = 2 + extra + (h.masked ? 4 : 0);
    if (data.size() < h.size) return 0;
    h.payload = len;
    if (extra != 0) {
      h.payload = 0;
      for (size_t i = 0; i < extra; ++i) h.payload = h.payload << 8 | data[2 + i];
      if (h.payload < (extra == 2 ? 126U : 65536U) || h.payload >> 63 != 0) return -1;
    }
    if (h.masked) std::memcpy(h.key.data(), data.data() + 2 + extra, 4);
    return static_cast<int>(h.size);
  }

  /**
   * @brief Decode one frame, copying its payload.
   *
   * @param consumed Its size, or 0 after an error.
   * @returns `resource_unavailable_try_again` if there is more to come, `message_size` above
   *          16 MiB, `protocol_error` if the length is malformed.
   */
  static Result<WsFrame> decode_frame(std::span<const uint8_t> data, size_t& consumed) {
    consumed = 0;
    Header h;
    const int r = parse_header(data, h);
    if (r < 0) return unexpected(std::make_error_code(std::errc::protocol_error));
    if (r == 0) return unexpected(std::make_error_code(std::errc::resource_unavailable_try_again));
    constexpr uint64_t kMaxFramePayload = 16ull * 1024 * 1024;
    if (h.payload > kMaxFramePayload) return unexpected(std::make_error_code(std::errc::message_size));
    if (data.size() - h.size < h.payload)
      return unexpected(std::make_error_code(std::errc::resource_unavailable_try_again));

    WsFrame frame;
    frame.opcode = h.opcode;
    frame.fin    = h.fin;
    frame.rsv1   = (h.rsv & 4u) != 0;
    frame.rsv2   = (h.rsv & 2u) != 0;
    frame.rsv3   = (h.rsv & 1u) != 0;
    frame.masked = h.masked;
    const auto payload = data.subspan(h.size, static_cast<size_t>(h.payload));
    frame.payload.assign(payload.begin(), payload.end());
    if (h.masked) xor_mask(frame.payload.data(), frame.payload.data(), frame.payload.size(), h.key);
    consumed = h.size + payload.size();
    return frame;
  }

  /**
   * @brief Computes the `Sec-WebSocket-Accept` header value per RFC 6455 §4.2.2.
   *
   * Applies SHA-1 to `key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"`
   * and encodes the result in Base64.
   *
   * The SHA-1 implementation follows RFC 3174 with no external dependencies.
   * This function is for WebSocket handshake purposes only, not for security cryptography.
   *
   * @param key `Sec-WebSocket-Key` header value.
   * @returns Base64-encoded `Sec-WebSocket-Accept` value.
   */
  static std::string compute_accept_key(std::string_view key) {
    static constexpr std::string_view kMagic =
        "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";

    std::string input(key);
    input.append(kMagic);

    // ── Inline SHA-1 (RFC 3174) ──────────────────────────────────────────
    auto rotl32 = [](uint32_t v, uint32_t n) -> uint32_t {
      return (v << n) | (v >> (32u - n));
    };

    std::array<uint32_t, 5> h = {
        0x67452301u, 0xEFCDAB89u, 0x98BADCFEu, 0x10325476u, 0xC3D2E1F0u};

    // Message padding
    std::vector<uint8_t> msg(input.begin(), input.end());
    uint64_t bit_len = static_cast<uint64_t>(msg.size()) * 8u;
    msg.push_back(0x80u);
    while (msg.size() % 64 != 56) msg.push_back(0x00u);
    for (int i = 7; i >= 0; --i) {
      msg.push_back(static_cast<uint8_t>((bit_len >> (i * 8)) & 0xFFu));
    }

    // Block processing
    for (size_t offset = 0; offset < msg.size(); offset += 64) {
      std::array<uint32_t, 80> w{};
      for (int i = 0; i < 16; ++i) {
        w[static_cast<size_t>(i)] =
            (static_cast<uint32_t>(msg[offset + static_cast<size_t>(i) * 4    ]) << 24u) |
            (static_cast<uint32_t>(msg[offset + static_cast<size_t>(i) * 4 + 1]) << 16u) |
            (static_cast<uint32_t>(msg[offset + static_cast<size_t>(i) * 4 + 2]) <<  8u) |
            (static_cast<uint32_t>(msg[offset + static_cast<size_t>(i) * 4 + 3]));
      }
      for (int i = 16; i < 80; ++i) {
        size_t si = static_cast<size_t>(i);
        w[si] = rotl32(w[si-3] ^ w[si-8] ^ w[si-14] ^ w[si-16], 1);
      }

      uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
      for (int i = 0; i < 80; ++i) {
        size_t si = static_cast<size_t>(i);
        uint32_t f, k;
        if (i < 20) {
          f = (b & c) | (~b & d);
          k = 0x5A827999u;
        } else if (i < 40) {
          f = b ^ c ^ d;
          k = 0x6ED9EBA1u;
        } else if (i < 60) {
          f = (b & c) | (b & d) | (c & d);
          k = 0x8F1BBCDCu;
        } else {
          f = b ^ c ^ d;
          k = 0xCA62C1D6u;
        }
        uint32_t temp = rotl32(a, 5) + f + e + k + w[si];
        e = d; d = c;
        c = rotl32(b, 30);
        b = a; a = temp;
      }
      h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e;
    }

    // SHA-1 digest (20 bytes)
    std::array<uint8_t, 20> digest{};
    for (int i = 0; i < 5; ++i) {
      size_t si = static_cast<size_t>(i);
      digest[si * 4    ] = static_cast<uint8_t>(h[si] >> 24u);
      digest[si * 4 + 1] = static_cast<uint8_t>(h[si] >> 16u);
      digest[si * 4 + 2] = static_cast<uint8_t>(h[si] >>  8u);
      digest[si * 4 + 3] = static_cast<uint8_t>(h[si]);
    }

    // ── Base64 encoding ──────────────────────────────────────────────────
    static constexpr std::string_view kBase64Chars =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

    std::string encoded;
    encoded.reserve(28); // ceil(20/3)*4 = 28

    for (size_t i = 0; i < 20; i += 3) {
      uint32_t triple = static_cast<uint32_t>(digest[i]) << 16u;
      if (i + 1 < 20) triple |= static_cast<uint32_t>(digest[i + 1]) << 8u;
      if (i + 2 < 20) triple |= static_cast<uint32_t>(digest[i + 2]);

      encoded.push_back(kBase64Chars[(triple >> 18u) & 0x3Fu]);
      encoded.push_back(kBase64Chars[(triple >> 12u) & 0x3Fu]);
      encoded.push_back((i + 1 < 20) ? kBase64Chars[(triple >>  6u) & 0x3Fu] : '=');
      encoded.push_back((i + 2 < 20) ? kBase64Chars[(triple       ) & 0x3Fu] : '=');
    }

    return encoded;
  }

  // ── Socket I/O helpers ───────────────────────────────────────────────────

  /**
   * @brief Repeatedly writes to a socket until all data is sent.
   *
   * @param fd   Target socket file descriptor.
   * @param data Data to send.
   * @returns true on success, false on error.
   */
};

} // namespace qbuem

/** @} */ // end of qbuem_websocket_handler
