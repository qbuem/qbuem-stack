#pragma once

/**
 * @file qbuem/server/websocket_handler.hpp
 * @brief The WebSocket wire format (RFC 6455): frames and the answer to the handshake.
 * @defgroup qbuem_websocket_handler WebSocket Handler
 * @ingroup qbuem_server
 *
 * Only functions, no I/O: for a server see `App::ws()` and `WsServer`, which use them.
 * @{
 */

#include <qbuem/common.hpp>
#include <qbuem/crypto.hpp>
#include <qbuem/crypto/base64.hpp>

#include <array>
#include <bit>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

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
   * @brief Mask or unmask bytes (RFC 6455 §5.3): `dst[i] = src[i] ^ key[i % 4]`.
   *
   * @p dst may be @p src, but must not overlap it otherwise.
   */
  static void xor_mask(const uint8_t* src, uint8_t* dst, size_t len,
                       const std::array<uint8_t, 4>& key) noexcept {
    const auto half = std::bit_cast<uint32_t>(key);
    const uint64_t k = uint64_t{half} << 32 | half;
    size_t i = 0;
    // Not memcpy(): with _FORTIFY_SOURCE, which Ubuntu sets, that may become a call for every 16 bytes. And not a
    // pointer to a vector type with aligned(1): GCC loses that on the way, and x86-64 then crashes.
    using Vector [[gnu::vector_size(16)]] = uint64_t;
    const auto load = [](const uint8_t* at) {
      Vector x;
      __builtin_memcpy(&x, at, sizeof(x));
      return x;
    };
    const auto store = [](uint8_t* at, Vector x) { __builtin_memcpy(at, &x, sizeof(x)); };
    const Vector v{k, k};
    for (; len - i >= 64; i += 64) {
      const Vector a = load(src + i) ^ v;
      const Vector b = load(src + i + 16) ^ v;
      const Vector c = load(src + i + 32) ^ v;
      const Vector d = load(src + i + 48) ^ v;
      store(dst + i, a);
      store(dst + i + 16, b);
      store(dst + i + 32, c);
      store(dst + i + 48, d);
    }
    for (; len - i >= 8; i += 8) {
      uint64_t w = 0;
      std::memcpy(&w, src + i, 8);
      w ^= k;
      std::memcpy(dst + i, &w, 8);
    }
    for (; i < len; ++i) dst[i] = src[i] ^ key[i % 4];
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

  /// Write a header to @p out, which has room for kMaxHeaderBytes.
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
    /// What kind of frame it is.
    WsFrame::Opcode opcode{};
    /// Last frame of its message.
    bool fin = false;
    uint8_t rsv = 0;                  ///< The three reserved bits; 0 unless an extension is in use.
    bool masked = false; ///< Has it a key? Frames from clients must have one.
    std::array<uint8_t, 4> key{}; ///< The key.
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
   * @brief The `Sec-WebSocket-Accept` for a `Sec-WebSocket-Key` (RFC 6455 §4.2.2).
   *
   * It is the Base64 of a SHA-1, which only shows that the server knows the protocol. SHA-1 is not
   * safe for anything else, so it is not in qbuem/crypto.
   */
  static std::string compute_accept_key(std::string_view key) {
    std::string msg(key);
    msg += "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
    const uint64_t bits = uint64_t{msg.size()} * 8;
    msg += '\x80';
    msg.resize((msg.size() + 8 + 63) / 64 * 64);
    for (size_t i = 0; i < 8; ++i) msg[msg.size() - 1 - i] = static_cast<char>(bits >> (8 * i));

    std::array<uint32_t, 5> h{0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0};
    for (size_t at = 0; at < msg.size(); at += 64) {
      std::array<uint32_t, 80> w{};
      for (size_t i = 0; i < 64; ++i) w[i / 4] = w[i / 4] << 8 | static_cast<uint8_t>(msg[at + i]);
      for (size_t i = 16; i < 80; ++i) w[i] = std::rotl(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
      auto [a, b, c, d, e] = h;
      for (size_t i = 0; i < 80; ++i) {
        uint32_t f = b ^ c ^ d;
        if (i < 20) f = ((b & c) | (~b & d)) + 0x5A827999;
        else if (i < 40) f += 0x6ED9EBA1;
        else if (i < 60) f = ((b & c) | (b & d) | (c & d)) + 0x8F1BBCDC;
        else f += 0xCA62C1D6;
        const uint32_t next = std::rotl(a, 5) + f + e + w[i];
        e = std::exchange(d, std::exchange(c, std::rotl(std::exchange(b, std::exchange(a, next)), 30)));
      }
      h[0] += a, h[1] += b, h[2] += c, h[3] += d, h[4] += e;
    }
    std::array<uint8_t, 20> digest{};
    for (size_t i = 0; i < 20; ++i) digest[i] = static_cast<uint8_t>(h[i / 4] >> (24 - 8 * (i % 4)));
    return crypto::base64_encode(digest);
  }
};

} // namespace qbuem

/** @} */ // end of qbuem_websocket_handler
