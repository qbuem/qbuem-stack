#pragma once

/**
 * @file qbuem/pipeline/file_checkpoint.hpp
 * @brief Checkpoints that are still there after a crash or a power failure.
 * @ingroup qbuem_pipeline
 *
 * @code
 * auto store = std::make_shared<FileCheckpointStore>("/var/lib/station");   // a directory
 * CheckpointedPipeline<Reading> cp("readings", store);
 * cp.enable_checkpoint(5s, 10'000);
 * @endcode
 */

#include <qbuem/common.hpp>
#include <qbuem/core/task.hpp>
#include <qbuem/io/async_file.hpp>
#include <qbuem/pipeline/checkpoint.hpp>

#include <array>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <utility>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace qbuem {

/**
 * @brief One file for each pipeline, in a directory of its own.
 *
 * A checkpoint is written to a new file, which then takes the place of the old one. So there is always a whole one, however the
 * program or the machine ends. By default save() comes back when it is on the disk, which takes milliseconds; the work is
 * done by the threads for files and holds up no reactor.
 *
 * For one process. Two that save under the same name overwrite each other, each time as a whole.
 */
class FileCheckpointStore final : public ICheckpointStore {
public:
  /**
   * @param directory Is made if it is not there; what is above it has to be.
   * @param sync Wait until it is on the disk. Without that a crash of the program does no harm, but after a power failure the
   *             checkpoint may be an older one, or be refused by load().
   */
  explicit FileCheckpointStore(std::string directory, bool sync = true) : shared_(std::make_shared<Shared>()) {
    shared_->directory = std::move(directory);
    shared_->sync = sync;
  }

  /** @brief Replace the checkpoint of that pipeline. If this fails the one before is still there. */
  Step<Result<void>> save(std::string_view pipeline_name, uint64_t offset, std::string_view metadata_json) override {
    // The order of the calls counts, not the one in which the threads come to it.
    const uint64_t number = shared_->calls.fetch_add(1, std::memory_order_relaxed) + 1;
    return in_thread<void>([s = shared_, path = path_of(pipeline_name), number, text = to_text(offset, metadata_json)] { return write(*s, path, number, text); });
  }
  /** @brief The last checkpoint: `no_such_file_or_directory` if there is none, `bad_message` if the file is damaged. */
  Step<Result<CheckpointData>> load(std::string_view pipeline_name) override {
    return in_thread<CheckpointData>([path = path_of(pipeline_name)] { return read(path); });
  }

private:
  struct Shared {
    std::string directory;
    bool sync = true;
    std::atomic<uint64_t> calls{0};
    std::mutex mutex; ///< One after the other.
    std::unordered_map<std::string, uint64_t> written; ///< Which call was the last for each file.
  };
  static constexpr std::string_view kMagic = "qbuem-checkpoint 1\n";

  template <typename T, typename F>
  static Task<Result<T>> in_thread(F call) {
    co_return co_await detail::file_threads().run(std::move(call));
  }
  static std::unexpected<std::error_code> last_error() { return std::unexpected(std::error_code(errno, std::system_category())); }
  static std::unexpected<std::error_code> damaged() { return std::unexpected(std::make_error_code(std::errc::bad_message)); }

  /// Only these stay as they are, so that no name leaves the directory. Not capitals: for macOS `A` and `a` are the same file.
  [[nodiscard]] std::string path_of(std::string_view name) const {
    constexpr std::string_view kDigits = "0123456789abcdef";
    std::string path = shared_->directory + "/";
    for (const char c : name) {
      if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_') {
        path += c;
      } else {
        path += '%';
        path += kDigits[static_cast<unsigned char>(c) >> 4U];
        path += kDigits[static_cast<unsigned char>(c) & 15U];
      }
    }
    return path + ".checkpoint";
  }

  /// FNV-1a: against a file that is not whole, not against somebody who means it.
  static uint64_t sum_of(std::string_view s) noexcept {
    uint64_t h = 0xCBF2'9CE4'8422'2325;
    for (const char c : s) h = (h ^ static_cast<unsigned char>(c)) * 0x100'0000'01B3;
    return h;
  }
  static std::string to_text(uint64_t offset, std::string_view metadata) {
    const auto now = std::chrono::duration_cast<std::chrono::nanoseconds>(system_clock::now().time_since_epoch()).count();
    std::string rest = std::to_string(offset) + " " + std::to_string(now) + "\n";
    rest += metadata;
    return std::string(kMagic) + std::to_string(sum_of(rest)) + "\n" + rest;
  }

  static int flush(int fd) noexcept {
#ifdef __APPLE__
    if (::fcntl(fd, F_FULLFSYNC) != -1) return 0; // fsync() alone stops at the disk's own cache
#endif
    return ::fsync(fd);
  }
  /// The error of the first that failed.
  static Result<void> write_new(const std::string &path, std::string_view text, bool sync) {
    const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) return last_error();
    Result<void> r;
    while (r && !text.empty()) {
      const ssize_t n = ::write(fd, text.data(), text.size());
      if (n >= 0) text.remove_prefix(static_cast<std::size_t>(n));
      else if (errno != EINTR) r = last_error();
    }
    if (r && sync && flush(fd) != 0) r = last_error();
    if (::close(fd) != 0 && r) r = last_error();
    return r;
  }
  static Result<void> write(Shared &s, const std::string &path, uint64_t number, std::string_view text) {
    const std::scoped_lock lock(s.mutex);
    uint64_t &last = s.written[path];
    if (number < last) return {}; // a later one is there already
    if (::mkdir(s.directory.c_str(), 0755) != 0 && errno != EEXIST) return last_error();
    const std::string fresh = path + ".new";
    Result<void> done = write_new(fresh, text, s.sync);
    if (done && ::rename(fresh.c_str(), path.c_str()) != 0) done = last_error();
    if (!done) {
      ::unlink(fresh.c_str());
      return done;
    }
    last = number;
    if (!s.sync) return {};
    // The new name is in the directory, which has to be on the disk as well.
    const int dir = ::open(s.directory.c_str(), O_RDONLY | O_CLOEXEC);
    if (dir < 0) return last_error();
    const bool ok = flush(dir) == 0;
    Result<void> r = ok ? Result<void>() : last_error();
    ::close(dir);
    return r;
  }

  static Result<CheckpointData> read(const std::string &path) {
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return last_error();
    std::string text;
    std::array<char, 4096> part; // NOLINT(cppcoreguidelines-pro-type-member-init): read() fills it
    ssize_t n = 0;
    do {
      n = ::read(fd, part.data(), part.size());
      if (n > 0) text.append(part.data(), static_cast<std::size_t>(n));
    } while (n > 0 || (n < 0 && errno == EINTR));
    const Result<CheckpointData> failed = last_error();
    ::close(fd);
    if (n < 0) return failed;

    std::string_view s = text;
    if (!s.starts_with(kMagic)) return damaged();
    s.remove_prefix(kMagic.size());
    const auto number = [&s](char end) -> std::optional<uint64_t> {
      uint64_t v = 0;
      const auto [at, e] = std::from_chars(s.data(), s.data() + s.size(), v);
      if (e != std::errc{} || at == s.data() + s.size() || *at != end) return std::nullopt;
      s.remove_prefix(static_cast<std::size_t>(at - s.data()) + 1);
      return v;
    };
    const auto sum = number('\n');
    if (!sum || *sum != sum_of(s)) return damaged();
    const auto offset = number(' ');
    const auto saved = number('\n');
    if (!offset || !saved) return damaged();
    const std::chrono::nanoseconds at(static_cast<int64_t>(*saved));
    return CheckpointData{.offset = *offset, .metadata_json = std::string(s), .saved_at = system_clock::time_point(std::chrono::duration_cast<system_clock::duration>(at))};
  }

  std::shared_ptr<Shared> shared_; ///< With the threads, which may still be at it when this is gone.
};

} // namespace qbuem
