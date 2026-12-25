#pragma once

/**
 * @file qbuem/accel/results.hpp
 * @brief What the outputs of usual neural networks for pictures mean: classes, and boxes around things.
 * @ingroup qbuem_accel
 *
 * @code
 * for (const auto &c : accel::best(context->output<float>(), 3)) println("{} {:.2f}", model.labels()[c.label], c.score);
 *
 * auto boxes = accel::yolo_boxes(context->output<float>(), {.kind = accel::Yolo::Rows, .classes = 80, .width = 640, .height = 640});
 * accel::keep_best(boxes);                                // one for each thing
 * @endcode
 *
 * Nothing here belongs to a device. Numbers that are no numbers are never a result.
 */

#include <qbuem/common.hpp>

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace qbuem::accel {

/// Numbers of 16 bits, for inputs and outputs that are Type::Float16. The nearest there is; too large ones become infinite.
void widen(std::span<const uint16_t> from, std::span<float> to) noexcept;  ///< As many as fit into `to`.
void narrow(std::span<const float> from, std::span<uint16_t> to) noexcept; ///< As many as fit into `to`.

/// A class and how likely it is.
struct Class {
  /// Its number, see Model::labels().
  std::size_t label = 0;
  /// As the network gave it.
  float score = 0;
};
/// The largest ones, the best first.
[[nodiscard]] std::vector<Class> best(std::span<const float> scores, std::size_t most = 5);
/// From any numbers to shares of 1, for networks that end without it.
void softmax(std::span<float> scores) noexcept;

/// Something in a picture. In shares of the width and height of the network's input: from 0 to 1.
struct Box {
  float x = 0; ///< Left.
  float y = 0; ///< Above.
  float width = 0; ///< To the right of `x`.
  float height = 0; ///< Downwards from `y`.
  /// How sure the network is.
  float score = 0;
  /// Of its class, see Model::labels().
  std::size_t label = 0;
};
/// How much two have in common: the area of both divided by the area of either.
[[nodiscard]] float overlap(const Box &a, const Box &b) noexcept;
/// Of boxes with the same label that overlap more than that, only the best stays ("NMS"). The best comes first.
void keep_best(std::vector<Box> &boxes, float most_overlap = 0.45F, std::size_t most = 100);

/// How the output of a detector of the YOLO family is laid out.
enum class Yolo : uint8_t {
  Rows,    ///< Version 5 and 7: a row {x, y, width, height, any, classes...} for each box.
  Columns, ///< Version 8, 9 and 11: {4 + classes} rows, a column for each box, and no `any`.
  Grid,    ///< YOLOX: as Rows, but the numbers are relative to a grid of 8, 16 and 32 pixels.
};
/// For yolo_boxes().
struct YoloOptions {
  /// The layout.
  Yolo kind = Yolo::Rows;
  /// How many the network knows.
  std::size_t classes = 80;
  std::size_t width = 640; ///< Of the network's input, in pixels.
  std::size_t height = 640; ///< The same.
  float least = 0.25F;     ///< Score.
};
/// Before keep_best(). `invalid_argument` if the size of the output does not fit.
[[nodiscard]] Result<std::vector<Box>> yolo_boxes(std::span<const float> output, const YoloOptions &options);

/// How four numbers say where a box is.
enum class Corners : uint8_t {
  Middle, ///< x and y of the middle, width, height. Core ML's detectors.
  Yx,     ///< y and x of the upper left corner, y and x of the lower right. TensorFlow's detectors.
  Xy,     ///< The same with x first.
};
/// For networks that have one output with four numbers for each box, from 0 to 1, and one with a score for each class and box.
[[nodiscard]] Result<std::vector<Box>> boxes_of(std::span<const float> where, std::span<const float> scores, Corners corners, float least = 0.25F);

} // namespace qbuem::accel
