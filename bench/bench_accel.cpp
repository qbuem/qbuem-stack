// What an engine adds to a model, and what the devices of this machine need.

#include <qbuem/accel/engine.hpp>
#include <qbuem/compat/print.hpp>
#include <qbuem/core/awaiters.hpp>
#include <qbuem/core/dispatcher.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <random>
#include <thread>
#include <vector>

using namespace qbuem;
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

namespace {

/// Does nothing, at once: what is left is the engine.
class Nothing final : public accel::Model {
public:
  Nothing() {
    inputs_ = {{.name = "in", .shape = {1}}};
    outputs_ = {{.name = "out", .shape = {1}}};
  }
  [[nodiscard]] std::string placement() const override { return "nowhere"; }

private:
  class NoWork final : public accel::Work {
    void start(accel::Done done) noexcept override { done(); }
  };
  Result<std::unique_ptr<accel::Work>> make_work(std::span<const std::span<std::byte>> /*in*/, std::span<const std::span<std::byte>> /*out*/) override {
    return std::make_unique<NoWork>();
  }
};

accel::Network network(std::size_t inputs, std::size_t wide) {
  std::mt19937 random(1);
  accel::Network n{.inputs = inputs};
  for (const std::size_t out : {wide, wide, std::size_t{8}}) {
    std::normal_distribution<float> value(0, 1.F / std::sqrt(static_cast<float>(inputs)));
    accel::Layer l{.outputs = out, .relu = out != 8};
    l.weights.resize(inputs * out);
    std::ranges::generate(l.weights, [&] { return value(random); });
    n.layers.push_back(std::move(l));
    inputs = out;
  }
  return n;
}

void report(std::string_view what, std::vector<double> &us) {
  std::ranges::sort(us);
  std::println("{:<44} p50 {:8.1f}  p99 {:8.1f}  most {:8.1f} us", what, us[us.size() / 2], us[us.size() * 99 / 100], us.back());
}

Task<void> paced(accel::Engine &e, std::string_view what, int times, Dispatcher &d) {
  std::vector<double> us;
  for (int i = 0; i < times; ++i) {
    co_await sleep(2ms);
    auto c = e.try_acquire();
    if (!c) continue;
    const auto begin = Clock::now();
    (void)co_await c->run();
    us.push_back(std::chrono::duration<double, std::micro>(Clock::now() - begin).count());
  }
  report(what, us);
  d.stop();
}
void run(accel::Engine &e, std::string_view what, int times = 500, bool busy = false) {
  Dispatcher d(1);
  if (busy) d.set_busy_poll(10ms);
  d.spawn(paced(e, what, times, d));
  d.run();
}

} // namespace

int main() {
  {
    const auto e = *accel::Engine::make(std::make_shared<Nothing>());
    constexpr int kTimes = 5'000'000;
    const auto measure = [&](std::string_view what) {
      const auto begin = Clock::now();
      for (int i = 0; i < kTimes; ++i) {
        auto c = e->try_acquire();
        (void)c->run().await_resume();
      }
      std::println("{:<44} {:.0f} ns", what, std::chrono::duration<double, std::nano>(Clock::now() - begin).count() / kTimes);
    };
    measure("context, empty run, and back");
    std::atomic<bool> stop{false};
    int injected = 0;
    std::jthread injector([&] {
      for (; !stop; ++injected) (void)e->inject(std::make_shared<Nothing>());
    });
    measure("the same while models are injected");
    stop = true;
    injector.join();
    std::println("  {} models injected meanwhile", injected);
  }
  std::println("\nOne run every 2 ms:");
  for (const std::size_t wide : {std::size_t{64}, std::size_t{1024}}) {
    const auto n = network(1024, wide);
    for (const auto &d : accel::devices()) {
      const auto model = d->load(n);
      if (!model) continue;
      const auto e = accel::Engine::make(*model);
      if (!e) continue;
      const std::string name = std::string(accel::name_of(d->kind())) + ", " + std::to_string(wide) + " wide";
      run(**e, name);
      run(**e, name + ", busy polling", 500, true);
      if (d->kind() != accel::Kind::Gpu) continue;
      const auto limited = accel::Engine::make(*model, {.contexts = 16, .deadline = 1ms});
      run(**limited, name + ", deadline 1 ms");
      run(**limited, name + ", deadline 1 ms, busy polling", 500, true);
      const auto s = (*limited)->stats();
      std::println("  late {}, refused {} of 1000", s.late, s.refused);
    }
  }
}
