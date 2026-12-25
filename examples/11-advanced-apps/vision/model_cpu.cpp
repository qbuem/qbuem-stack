// The network on the CPU. If it takes long it runs in threads of its own, so that the ones of the pipeline
// are not held up. If not, going there and back would take longer than the work.

#include "model.hpp"

#include <qbuem/core/offload_pool.hpp>

#include <algorithm>
#include <chrono>

namespace vision {
namespace {

class CpuModel final : public Model {
public:
  CpuModel(std::span<std::byte> frames, size_t stride) : frames_(frames), stride_(stride), out_(frames.size() / stride) {
    auto shortest = std::chrono::nanoseconds::max();
    for (int i = 0; i < 10; ++i) {
      const auto begin = std::chrono::steady_clock::now();
      compute(0);
      shortest = std::min<std::chrono::nanoseconds>(shortest, std::chrono::steady_clock::now() - begin);
    }
    if (shortest > std::chrono::microseconds(50)) threads_ = std::make_unique<qbuem::OffloadPool>(2);
  }

  [[nodiscard]] std::string_view name() const override { return threads_ ? "CPU, other threads" : "CPU"; }
  qbuem::Step<qbuem::Result<void>> infer(uint32_t slot) override {
    if (threads_) return elsewhere(slot);
    compute(slot);
    return qbuem::Result<void>{};
  }
  [[nodiscard]] std::span<const float, kQuarters> quarters(uint32_t slot) const override { return out_[slot].quarters; }
  [[nodiscard]] std::span<const float, kPlace> place(uint32_t slot) const override { return out_[slot].place; }

private:
  struct Out {
    std::array<float, kQuarters> quarters;
    std::array<float, kPlace> place;
  };

  qbuem::Task<qbuem::Result<void>> elsewhere(uint32_t slot) {
    co_await threads_->run([this, slot] { compute(slot); });
    co_return qbuem::Result<void>{};
  }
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
  std::unique_ptr<qbuem::OffloadPool> threads_;
};

} // namespace

std::unique_ptr<Model> make_cpu_model(std::span<std::byte> frames, size_t stride) {
  return std::make_unique<CpuModel>(frames, stride);
}
#ifndef __APPLE__ // there it is in model_metal.mm
std::unique_ptr<Model> make_gpu_model(std::span<std::byte> /*frames*/, size_t /*stride*/) { return nullptr; }
#endif

} // namespace vision
