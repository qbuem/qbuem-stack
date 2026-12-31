#pragma once

/**
 * @file qbuem/io/file_stream.hpp
 * @brief Ends of a pipeline that are files: records one after the other, as they are in memory.
 * @ingroup qbuem_io_buffers
 *
 * @code
 * auto save = PipelineBuilder<Tick, Tick>{}.add<Tick>(check).with_sink(FileSink<Tick>("ticks.bin")).build();
 * auto load = PipelineBuilder<Tick, Tick>{}.with_source(FileSource<Tick>("ticks.bin")).add<Tick>(replay).build();
 * @endcode
 *
 * Read and written 64 KiB at a time. The file has no header: only the same program, or one with the
 * same layout of `T` and the same byte order, can read it.
 *
 * If `T` has gaps between its members, the file gets whatever was in memory there. For a file that others may see, or that has to
 * be the same each time, use a type without gaps: `static_assert(std::has_unique_object_representations_v<T>)`, if it has no `double`.
 */

#include <qbuem/common.hpp>
#include <qbuem/core/error.hpp>
#include <qbuem/core/task.hpp>
#include <qbuem/io/async_file.hpp>

#include <algorithm>
#include <cstddef>
#include <optional>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

namespace qbuem {

namespace detail {
template <typename T>
inline constexpr size_t kFileBatch = std::max<size_t>(1, 64 * 1024 / sizeof(T));

inline Result<AsyncFile> open_now(const std::string &path, int flags) {
  AsyncFile f(::open(path.c_str(), flags | O_CLOEXEC, 0644));
  if (!f.is_open()) return qbuem::detail::system_failure();
  return f;
}
} // namespace detail

/** @brief For `PipelineBuilder::with_sink()`. */
template <typename T>
  requires std::is_trivially_copyable_v<T>
class FileSink {
public:
  /**
   * @param append Add to the file instead of replacing it.
   * @param sync Wait at the end until all is on the disk.
   */
  explicit FileSink(std::string path, bool append = false, bool sync = false)
      : path_(std::move(path)), append_(append), sync_(sync) {}

  /// Opens the file. The pipeline calls it.
  Result<void> init() {
    auto f = detail::open_now(path_, O_WRONLY | O_CREAT | (append_ ? 0 : O_TRUNC));
    if (!f) return std::unexpected(f.error());
    const auto size = f->size();
    if (!size) return std::unexpected(size.error());
    offset_ = static_cast<off_t>(*size);
    file_ = std::move(*f);
    batch_.reserve(detail::kFileBatch<T>);
    return {};
  }

  /** @brief Take a record. An error concerns the whole batch, which is lost. */
  Step<Result<void>> sink(const T &record) {
    batch_.push_back(record);
    if (batch_.size() < detail::kFileBatch<T>) return Result<void>{};
    return flush();
  }

  /** @brief Write what is left. */
  Task<Result<void>> finish() {
    if (auto r = co_await flush(); !r) co_return r;
    if (sync_)
      if (auto r = co_await file_.sync(); !r) co_return r;
    co_return co_await file_.close();
  }

private:
  Task<Result<void>> flush() {
    const auto n = co_await file_.write_at(std::as_bytes(std::span(batch_)), offset_);
    if (n) offset_ += static_cast<off_t>(*n);
    batch_.clear();
    if (!n) co_return std::unexpected(n.error());
    co_return {};
  }

  std::string path_;
  bool append_;
  bool sync_;
  AsyncFile file_;
  off_t offset_ = 0;
  std::vector<T> batch_;
};

/** @brief For `PipelineBuilder::with_source()`. Ends with the file; what is less than a record there is ignored. */
template <typename T>
  requires std::is_trivially_copyable_v<T> && std::is_default_constructible_v<T>
class FileSource {
public:
  /// @param path A file as FileSink writes it.
  explicit FileSource(std::string path) : path_(std::move(path)) {}

  /// Opens the file. The pipeline calls it.
  Result<void> init() {
    auto f = detail::open_now(path_, O_RDONLY);
    if (!f) return std::unexpected(f.error());
    file_ = std::move(*f);
    offset_ = 0;
    at_ = 0;
    batch_.clear();
    return {};
  }

  /** @brief The next record, valid until the next call. Null at the end. */
  Step<Result<const T *>> next() {
    if (at_ < batch_.size()) return Result<const T *>(&batch_[at_++]);
    return fill();
  }

private:
  Task<Result<const T *>> fill() {
    batch_.resize(detail::kFileBatch<T>);
    const auto n = co_await file_.read_at(std::as_writable_bytes(std::span(batch_)), offset_);
    batch_.resize(n ? *n / sizeof(T) : 0);
    at_ = 0;
    if (!n) co_return std::unexpected(n.error());
    offset_ += static_cast<off_t>(*n);
    co_return batch_.empty() ? nullptr : &batch_[at_++];
  }

  std::string path_;
  AsyncFile file_;
  off_t offset_ = 0;
  size_t at_ = 0;
  std::vector<T> batch_;
};

} // namespace qbuem
