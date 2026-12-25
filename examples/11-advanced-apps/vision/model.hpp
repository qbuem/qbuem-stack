#pragma once
// What the program needs of a neural network, whatever computes it. See vision_example.cpp.

#include <qbuem/common.hpp>
#include <qbuem/core/task.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string_view>
#include <vector>

namespace vision {

constexpr size_t kWidth = 32; ///< Pixels, one float each. The height too.
constexpr size_t kPixels = kWidth * kWidth;
constexpr size_t kCells = 8; ///< The hidden layer: 8 x 8 cells of 4 x 4 pixels.
constexpr size_t kHidden = kCells * kCells;
constexpr size_t kQuarters = 4;
constexpr size_t kPlace = 3;

/// Two layers and two outputs: hidden = relu(pixels * first - kThreshold), quarters = hidden * quarter,
/// place = hidden * place. The weights are made by hand, so that the right answer is known; one would load them otherwise.
struct Weights {
  static constexpr float kThreshold = 0.1F; ///< Below this a cell is only noise.
  std::vector<float> first = std::vector<float>(kPixels * kHidden);
  std::vector<float> quarter = std::vector<float>(kHidden * kQuarters);
  std::vector<float> place = std::vector<float>(kHidden * kPlace); ///< Brightness, and it times x and times y.

  Weights() {
    for (size_t p = 0; p < kPixels; ++p) first[p * kHidden + p / kWidth / 4 * kCells + p % kWidth / 4] = 1.F / 16;
    for (size_t h = 0; h < kHidden; ++h) {
      const size_t x = h % kCells;
      const size_t y = h / kCells;
      quarter[h * kQuarters + y / 4 * 2 + x / 4] = 1;
      place[h * kPlace] = 1;
      place[h * kPlace + 1] = static_cast<float>(x);
      place[h * kPlace + 2] = static_cast<float>(y);
    }
  }
};

class Model {
public:
  Model() = default;
  Model(const Model &) = delete;
  Model &operator=(const Model &) = delete;
  virtual ~Model() = default;

  [[nodiscard]] virtual std::string_view name() const = 0;
  /// Of the frame in this slot. A Step is a result that is there already, or a task that will give it: then
  /// the thread does something else meanwhile. Several slots at the same time are possible.
  virtual qbuem::Step<qbuem::Result<void>> infer(uint32_t slot) = 0;
  /// The outputs, after infer() and until the next one of the slot.
  [[nodiscard]] virtual std::span<const float, kQuarters> quarters(uint32_t slot) const = 0;
  [[nodiscard]] virtual std::span<const float, kPlace> place(uint32_t slot) const = 0;
};

/// `frames` begins at a page, and slot `i` at `i * stride` bytes, also a whole number of pages.
std::unique_ptr<Model> make_cpu_model(std::span<std::byte> frames, size_t stride);
/// Null if there is no GPU that the program knows to use.
std::unique_ptr<Model> make_gpu_model(std::span<std::byte> frames, size_t stride);

} // namespace vision
