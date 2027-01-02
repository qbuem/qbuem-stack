#pragma once

#include <qbuem/core/error.hpp>
#include <qbuem/video/source.hpp>
#include <qbuem/video/stream.hpp>

#include <qbuem/video/v4l2.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <mutex>
#include <optional>
#include <stop_token>

namespace qbuem::video::detail {

using qbuem::detail::failed;
inline std::unexpected<std::error_code> failed_call(int e) { return std::unexpected(std::error_code(e, std::system_category())); }

/// How long to wait for a picture: `Options::stall`, in quarters. One that ended much too late does not count: then not the camera
/// was quiet, but this computer slept, or this process was stopped, and the camera needs time to begin again too.
class Patience {
public:
  explicit Patience(std::chrono::milliseconds stall) noexcept : quarter_(stall.count() > 0 ? qbuem::detail::in_nanoseconds(stall) / 4 : std::chrono::nanoseconds::max()) {}
  [[nodiscard]] std::chrono::nanoseconds quarter() const noexcept { return quarter_; }
  /// After a quarter without a picture. False: that was the last one.
  [[nodiscard]] bool goes_on() noexcept {
    const auto now = std::chrono::steady_clock::now();
    const bool slept = now - begin_ > quarter_ + std::max<std::chrono::nanoseconds>(quarter_ / 2, std::chrono::milliseconds(50));
    begin_ = now;
    quarters_ = slept ? 0 : quarters_ + 1;
    return quarters_ < 4;
  }

private:
  std::chrono::nanoseconds quarter_;
  std::chrono::steady_clock::time_point begin_ = std::chrono::steady_clock::now();
  int quarters_ = 0;
};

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

/// That of this format, which is added if it is not there.
Mode &mode_of(std::vector<Mode> &all, const Format &format);
/// It can do these, too. Nonsense is left out.
void add_rates(Mode &mode, double slowest, double fastest);
/// In the order that modes() promises. Those of one size stay as they are.
void sort_modes(std::vector<Mode> &all);

/// Nothing if it is not for them.
std::optional<Result<SourcePtr>> open_shared(const std::string &what, const Options &options);
#ifdef __linux__
/// `directory`: /dev.
std::vector<Device> list_v4l2(Kernel &kernel, const std::string &directory);
/// Opens it, asks, and closes it.
Result<std::vector<Mode>> v4l2_modes(Kernel &kernel, const std::string &path);
Result<std::vector<Mode>> v4l2_camera_modes(std::string_view which, Kernel &kernel, const std::string &directory);
/// `which`: its number in that list, or how its name begins. Empty: the first.
Result<SourcePtr> open_v4l2_camera(std::string_view which, const Options &options, std::shared_ptr<Kernel> kernel, const std::string &directory);
#endif
#ifdef __APPLE__
Result<SourcePtr> open_camera(std::string_view which, const Options &options);
std::vector<Device> list_cameras();
Result<std::vector<Mode>> camera_modes(std::string_view which);
Result<std::unique_ptr<Encoder>> toolbox_encoder(Codec codec, const EncoderOptions &options);
Result<std::unique_ptr<Reader>> read_movie(const std::string &path, const Options &options);
#endif

} // namespace qbuem::video::detail
