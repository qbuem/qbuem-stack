#pragma once

/**
 * @file qbuem/video/filter.hpp
 * @brief What is done with pictures: change their size, colours and noise, find motion, and prepare them for a network.
 * @ingroup qbuem_video
 *
 * @code
 * video::Chain chain;
 * chain.add<video::Resize>("size", 640, 360)
 *      .add<video::Adjust>("light")
 *      .add<video::Blur>("blur", 1);
 * panel.add("picture", chain.controls());                 // picture.light.brightness, picture.blur.on, ...
 *
 *   .add(video::through(chain, threads))                  // a stage. Work that takes long is not for a reactor
 *   .add([&](const video::Frame &f) { ... tensor(f, input); ... })
 * @endcode
 *
 * All of it is computed by the CPU. For a GPU, or anything else, write a Filter of your own: it goes into the same chain.
 */

#include <qbuem/core/offload_pool.hpp>
#include <qbuem/core/task.hpp>
#include <qbuem/video/control.hpp>
#include <qbuem/video/frame.hpp>

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace qbuem::video {

// ─── Functions ────────────────────────────────────────────────────────────────

/// The same picture with other pixels. Both have the same size, and neither is Jpeg: see decode_jpeg().
/// Between gray or YCbCr and red, green, blue by BT.601.
Result<void> convert(const Frame &in, Frame &out);
/// To the size of `out`, which has the same pixels; not Yuyv. Smaller: the mean of what a pixel covers. Larger: linear.
Result<void> resize(const Frame &in, Frame &out);
/// A frame around something. Clipped where it leaves the picture. Changes the picture, so it must be unique(). Not for Yuyv.
Result<void> draw_rect(Frame &frame, Rect r, std::array<uint8_t, 3> rgb, uint32_t thick = 2);
/// The same rectangle, filled.
Result<void> fill_rect(Frame &frame, Rect r, std::array<uint8_t, 3> rgb);
/// How letters look: 5 x 7 dots of `size` x `size` pixels each.
struct TextStyle {
  /// Pixels for each dot.
  uint32_t size = 2;
  /// Red, green and blue of the letters.
  std::array<uint8_t, 3> rgb{255, 255, 255};
  std::optional<std::array<uint8_t, 3>> behind = std::array<uint8_t, 3>{0, 0, 0}; ///< Nothing: the picture is behind them.
};
/// ASCII; anything else is a box. `\n` begins a line. As for draw_rect(): clipped, for a picture that is unique().
Result<void> draw_text(Frame &frame, uint32_t x, uint32_t y, std::string_view text, const TextStyle &style = {});
/// What it covers: width and height.
[[nodiscard]] std::array<uint32_t, 2> text_size(std::string_view text, uint32_t size = 2) noexcept;

// ─── Filters ──────────────────────────────────────────────────────────────────

/// Makes a picture of a picture. For one thread at a time, but the controls are for all.
class Filter {
public:
  Filter() = default;
  Filter(const Filter &) = delete;
  Filter &operator=(const Filter &) = delete;
  virtual ~Filter() = default;
  /// May change `in` itself if it is unique(). `no_buffer_space` if too many of its pictures are still in use.
  virtual Result<Frame> operator()(Frame in) = 0;
  /// Null if there is nothing to change.
  virtual Controls *controls() { return nullptr; }

protected:
  /// How many of its pictures can be in use at once.
  static constexpr std::size_t kPictures = 8;
  /// Memory for the result, with number and time of `like`. There is a pool for it, until the format changes.
  Result<Frame> room(const Format &format, const Frame &like);

private:
  std::optional<FramePool> pool_;
};

/// Other pixels. Lets a picture that has them already pass. Decompresses Jpeg.
class Convert final : public Filter {
public:
  /// @param to What comes out.
  explicit Convert(Pixels to) noexcept : to_(to) {}
  Result<Frame> operator()(Frame in) override;

private:
  Pixels to_;
  std::optional<FramePool> decoded_;
};

/// Another size, whatever becomes of the proportions. Yuyv becomes Nv12.
class Resize final : public Filter {
public:
  /// In pixels.
  Resize(uint32_t width, uint32_t height) noexcept : width_(width), height_(height) {}
  Result<Frame> operator()(Frame in) override;

private:
  uint32_t width_;
  uint32_t height_;
  Convert planar_{Pixels::Nv12};
};

/// A part. Copies nothing.
class Crop final : public Filter {
public:
  /// @param r Clipped where it leaves the picture.
  explicit Crop(Rect r) noexcept : rect_(r) {}
  Result<Frame> operator()(Frame in) override { return in.crop(rect_); }

private:
  Rect rect_;
};

/// Controls `mirror` and `upside_down`. Yuyv becomes Nv12.
class Flip final : public Filter {
public:
  /// @param mirror Left and right.
  /// @param upside_down Above and below.
  explicit Flip(bool mirror = false, bool upside_down = false);
  Result<Frame> operator()(Frame in) override;
  Controls *controls() override { return &controls_; }

private:
  std::atomic<double> mirror_{0};
  std::atomic<double> upside_down_{0};
  ControlSet controls_;
  Convert planar_{Pixels::Nv12};
};

/// Controls `brightness` (-1 to 1), `contrast` (0 to 4), `gamma` (0.1 to 10) and `saturation` (0 to 4, not for Rgb and Bgra).
class Adjust final : public Filter {
public:
  Adjust();
  Result<Frame> operator()(Frame in) override;
  Controls *controls() override { return &controls_; }

private:
  void prepare(const Frame &like, const std::array<double, 4> &wanted);
  std::atomic<double> brightness_{0};
  std::atomic<double> contrast_{1};
  std::atomic<double> gamma_{1};
  std::atomic<double> saturation_{1};
  ControlSet controls_;
  std::array<double, 4> made_for_{};
  bool made_full_ = false;
  bool made_ = false;
  std::array<uint8_t, 256> light_{};
  std::array<uint8_t, 256> colour_{};
};

/// The mean of the pixels around each, against noise. Control `radius` (0 to 32). Leaves the colours of YCbCr as they are.
/// Takes the same time for every radius.
class Blur final : public Filter {
public:
  /// @param radius How far it looks in each direction.
  explicit Blur(int radius = 1);
  Result<Frame> operator()(Frame in) override;
  Controls *controls() override { return &controls_; }

private:
  std::atomic<double> radius_{1};
  ControlSet controls_;
  Convert planar_{Pixels::Nv12};
  std::vector<uint32_t> sums_;
};

/// Filters one after the other. Each can be switched off, with the control `NAME.on`.
class Chain final : public Filter {
public:
  Chain() = default;

  /// One more at the end.
  /// @param name For the controls.
  Chain &add(std::string name, std::unique_ptr<Filter> filter);
  /// Makes one: `add<Blur>("blur", 2)`.
  template <typename F, typename... Args>
  Chain &add(std::string name, Args &&...args) {
    return add(std::move(name), std::make_unique<F>(std::forward<Args>(args)...));
  }
  Result<Frame> operator()(Frame in) override;
  Panel *controls() override { return &panel_; }

private:
  struct Link {
    std::unique_ptr<Filter> filter;
    std::unique_ptr<std::atomic<double>> on;
    std::unique_ptr<ControlSet> controls;
  };
  std::vector<Link> links_;
  Panel panel_;
};

/// Stage that has a filter work in a thread of `threads`. For a stage with one worker. Both must live longer, and the filter
/// longer than the threads, which may still be at work when the pipeline has ended: declare it before them.
[[nodiscard]] inline auto through(Filter &filter, OffloadPool &threads) {
  return [&filter, &threads](Frame in) -> Task<Result<Frame>> {
    auto work = threads.run([f = &filter, in = std::move(in)]() mutable { return (*f)(std::move(in)); });
    co_return co_await work;
  };
}

// ─── For networks ─────────────────────────────────────────────────────────────

/// What a network wants.
struct TensorOptions {
  /// In pixels.
  uint32_t width = 224;
  /// In pixels.
  uint32_t height = 224;
  bool gray = false;   ///< One channel, otherwise red, green and blue.
  bool planar = true;  ///< All of red first (C, H, W), otherwise the channels of a pixel side by side (H, W, C).
  /// `(value from 0 to 1 - mean) / deviation`, for each channel. Only for floats.
  std::array<float, 3> mean{0, 0, 0};
  /// See `mean`.
  std::array<float, 3> deviation{1, 1, 1};
  bool keep_shape = false; ///< Not stretched: in the middle, with gray beside it. See ToTensor::back().
  bool bgr = false;        ///< Blue first.
};

/// The input of a neural network, such as Context::input() of accel::Engine. For one thread at a time.
class ToTensor {
public:
  /// Works out its tables.
  explicit ToTensor(const TensorOptions &options);
  /// Numbers in all: `width * height * channels`.
  [[nodiscard]] std::size_t size() const noexcept;
  /// `invalid_argument` if `out` does not have size() elements.
  Result<void> operator()(const Frame &in, std::span<float> out);
  /// From 0 to 255. If `out` has room for four channels, not planar, the last one of each pixel is 255: with `bgr` that is a picture for
  /// Core ML (accel::Tensor::picture).
  Result<void> operator()(const Frame &in, std::span<uint8_t> out);
  /// Where something is in a picture of that format that the network has seen at `x`, `y`, `width`, `height`, from 0 to 1. Clipped.
  [[nodiscard]] Rect back(const Format &in, double x, double y, double width, double height) const noexcept;

private:
  template <typename T>
  Result<void> fill(const Frame &in, std::span<T> out, std::size_t channels, const std::array<std::array<T, 256>, 3> &table);
  /// Where the picture is among the gray.
  [[nodiscard]] Rect place(const Format &in) const noexcept;
  TensorOptions options_;
  std::optional<Resize> resize_;
  Rect place_{};
  Convert convert_;
  std::array<std::array<float, 256>, 3> table_{};
  std::array<std::array<uint8_t, 256>, 3> bytes_{};
};

// ─── What happens ─────────────────────────────────────────────────────────────

/// Compares each picture with those before it. For one thread at a time.
class Motion {
public:
  /// What has changed.
  struct Seen {
    double share = 0; ///< Of the picture that has changed, 0 to 1.
    Rect where{};     ///< What has changed is in there.
  };
  Motion();
  /// Nothing for the first picture, when the size changes, and for Frame::standby, which it forgets.
  Result<Seen> operator()(const Frame &in);
  /// `threshold`: by how much a spot must have changed, 0 to 1. `memory`: how slowly it gets used to something, 0 to 0.99.
  [[nodiscard]] Controls &controls() noexcept { return controls_; }

private:
  std::atomic<double> threshold_{0.08};
  std::atomic<double> memory_{0.5};
  ControlSet controls_;
  Format of_{};
  std::vector<float> background_;
  std::vector<float> spots_;
};

} // namespace qbuem::video
