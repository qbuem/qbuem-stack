#pragma once

/**
 * @file qbuem/io/buffered_reader.hpp
 * @brief Lines and other pieces of known size or end, from a stream that gives any number of bytes.
 * @ingroup qbuem_io
 *
 * @code
 * BufferedReader reader(stream);                  // TcpStream, UnixSocket, ...
 * while (auto line = co_await reader.read_line()) handle(*line);
 * @endcode
 */

#include <qbuem/common.hpp>
#include <qbuem/core/task.hpp>

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <memory>
#include <span>
#include <string_view>

namespace qbuem {

/** @tparam Stream Has `read(std::span<std::byte>)`, to be awaited, giving `Result<size_t>`. */
template <class Stream>
class BufferedReader {
public:
  /**
   * @param stream Must outlive this object. Do not read from it directly any more.
   * @param chunk How much to read at once. The buffer grows if a piece is longer.
   */
  explicit BufferedReader(Stream &stream, size_t chunk = 4096) : stream_(&stream), chunk_(std::max<size_t>(chunk, 1)) {}

  /**
   * @brief The bytes up to and including the next `delim`. Valid until the next call.
   * @param max_bytes `errc::message_size` if there is no `delim` among so many.
   * @returns `errc::connection_reset` if the stream ends before; see `buffered()` for the rest.
   */
  [[nodiscard]] Task<Result<std::string_view>> read_until(char delim, size_t max_bytes = 64 * 1024) {
    size_t seen = 0;
    while (true) {
      const std::string_view have = text().substr(0, max_bytes);
      const size_t at = have.find(delim, seen);
      if (at != std::string_view::npos) co_return take(at + 1);
      if (have.size() == max_bytes) co_return std::unexpected(std::make_error_code(std::errc::message_size));
      seen = have.size();
      if (auto r = co_await more(); !r) co_return std::unexpected(r.error());
    }
  }
  [[nodiscard]] Task<Result<std::string_view>> read_line(size_t max_bytes = 64 * 1024) { return read_until('\n', max_bytes); }

  /** @brief Exactly `n` bytes, all of them in the buffer. Valid until the next call. */
  [[nodiscard]] Task<Result<std::string_view>> read_exact(size_t n) {
    while (end_ - begin_ < n)
      if (auto r = co_await more(n - (end_ - begin_)); !r) co_return std::unexpected(r.error());
    co_return take(n);
  }

  /** @brief What was read from the stream and not asked for yet. */
  [[nodiscard]] std::span<const std::byte> buffered() const noexcept { return {buffer_.get() + begin_, end_ - begin_}; }

private:
  [[nodiscard]] std::string_view text() const noexcept {
    return {reinterpret_cast<const char *>(buffer_.get()) + begin_, end_ - begin_};
  }
  std::string_view take(size_t n) noexcept {
    const std::string_view out = text().substr(0, n);
    begin_ += n;
    return out;
  }

  Task<Result<void>> more(size_t needed = 0) {
    const size_t have = end_ - begin_;
    const size_t want = std::max(needed, chunk_);
    if (capacity_ - end_ < want) {
      if (capacity_ - have >= want && begin_ >= have) { // enough room before it, and cheap to use
        std::memcpy(buffer_.get(), buffer_.get() + begin_, have);
      } else {
        const size_t size = std::max(have + want, capacity_ * 2);
        auto larger = std::make_unique_for_overwrite<std::byte[]>(size); // NOLINT(modernize-avoid-c-arrays)
        if (have > 0) std::memcpy(larger.get(), buffer_.get() + begin_, have);
        buffer_ = std::move(larger);
        capacity_ = size;
      }
      begin_ = 0;
      end_ = have;
    }
    const auto n = co_await stream_->read(std::span(buffer_.get() + end_, capacity_ - end_));
    if (!n) co_return std::unexpected(n.error());
    if (*n == 0) co_return std::unexpected(std::make_error_code(std::errc::connection_reset));
    end_ += *n;
    co_return {};
  }

  Stream *stream_;
  size_t chunk_;
  std::unique_ptr<std::byte[]> buffer_; // NOLINT(modernize-avoid-c-arrays)
  size_t capacity_ = 0;
  size_t begin_ = 0;
  size_t end_ = 0;
};

} // namespace qbuem
