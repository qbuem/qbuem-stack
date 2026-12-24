// The network on the CPU, in threads that may be busy for long, so that the ones of the pipeline are not.

#include "model.hpp"

#include <qbuem/core/offload_pool.hpp>

#include <algorithm>

namespace vision {
namespace {

class CpuModel final : public Model {
public:
  CpuModel(std::span<std::byte> frames, size_t stride) : frames_(frames), stride_(stride), out_(frames.size() / stride) {}

  [[nodiscard]] std::string_view name() const override { return "CPU"; }
  qbuem::Task<qbuem::Result<void>> infer(uint32_t slot) override {
    co_await threads_.run([this, slot] { compute(slot); });
    co_return qbuem::Result<void>{};
  }
  [[nodiscard]] std::span<const float, kQuarters> quarters(uint32_t slot) const override { return out_[slot].quarters; }
  [[nodiscard]] std::span<const float, kPlace> place(uint32_t slot) const override { return out_[slot].place; }

private:
  struct Out {
    std::array<float, kQuarters> quarters;
    std::array<float, kPlace> place;
  };

  void compute(uint32_t slot) {
    const auto *pixels = reinterpret_cast<const float *>(frames_.data() + slot * stride_);
    std::array<float, kHidden> hidden{};
    for (size_t p = 0; p < kPixels; ++p)
      for (size_t h = 0; h < kHidden; ++h) hidden[h] += pixels[p] * weights_.first[p * kHidden + h];
    Out &out = out_[slot] = {};
    for (size_t h = 0; h < kHidden; ++h) {
      const float v = std::max(hidden[h] - Weights::kThreshold, 0.F);
      for (size_t i = 0; i < kQuarters; ++i) out.quarters[i] += v * weights_.quarter[h * kQuarters + i];
      for (size_t i = 0; i < kPlace; ++i) out.place[i] += v * weights_.place[h * kPlace + i];
    }
  }

  std::span<std::byte> frames_;
  size_t stride_;
  Weights weights_;
  std::vector<Out> out_;
  qbuem::OffloadPool threads_{2};
};

} // namespace

std::unique_ptr<Model> make_cpu_model(std::span<std::byte> frames, size_t stride) {
  return std::make_unique<CpuModel>(frames, stride);
}
#ifndef __APPLE__ // there it is in model_metal.mm
std::unique_ptr<Model> make_model(std::span<std::byte> frames, size_t stride) { return make_cpu_model(frames, stride); }
#endif

} // namespace vision
