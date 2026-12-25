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
#include <optional>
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
  [[nodiscard]] Step<Result<std::string_view>> read_until(char delim, size_t max_bytes = 64 * 1024) {
    size_t seen = 0;
    if (auto r = find(delim, max_bytes, seen)) return *r;
    return wait_for(delim, max_bytes, seen);
  }
  /// Up to the next line break, which is dealt with as in read_until().
  [[nodiscard]] Step<Result<std::string_view>> read_line(size_t max_bytes = 64 * 1024) { return read_until('\n', max_bytes); }

  /** @brief Exactly `n` bytes, all of them in the buffer. Valid until the next call. */
  [[nodiscard]] Step<Result<std::string_view>> read_exact(size_t n) {
    if (end_ - begin_ >= n) return Result<std::string_view>(take(n));
    return wait_for(n);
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

  /// The bytes with the `delim`, an error if it cannot come any more, or nothing yet.
  std::optional<Result<std::string_view>> find(char delim, size_t max_bytes, size_t &seen) noexcept {
    const std::string_view have = text().substr(0, max_bytes);
    if (const size_t at = have.find(delim, seen); at != std::string_view::npos) return take(at + 1);
    if (have.size() == max_bytes) return std::unexpected(std::make_error_code(std::errc::message_size));
    seen = have.size();
    return std::nullopt;
  }
  Task<Result<std::string_view>> wait_for(char delim, size_t max_bytes, size_t seen) {
    while (true) {
      if (auto e = got(co_await stream_->read(room(0)))) co_return std::unexpected(e);
      if (auto r = find(delim, max_bytes, seen)) co_return *r;
    }
  }
  Task<Result<std::string_view>> wait_for(size_t n) {
    while (end_ - begin_ < n)
      if (auto e = got(co_await stream_->read(room(n - (end_ - begin_))))) co_return std::unexpected(e);
    co_return take(n);
  }
  std::error_code got(const Result<size_t> &n) noexcept {
    if (!n) return n.error();
    if (*n == 0) return std::make_error_code(std::errc::connection_reset);
    end_ += *n;
    return {};
  }

  /// Where to read to: a chunk, or what is needed if that is more.
  std::span<std::byte> room(size_t needed) {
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
    return {buffer_.get() + end_, capacity_ - end_};
  }

  Stream *stream_;
  size_t chunk_;
  std::unique_ptr<std::byte[]> buffer_; // NOLINT(modernize-avoid-c-arrays)
  size_t capacity_ = 0;
  size_t begin_ = 0;
  size_t end_ = 0;
};

} // namespace qbuem
