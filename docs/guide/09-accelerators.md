# Neural networks on CPU, GPU and NPU

Link to `qbuem-stack::accel`. The same code runs on all of them; what there is on a machine is found at run time.

| Device | Where | Layers given as `Network` | Files |
|--------|-------|---------------------------|-------|
| CPU | everywhere | own loops | macOS: Core ML |
| GPU | macOS, Apple silicon | Metal Performance Shaders Graph | Core ML |
| NPU | macOS 14 or later, Apple silicon | Core ML | Core ML |

There is nothing for the GPUs of Linux yet; see [another device](#another-device). Files are `.mlmodel`, `.mlpackage` and
`.mlmodelc`. Loading is only tested with small networks of dense layers, not with large models.

Core ML itself decides where it computes a layer, and gives small ones to the CPU although the NPU was asked for.
`Model::placement()` says what it has planned.

## Three steps

```cpp
#include <qbuem/accel/accel.hpp>

Task<float> look(accel::Job &job, accel::Pages &out) {
  // The thread goes on with other work until the device is ready.
  const auto done = co_await job.run();
  co_return done ? out.as<float>()[0] : 0;
}

int main() {
  accel::Network network{.inputs = 2, .layers = {{.outputs = 1, .weights = {0.5F, 0.5F}}}};
  auto device = accel::find(accel::Kind::Gpu);
  if (!device) device = accel::find(accel::Kind::Cpu); // always there
  auto model = device->load(network);                  // slow: before the work begins, or in an OffloadPool
  if (!model) return 1;

  accel::Pages in(8), out(4);
  auto job = (*model)->bind(in.bytes().first(8), out.bytes().first(4));
  return job && job->run_blocking() ? 0 : 1;
}
```

`bind()` prepares all that can be prepared. The device uses the memory where it is if it begins at a page, also if it is
shared with another process: a camera can write into it, and nobody copies the picture.

`accel::measure()` tries a network on several devices and gives the fastest first. Do that: to give work to a GPU and get it
back takes about 0.5 ms on an M1 Pro however little it is, and a small network is done on the CPU long before.

## In a pipeline: `Engine`

```cpp
#include <qbuem/accel/engine.hpp>

Task<Result<float>> stage(accel::Engine &engine, float value) {
  auto context = engine.try_acquire();                 // never waits
  if (!context) co_return std::unexpected(std::make_error_code(std::errc::device_or_resource_busy));
  context->input<float>()[0] = value;
  if (auto r = co_await context->run(); !r) co_return std::unexpected(r.error()); // timed_out after the deadline
  co_return context->output<float>()[0];
}

Result<std::shared_ptr<accel::Engine>> prepare(std::shared_ptr<accel::Model> model) {
  auto budget = std::make_shared<accel::Budget>(512 << 20); // for all engines that get it
  return accel::Engine::make(model, {.contexts = 4, .deadline = 2ms, .budget = budget});
}
```

- **Contexts** are the memory and the prepared job of one run. All are made at the beginning.
- **The deadline** limits how long the coroutine waits, not how long the device works: that cannot be interrupted. A context
  whose device is late is not given out before it is ready. It is as exact as the timers of the reactor; on macOS a thread
  that sleeps is sometimes woken a millisecond late, once in our measurements 20. With `set_busy_poll()` the latest of 2000
  runs with a deadline of 1 ms took 1.0 ms.
- **`inject(model)`** replaces the model while everything runs. The new one is loaded and tried first; runs that have begun
  end with the old one, and if something fails that stays. It may be a model of another device.
- **`compete(model)`** computes some inputs of the running program with both models, and says how long each took and
  how much the outputs differ.
- **`stats()`**: runs, late, failed, refused, memory, p50 and p99.

`inject()`, `compete()`, `load()` and `make()` block. Call them in a thread that may wait:

```cpp
Task<void> improve(accel::Engine &engine, accel::Device &device, std::string file, OffloadPool &threads) {
  co_await threads.run([&engine, &device, file] {
    const auto model = device.load_file(file);
    if (!model) return;
    const auto verdict = engine.compete(*model);
    if (verdict && verdict->better()) (void)engine.inject(*model);
  });
}
```

### Two devices for one question

```cpp
Task<Result<float>> ask(accel::Engine &gpu, accel::Engine &cpu, float value) {
  auto a = gpu.try_acquire();
  auto b = cpu.try_acquire();
  if (!a || !b) co_return std::unexpected(std::make_error_code(std::errc::device_or_resource_busy));
  std::array<accel::Context, 2> both{std::move(*a), std::move(*b)};
  for (auto &c : both) c.input<float>()[0] = value;
  // The CPU is asked if the GPU has not answered after 1.5 ms. The first answer counts.
  const auto winner = co_await accel::race(both, 1500us);
  if (!winner) co_return std::unexpected(winner.error());
  co_return both[*winner].output<float>()[0];
}
```

## Another device

Three small classes. All that has to do with coroutines, deadlines and memory that is still in use is done by `Job`.

```cpp
#include <qbuem/accel/accel.hpp>

class MyWork final : public accel::Work {
public:
  // Give it to the device, and call done() when it is ready: once, from any thread.
  void start(accel::Done done) noexcept override { done(); }
};
class MyModel final : public accel::Model {
public:
  explicit MyModel(const accel::Network &n) {
    inputs_ = {{.name = "in", .shape = {n.inputs}}};
    outputs_ = {{.name = "out", .shape = {n.outputs()}}};
    memory_ = n.bytes();
  }
  std::string placement() const override { return "my device"; }

private:
  Result<std::unique_ptr<accel::Work>> make_work(std::span<const std::span<std::byte>> in,
                                                 std::span<const std::span<std::byte>> out) override {
    return std::make_unique<MyWork>();
  }
};
class MyDevice final : public accel::Device {
public:
  accel::Kind kind() const noexcept override { return accel::Kind::Npu; }
  std::string_view name() const noexcept override { return "mine"; }
  Result<std::shared_ptr<accel::Model>> load(const accel::Network &n) override {
    if (!n.valid()) return std::unexpected(std::make_error_code(std::errc::invalid_argument));
    return std::make_shared<MyModel>(n);
  }
};

int main() {
  accel::add_backend([] { return std::vector<std::shared_ptr<accel::Device>>{std::make_shared<MyDevice>()}; });
  return accel::find(accel::Kind::Npu)->name() == "mine" ? 0 : 1;
}
```

## Numbers

M1 Pro, macOS, `bench/bench_accel`, one run every 2 ms, 1024 inputs and three layers, p50 / p99 in µs:

| | 64 wide | 64 wide, `set_busy_poll()` | 1024 wide | 1024 wide, `set_busy_poll()` |
|---|---|---|---|---|
| CPU | 16 / 101 | 6.5 / 23 | 419 / 2197 | 200 / 369 |
| NPU | 107 / 959 (Core ML used the CPU) | 38 / 90 (CPU) | 856 / 3089 | 522 / 720 |
| GPU | 844 / 2588 | 547 / 712 | 938 / 2360 | 619 / 903 |
| GPU, deadline 1 ms | 847 / 2029 | 550 / 842 | 902 / 1624 | 619 / 769 |

An `Engine` adds about 100 ns to a run, also while another thread injects one model after the other.

A complete program with a camera, motion sensors, two devices and models that change:
[perception](https://github.com/qbuem/qbuem-stack/tree/main/examples/11-advanced-apps/perception/perception_example.cpp).
