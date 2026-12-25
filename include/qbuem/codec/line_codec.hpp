#pragma once

/**
 * @file qbuem/codec/line_codec.hpp
 * @brief Lines of text, for protocols such as SMTP or the simple commands of Redis.
 * @ingroup qbuem_codec
 *
 * @code
 * LineCodec codec;
 * Line line;
 * while (codec.decode(buf, line) == DecodeStatus::Complete) process(line.data);
 * @endcode
 *
 * A line refers to the buffer it was found in. The codec does not limit its length: whoever
 * keeps the bytes of an unfinished line must, as `AcceptLoop` does with `max_frame_size`.
 * @{
 */

#include <qbuem/codec/frame_codec.hpp>

#include <cstddef>
#include <cstring>
#include <memory_resource>
#include <string_view>

namespace qbuem::codec {

/** @brief A line without its end. Valid as long as the bytes given to `decode()`. */
struct Line {
  /// Without its end. Points into the buffer that was decoded.
  std::string_view data;
};

/** @brief Finds lines that end with `\n` or `\r\n`. */
class LineCodec : public IFrameCodec<Line> {
public:
  /**
   * @param crlf true: lines are written with `\r\n`, and read with either end, since many clients
   *             send only `\n`. false: `\n` in both directions, a `\r` before it is part of the line.
   */
  explicit LineCodec(bool crlf = true) noexcept : crlf_(crlf) {}

  /** @brief Takes nothing from @p buf until there is an end of line. Is never an `Error`. */
  DecodeStatus decode(BufferView &buf, Line &out) override {
    // Bytes seen in the last call are not searched again: a line may arrive one by one.
    const size_t from = searched_ <= buf.size() ? searched_ : 0;
    const auto *data = reinterpret_cast<const char *>(buf.data());
    const void *found = from < buf.size() ? std::memchr(data + from, '\n', buf.size() - from) : nullptr;
    if (found == nullptr) {
      searched_ = buf.size();
      return DecodeStatus::Incomplete;
    }
    const auto end = static_cast<size_t>(static_cast<const char *>(found) - data);
    out.data = {data, crlf_ && end > 0 && data[end - 1] == '\r' ? end - 1 : end};
    buf = buf.subspan(end + 1);
    searched_ = 0;
    return DecodeStatus::Complete;
  }

  /**
   * @brief The line and its end as two pieces. The line must not contain `\n`: it would be read as two.
   * @returns 2, or 0 if @p max_vecs is less than 2 or there is a `\n` in the line.
   */
  size_t encode(const Line &line, iovec *vecs, size_t max_vecs, std::pmr::memory_resource * /*arena*/) override {
    if (max_vecs < 2 || line.data.find('\n') != std::string_view::npos) return 0;
    static constexpr std::string_view kEnd = "\r\n";
    vecs[0] = {const_cast<char *>(line.data.data()), line.data.size()};
    vecs[1] = {const_cast<char *>(kEnd.data() + (crlf_ ? 0 : 1)), crlf_ ? size_t{2} : size_t{1}};
    return 2;
  }

  /** @brief Call this before giving it other bytes than the ones it left over. */
  void reset() override { searched_ = 0; }

private:
  bool crlf_;
  size_t searched_ = 0;
};

} // namespace qbuem::codec

/** @} */
