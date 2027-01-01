#pragma once

/**
 * @file qbuem/video/testing.hpp
 * @brief Test what you do with pictures without a camera, and without waiting.
 * @ingroup qbuem_video
 *
 * @code
 * auto camera = std::make_shared<video::FakeSource>();
 * camera->push(video::picture({64, 48, video::Pixels::Gray}, 200));     // what next() gives
 * camera->fail(std::errc::no_such_device);                              // and then the cable is pulled out
 * my_station.run(camera);                                               // which takes a SourcePtr
 * EXPECT_EQ(camera->controls().get("exposure"), 50);                    // what it has done with the camera
 * @endcode
 *
 * | instead of | there is |
 * |------------|----------|
 * | a camera | FakeSource |
 * | the kernel below the V4L2 source | a Kernel of your own, see v4l2.hpp |
 * | waiting | ManualClock in Options::time and ReconnectOptions::time |
 * | an accelerator | an accel::Model of your own |
 * | somebody with a browser | Broadcast::subscribe() |
 */

#include <qbuem/core/awaiters.hpp>
#include <qbuem/channel/async_channel.hpp>
#include <qbuem/video/source.hpp>

#include <atomic>
#include <cstring>
#include <mutex>
#include <stdexcept>
#include <string>
#include <utility>

namespace qbuem::video {

/// Draws the test picture `number`: a slope from dark to light, and a bright square that moves. Not for Jpeg.
void draw_pattern(Frame &frame, uint64_t number) noexcept;
/// Where the square is in it.
[[nodiscard]] Rect pattern_square(const Format &format, uint64_t number) noexcept;

/// A picture with the same value in all bytes, in memory of its own.
/// @throws std::invalid_argument
inline Frame picture(const Format &format, uint8_t value = 128, uint64_t number = 0) {
  const auto pool = FramePool::make(format, 1);
  if (!pool) throw std::invalid_argument("picture(): not a format");
  Frame f = pool->try_get();
  for (int i = 0; i < format.planes(); ++i) {
    const Plane p = f.edit(static_cast<std::size_t>(i));
    std::memset(p.data, value, p.stride * (p.rows - 1) + p.row_bytes);
  }
  f.number = number;
  f.taken = Frame::Clock::now();
  return f;
}

using qbuem::ManualClock;

/// A source whose pictures come from the test. push(), end() and fail() from any thread.
class FakeSource final : public Source {
public:
  /// Has the controls `exposure` (1 to 100) and `gain` (0 to 1); add() others.
  explicit FakeSource(Format format = {.width = 64, .height = 48, .pixels = Pixels::Nv12}, std::size_t capacity = 64)
      : format_(format), waiting_(capacity) {
    controls_.add({.name = "exposure", .kind = Control::Kind::Integer, .min = 1, .max = 100, .preset = 10}, exposure_);
    controls_.add({.name = "gain", .preset = 0}, gain_);
  }

  /// @returns false if there are too many already, or after the end.
  bool push(Frame f) { return waiting_.try_send(std::move(f)); }
  /// The next `n` test pictures, see draw_pattern().
  void push_pattern(int n = 1) {
    for (int i = 0; i < n; ++i) {
      Frame f = picture(format_, 0, drawn_);
      draw_pattern(f, drawn_++);
      push(std::move(f));
    }
  }
  /// After those that wait there are no more.
  void end() { waiting_.close(); }
  /// The same, with an error.
  void fail(std::errc e) {
    {
      const std::scoped_lock lock(mutex_);
      error_ = std::make_error_code(e);
    }
    waiting_.close();
  }
  /// start() will say this.
  void refuse_to_start(std::errc e) {
    const std::scoped_lock lock(mutex_);
    start_error_ = std::make_error_code(e);
  }
  /// How often start() was called.
  [[nodiscard]] int starts() const noexcept { return starts_.load(); }
  /// Has stop() been called?
  [[nodiscard]] bool stopped() const noexcept { return stopped_.load(); }
  /// What fps() will say.
  void set_fps(double fps) noexcept { fps_.store(fps); }
  /// To add controls of your own.
  ControlSet &more_controls() noexcept { return controls_; }

  /// "fake".
  [[nodiscard]] std::string name() const override { return "fake"; }
  /// As the constructor was told.
  [[nodiscard]] Format format() const override { return format_; }
  /// See set_fps().
  [[nodiscard]] double fps() const noexcept override { return fps_.load(); }
  Result<void> start() override {
    ++starts_;
    const std::scoped_lock lock(mutex_);
    if (start_error_) return std::unexpected(start_error_);
    return {};
  }
  Step<std::optional<Frame>> next() override {
    if (stopped_.load()) return std::optional<Frame>();
    return wait();
  }
  void stop() noexcept override {
    stopped_.store(true);
    waiting_.close();
  }
  [[nodiscard]] std::error_code error() const noexcept override {
    const std::scoped_lock lock(mutex_);
    return stopped_.load() ? std::error_code() : error_;
  }
  Controls &controls() override { return controls_; }
  [[nodiscard]] SourceStats stats() const noexcept override { return {.frames = given_.load(), .dropped = 0}; }

private:
  Task<std::optional<Frame>> wait() {
    auto f = co_await waiting_.recv();
    if (stopped_.load()) co_return std::nullopt;
    if (f) ++given_;
    co_return f;
  }

  Format format_;
  AsyncChannel<Frame> waiting_;
  std::atomic<double> exposure_{10};
  std::atomic<double> gain_{0};
  std::atomic<double> fps_{0};
  ControlSet controls_;
  uint64_t drawn_ = 0;
  std::atomic<int> starts_{0};
  std::atomic<bool> stopped_{false};
  std::atomic<uint64_t> given_{0};
  mutable std::mutex mutex_;
  std::error_code error_;
  std::error_code start_error_;
};

} // namespace qbuem::video
