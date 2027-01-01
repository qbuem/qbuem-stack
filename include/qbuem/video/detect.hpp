#pragma once

/**
 * @file qbuem/video/detect.hpp
 * @brief What is in a picture: a neural network from a file, with all that is needed before and after it.
 * @ingroup qbuem_video
 *
 * Link to `qbuem-stack::video-detect`.
 *
 * @code
 * auto model = accel::find(accel::Kind::Npu)->load_file("detector.mlpackage");
 * auto engine = accel::Engine::make(*model, {.contexts = 3});
 * auto detector = video::Detector::make(*engine, threads);
 *
 * Task<void> look(video::Detector &detector, video::Frame frame) {
 *   auto things = co_await detector(frame);
 *   if (things) for (const auto &t : *things) println("{} {:.2f} at {}, {}", t.name, t.score, t.where.x, t.where.y);
 * }
 * @endcode
 *
 * The picture is made as large as the network wants it, in the memory that the device reads; what comes out are boxes in pixels of the
 * picture. Several can be computed at once, as many as the engine has contexts.
 */

#include <qbuem/accel/engine.hpp>
#include <qbuem/accel/results.hpp>
#include <qbuem/core/offload_pool.hpp>
#include <qbuem/video/filter.hpp>

#include <array>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace qbuem::video {

/// What the outputs of a network are.
enum class Answers : uint8_t {
  Guess,   ///< By the number and shape of the outputs. Works for all of these with inputs that are divisible by 32.
  Classes, ///< One score for each class: what the whole picture shows. Without boxes.
  Rows,    ///< accel::Yolo::Rows: YOLO 5 and 7.
  Columns, ///< accel::Yolo::Columns: YOLO 8, 9 and 11.
  Grid,    ///< accel::Yolo::Grid: YOLOX.
  Pairs,   ///< Two outputs, `coordinates` and `confidence`: detectors for Core ML.
  Ssd,     ///< `detection_boxes`, `detection_classes`, `detection_scores`: detectors of TensorFlow.
};

/// Settings of a Detector.
struct DetectorOptions {
  /// How to read what the network gives.
  Answers answers = Answers::Guess;
  float least = 0.25F;             ///< Score.
  float most_overlap = 0.45F;      ///< See accel::keep_best().
  std::size_t most = 100;          ///< Things in a picture.
  std::vector<std::string> labels{}; ///< Instead of those in the file.
  /// How the network was trained; its description says it. For inputs that are floats: `(value from 0 to 1 - mean) / deviation`. YOLOX
  /// wants a deviation of 1/255 and `bgr`.
  std::array<float, 3> mean{0, 0, 0};
  /// See `mean`.
  std::array<float, 3> deviation{1, 1, 1};
  /// The network wants blue first.
  bool bgr = false;
  bool keep_shape = true; ///< Gray beside the picture, instead of stretching it. Networks for classes mostly want `false`.
};

/// Something in a picture.
struct Thing {
  Rect where{}; ///< In the picture. All of it for Answers::Classes.
  float score = 0; ///< How sure the network is, 0 to 1.
  std::size_t label = 0; ///< The number of its class, from 0.
  std::string_view name{}; ///< Empty if nobody has said it. Valid as long as the detector.
};

/// Finds things in pictures with a network: puts a picture into the shape that it wants, asks an engine, and reads the answer.
class Detector {
public:
  /**
   * @brief `not_supported` if the model has several inputs, or one that is no picture, or outputs that nobody understands.
   * @param threads For the work before and after the network. Has to stay longer than the detector and all that it computes.
   */
  static Result<Detector> make(std::shared_ptr<accel::Engine> engine, OffloadPool &threads, DetectorOptions options = {});

  /**
   * @brief The best ones first. Nothing for Frame::standby, and the network is not asked.
   *
   * `device_or_resource_busy` if all contexts are in use, `timed_out` after the deadline of the engine. From any number of threads.
   * It may be destroyed while it waits.
   */
  [[nodiscard]] Task<Result<std::vector<Thing>>> operator()(Frame frame) const;
  /// The same for a thread that may wait. Not in a reactor.
  [[nodiscard]] Result<std::vector<Thing>> look(const Frame &frame) const;

  /// What it does, or what it has guessed.
  [[nodiscard]] Answers answers() const noexcept;
  /// What computes.
  [[nodiscard]] const std::shared_ptr<accel::Engine> &engine() const noexcept;

private:
  struct Shared;
  explicit Detector(std::shared_ptr<const Shared> shared) noexcept : shared_(std::move(shared)) {}
  std::shared_ptr<const Shared> shared_;
};

/// Boxes with names and scores in the picture, a colour for each label. `false` if it is not unique(), see draw_rect().
bool draw_things(Frame &frame, std::span<const Thing> things);

} // namespace qbuem::video
