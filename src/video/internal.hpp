#pragma once

#include <qbuem/video/source.hpp>
#include <qbuem/video/stream.hpp>

#include <qbuem/video/v4l2.hpp>

#include <atomic>
#include <mutex>
#include <optional>
#include <stop_token>

namespace qbuem::video::detail {

inline std::unexpected<std::error_code> failed(std::errc e) { return std::unexpected(std::make_error_code(e)); }
inline std::unexpected<std::error_code> failed_call(int e) { return std::unexpected(std::error_code(e, std::system_category())); }

/// What all sources need: the first error, and the numbers.
class Base : public Source {
public:
  [[nodiscard]] std::error_code error() const noexcept override {
    const std::scoped_lock lock(mutex_);
    return error_;
  }
  [[nodiscard]] SourceStats stats() const noexcept override {
    return {.frames = frames_.load(std::memory_order_relaxed), .dropped = dropped_.load(std::memory_order_relaxed)};
  }

protected:
  /// @returns what next() gives then.
  std::nullopt_t fail(std::error_code e) noexcept {
    const std::scoped_lock lock(mutex_);
    if (!error_) error_ = e;
    return std::nullopt;
  }
  Frame count(Frame f) noexcept {
    frames_.fetch_add(1, std::memory_order_relaxed);
    return f;
  }
  void drop(uint64_t n = 1) noexcept { dropped_.fetch_add(n, std::memory_order_relaxed); }

private:
  mutable std::mutex mutex_;
  std::error_code error_;
  std::atomic<uint64_t> frames_{0};
  std::atomic<uint64_t> dropped_{0};
};

/// Nothing if it is not for them.
std::optional<Result<SourcePtr>> open_shared(const std::string &what, const Options &options);
#ifdef __linux__
/// `directory`: /dev.
std::vector<Device> list_v4l2(Kernel &kernel, const std::string &directory);
/// `which`: its number in that list, or how its name begins. Empty: the first.
Result<SourcePtr> open_v4l2_camera(std::string_view which, const Options &options, std::shared_ptr<Kernel> kernel, const std::string &directory);
#endif
#ifdef __APPLE__
Result<SourcePtr> open_camera(std::string_view which, const Options &options);
std::vector<Device> list_cameras();
Result<std::unique_ptr<Encoder>> toolbox_encoder(Codec codec, const EncoderOptions &options);
Result<std::unique_ptr<Reader>> read_movie(const std::string &path, const Options &options);
#endif

} // namespace qbuem::video::detail
