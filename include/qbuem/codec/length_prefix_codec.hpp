#pragma once

/**
 * @file qbuem/codec/length_prefix_codec.hpp
 * @brief Frames that begin with their length: 4 bytes, the highest first, then the payload.
 * @ingroup qbuem_codec
 *
 * `LengthPrefixedCodec` collects the payload in memory of its own. `LengthPrefixedViewCodec`
 * leaves it where it was received, without a copy or an allocation: right for frames that are
 * handled at once and fit into the receive buffer.
 *
 * Both take the largest payload to accept. The length comes from the other side, so choose what
 * the protocol needs.
 * @{
 */

#include <qbuem/codec/frame_codec.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory_resource>
#include <span>
#include <utility>
#include <vector>

namespace qbuem::codec {

/** @brief A frame with memory of its own. */
struct LengthPrefixedFrame {
  uint32_t length = 0; ///< Size of the payload. Set by `decode()`; `encode()` goes by the payload.
  std::vector<std::byte> payload; ///< What came after the length.
};

/** @brief A frame that refers to the receive buffer. */
struct LengthPrefixedView {
  /// What came after the length. Points into the buffer that was decoded.
  std::span<const std::byte> payload;
};

namespace detail {
inline constexpr size_t kLengthSize = 4;
inline constexpr size_t kDefaultMaxPayload = size_t{64} << 20;

[[nodiscard]] inline uint32_t read_length(const uint8_t *p) noexcept {
  return static_cast<uint32_t>(p[0]) << 24 | static_cast<uint32_t>(p[1]) << 16 | static_cast<uint32_t>(p[2]) << 8 | p[3];
}

/** The length and the payload as two pieces. 0 if there is no room for them or the payload is too large. */
[[nodiscard]] inline size_t encode_frame(std::span<const std::byte> payload, iovec *vecs, size_t max_vecs,
                                         std::pmr::memory_resource *arena, uint8_t *own) {
  if (max_vecs < 2 || payload.size() > UINT32_MAX) return 0;
  auto *head = arena != nullptr ? static_cast<uint8_t *>(arena->allocate(kLengthSize, 1)) : own;
  const auto n = static_cast<uint32_t>(payload.size());
  for (size_t i = 0; i < kLengthSize; ++i) head[i] = static_cast<uint8_t>(n >> (24 - 8 * i));
  vecs[0] = {head, kLengthSize};
  vecs[1] = {const_cast<std::byte *>(payload.data()), payload.size()};
  return 2;
}
} // namespace detail

/** @brief Collects frames in memory of their own. */
class LengthPrefixedCodec : public IFrameCodec<LengthPrefixedFrame> {
public:
  /** @param max_payload Longer frames are an error. */
  explicit LengthPrefixedCodec(size_t max_payload = detail::kDefaultMaxPayload) noexcept : max_payload_(max_payload) {}

  /** @brief Takes all bytes it can use from @p buf, also of a frame that is not complete. */
  DecodeStatus decode(BufferView &buf, LengthPrefixedFrame &out) override {
    if (head_size_ < detail::kLengthSize) {
      const size_t n = std::min(detail::kLengthSize - head_size_, buf.size());
      std::copy_n(buf.data(), n, head_.data() + head_size_);
      head_size_ += n;
      buf = buf.subspan(n);
      if (head_size_ < detail::kLengthSize) return DecodeStatus::Incomplete;
      length_ = detail::read_length(head_.data());
      // Four bytes must not be able to ask for much memory: it grows with what arrives.
      if (length_ <= max_payload_) body_.reserve(std::min<size_t>(length_, kFirstReserve));
    }
    if (length_ > max_payload_) return DecodeStatus::Error; // until reset()

    const size_t n = std::min<size_t>(length_ - body_.size(), buf.size());
    const auto *from = reinterpret_cast<const std::byte *>(buf.data());
    body_.insert(body_.end(), from, from + n);
    buf = buf.subspan(n);
    if (body_.size() < length_) return DecodeStatus::Incomplete;

    out.length = length_;
    std::swap(out.payload, body_); // the memory of the last frame is used for the next
    reset(); // the next frame begins, whether or not the caller says so
    return DecodeStatus::Complete;
  }

  /** @returns 2, or 0 if @p max_vecs is less than 2 or the payload does not fit into the length. */
  size_t encode(const LengthPrefixedFrame &frame, iovec *vecs, size_t max_vecs, std::pmr::memory_resource *arena) override {
    return detail::encode_frame(frame.payload, vecs, max_vecs, arena, own_.data());
  }

  void reset() override {
    head_size_ = 0;
    length_ = 0;
    body_.clear();
  }

private:
  static constexpr size_t kFirstReserve = size_t{64} << 10;

  size_t max_payload_;
  std::array<uint8_t, detail::kLengthSize> head_{};
  std::array<uint8_t, detail::kLengthSize> own_{};
  size_t head_size_ = 0;
  uint32_t length_ = 0;
  std::vector<std::byte> body_;
};

/** @brief Finds frames in the receive buffer. A frame is valid as long as the bytes given to `decode()`. */
class LengthPrefixedViewCodec : public IFrameCodec<LengthPrefixedView> {
public:
  /** @param max_payload Longer frames are an error. */
  explicit LengthPrefixedViewCodec(size_t max_payload = detail::kDefaultMaxPayload) noexcept : max_payload_(max_payload) {}

  /** @brief Takes nothing from @p buf until all of a frame is there. */
  DecodeStatus decode(BufferView &buf, LengthPrefixedView &out) override {
    if (buf.size() < detail::kLengthSize) return DecodeStatus::Incomplete;
    const uint32_t length = detail::read_length(buf.data());
    if (length > max_payload_) return DecodeStatus::Error;
    if (buf.size() - detail::kLengthSize < length) return DecodeStatus::Incomplete;
    out.payload = std::as_bytes(buf.subspan(detail::kLengthSize, length));
    buf = buf.subspan(detail::kLengthSize + length);
    return DecodeStatus::Complete;
  }

  /** @returns 2, or 0 if @p max_vecs is less than 2 or the payload does not fit into the length. */
  size_t encode(const LengthPrefixedView &frame, iovec *vecs, size_t max_vecs, std::pmr::memory_resource *arena) override {
    return detail::encode_frame(frame.payload, vecs, max_vecs, arena, own_.data());
  }

  void reset() override {}

private:
  size_t max_payload_;
  std::array<uint8_t, detail::kLengthSize> own_{};
};

} // namespace qbuem::codec

/** @} */
