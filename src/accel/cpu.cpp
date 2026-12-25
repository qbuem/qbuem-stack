// The CPU. If a network takes long it is computed in threads of its own, so that the reactor is not held up. If not, going
// there and back would take longer than the work.

#include "backends.hpp"

#include <qbuem/core/offload_pool.hpp>

#include <algorithm>
#include <array>
#include <chrono>

namespace qbuem::accel::detail {
namespace {

/// Several sums side by side, which the compiler makes vectors of. One sum it must not split: the result would change.
float dot(const float *a, const float *b, std::size_t n) noexcept {
  constexpr std::size_t kLanes = 16;
  std::array<float, kLanes> sums{};
  std::size_t i = 0;
  for (; i + kLanes <= n; i += kLanes)
    for (std::size_t k = 0; k < kLanes; ++k) sums[k] += a[i + k] * b[i + k];
  float sum = 0;
  for (const float s : sums) sum += s;
  for (; i < n; ++i) sum += a[i] * b[i];
  return sum;
}

class CpuModel final : public Model {
public:
  CpuModel(Network network, OffloadPool &threads) : network_(std::move(network)), threads_(threads) {
    inputs_ = {{.name = "input", .shape = {network_.inputs}}};
    outputs_ = {{.name = "output", .shape = {network_.outputs()}}};
    memory_ = network_.bytes();
    for (const Layer &l : network_.layers) widest_ = std::max(widest_, l.outputs);

    const std::vector<float> in(network_.inputs);
    std::vector<float> out(network_.outputs());
    std::vector<float> scratch(2 * widest_);
    auto shortest = std::chrono::nanoseconds::max();
    for (int i = 0; i < 5; ++i) {
      const auto begin = std::chrono::steady_clock::now();
      compute(in.data(), out.data(), scratch.data());
      shortest = std::min<std::chrono::nanoseconds>(shortest, std::chrono::steady_clock::now() - begin);
    }
    elsewhere_ = shortest > std::chrono::microseconds(25);
  }

  [[nodiscard]] std::string placement() const override { return elsewhere_ ? "CPU, other threads" : "CPU, at once"; }

private:
  class CpuWork final : public Work {
  public:
    CpuWork(const CpuModel &model, const std::byte *in, std::byte *out)
        : model_(model), in_(reinterpret_cast<const float *>(in)), out_(reinterpret_cast<float *>(out)), scratch_(2 * model.widest_) {}
    void start(Done done) noexcept override {
      if (!model_.elsewhere_) {
        model_.compute(in_, out_, scratch_.data());
        return done();
      }
      try {
        if (!model_.threads_.submit([this, done] {
              model_.compute(in_, out_, scratch_.data());
              done();
            }))
          done(std::make_error_code(std::errc::operation_canceled));
      } catch (...) {
        done(std::make_error_code(std::errc::resource_unavailable_try_again));
      }
    }

  private:
    const CpuModel &model_;
    const float *in_;
    float *out_;
    std::vector<float> scratch_;
  };

  Result<std::unique_ptr<Work>> make_work(std::span<const std::span<std::byte>> in, std::span<const std::span<std::byte>> out) override {
    return std::make_unique<CpuWork>(*this, in[0].data(), out[0].data());
  }

  void compute(const float *in, float *out, float *scratch) const noexcept {
    std::size_t inputs = network_.inputs;
    for (std::size_t i = 0; i < network_.layers.size(); ++i) {
      const Layer &l = network_.layers[i];
      float *const to = i + 1 == network_.layers.size() ? out : scratch + i % 2 * widest_;
      for (std::size_t o = 0; o < l.outputs; ++o) {
        const float sum = dot(in, l.weights.data() + o * inputs, inputs) + (l.bias.empty() ? 0.F : l.bias[o]);
        to[o] = l.relu ? std::max(sum, 0.F) : sum;
      }
      in = to;
      inputs = l.outputs;
    }
  }

  Network network_;
  OffloadPool &threads_;
  std::size_t widest_ = 0;
  bool elsewhere_ = false;
};

class Cpu final : public Device {
public:
  [[nodiscard]] Kind kind() const noexcept override { return Kind::Cpu; }
  [[nodiscard]] std::string_view name() const noexcept override { return "CPU"; }
  Result<std::shared_ptr<Model>> load(const Network &network) override {
    if (!network.valid()) return std::unexpected(std::make_error_code(std::errc::invalid_argument));
    return std::make_shared<CpuModel>(network, threads_);
  }
#ifdef __APPLE__
  Result<std::shared_ptr<Model>> read_file(const std::string &path, const FileOptions &options) override { return load_core_ml(path, Kind::Cpu, options); }
#endif

private:
  OffloadPool threads_;
};

} // namespace

std::shared_ptr<Device> cpu_device() {
  // Never destroyed: a job may end in one of its threads and be the last user.
  static auto *const device = new std::shared_ptr<Device>(std::make_shared<Cpu>()); // NOLINT(cppcoreguidelines-owning-memory)
  return *device;
}

} // namespace qbuem::accel::detail
