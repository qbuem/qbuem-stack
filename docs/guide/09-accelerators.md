# Neural networks on CPU, GPU and NPU

Link to `qbuem-stack::accel`. The same code runs on all of them; what there is on a machine is found at run time.

| Device | Where | Layers given as `Network` | Files |
|--------|-------|---------------------------|-------|
| CPU | everywhere | own loops | macOS: Core ML; ONNX |
| GPU | macOS, Apple silicon | Metal Performance Shaders Graph | Core ML; ONNX |
| NPU | macOS 14 or later, Apple silicon | Core ML | Core ML; ONNX |

`.mlmodel`, `.mlpackage` and `.mlmodelc` are read by macOS. `.onnx` needs [an option](#onnx). For the GPUs of Linux there is only
ONNX Runtime with CUDA, which we have not tried, or [a device of your own](#another-device).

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

## Models from files

```cpp
#include <qbuem/accel/accel.hpp>

Result<std::shared_ptr<accel::Model>> get(accel::Device &device) {
  std::string why;
  auto model = device.load_file("detector.mlpackage", {.cache = "/var/cache/my_program", .why = &why});
  if (!model) std::fprintf(stderr, "%s\n", why.c_str());  // what the system says about it
  return model;
}
```

- **Inputs and outputs** are `Tensor`s with a name, a shape and a type. A **picture** for Core ML is `Uint8` with the shape
  {height, width, 4}: blue, green, red and one byte that nobody looks at. Doubles of Core ML are given as `Float32`. For `Float16` there
  are `accel::narrow()` and `accel::widen()`. Inputs that may be left out are left out.
- **Any size?** Then say which: `.shapes = {{"input", {1, 3, 640, 640}}}`. If only the number of items is open, it is one.
- **Outputs without a fixed size**, such as the boxes that were found, have `variable` and room for `most_rows`; the rest is 0. More is cut off.
- **`labels()`** has the names of the classes, if the file has them: Core ML's classifiers, and `.onnx` files of Ultralytics.
- **`cache`**: Core ML compiles a file before it can be used. With a directory it does so once for each file and version of the system.
- The model is computed once while it is loaded. So the first real run is not the slow one, and a model that does not work here is
  refused here.

Sequences, dictionaries that are not the scores of classes, and models with a state are `not_supported`.

`accel::measure("detector.mlpackage", accel::devices(), 10ms)` tells on which device this one is the fastest. It differs: see
[the numbers](#numbers).

### ONNX

Link to `qbuem-stack::accel-onnx`, which is there with `-DQBUEM_ONNX=ON`. It needs [ONNX Runtime](https://github.com/microsoft/onnxruntime/releases)
1.24 or later; tell CMake with `-DOnnxRuntime_ROOT=DIRECTORY` where its archive has been unpacked.

```cpp
#include <qbuem/accel/onnx.hpp>

int main() {
  accel::use_onnx();                                                  // first of all, before there are threads
  auto model = accel::find(accel::Kind::Cpu)->load_file("yolov8n.onnx", {.threads = 4});
}
```

- **It sends nothing home.** The official builds of ONNX Runtime send data about their use to Microsoft unless they are told not to.
  `use_onnx()` tells them, before anything of it runs, unless you have set `ORT_DISABLE_TELEMETRY` yourself.
- On macOS `Kind::Gpu` and `Kind::Npu` compute through Core ML, and what that cannot do is done on the CPU. `placement()` says how
  many operations are where.
- Other hardware: `.provider = "CUDA"`, `"TensorRT"`, `"ROCM"`, `"OpenVINO"` and so on, if this ONNX Runtime has it. One that does not
  work is an error; it does not become a slow model without a word. **None of these has been tried by us.**
- `.spin = true` makes a run on the CPU 10 to 20 % faster, and took up to four times the processor time.

### What is in the picture

`video::Detector` does all of it, from the frame to boxes with names. Link to `qbuem-stack::video-detect`.

```cpp
#include <qbuem/video/detect.hpp>

Task<void> look(video::Detector &detector, video::Frame frame) {
  const auto things = co_await detector(frame);
  if (!things) co_return; // device_or_resource_busy, timed_out, ...
  for (const video::Thing &t : *things) std::printf("%.*s %.2f at %u, %u\n", int(t.name.size()), t.name.data(), t.score, t.where.x, t.where.y);
  video::draw_things(frame, *things);
}

Result<video::Detector> prepare(OffloadPool &threads) {
  const auto model = accel::find(accel::Kind::Cpu)->load_file("detector.mlpackage");
  if (!model) return std::unexpected(model.error());
  const auto engine = accel::Engine::make(*model, {.contexts = 3, .deadline = 50ms});
  if (!engine) return std::unexpected(engine.error());
  return video::Detector::make(*engine, threads);
}
```

It knows by the outputs which kind of network it is: YOLO 5, 7, 8, 9, 11 and YOLOX, detectors for Core ML with `coordinates` and
`confidence`, those of TensorFlow, and classifiers. Tried with real files of YOLO 5n, 8n, YOLOX nano, YOLOv3 tiny, MobileNet v2,
ResNet 50, FastViT and SSD MobileNet. How a network wants its colours no file says: look at its description, and set `mean`, `deviation` and
`bgr`. If the answers are poor, this is the first thing to check.

For anything else there are the parts: `video::ToTensor` makes the input, and `accel/results.hpp` has `best()`, `softmax()`, `yolo_boxes()`,
`boxes_of()` and `keep_best()`.

[detector](https://github.com/qbuem/qbuem-stack/tree/main/examples/11-advanced-apps/detector/detector_example.cpp) is a complete program:
`detector_example yolov8n.onnx dog.jpg out=seen.jpg`, or with `camera:`.

Models to begin with: [Apple's](https://developer.apple.com/machine-learning/models/), the
[ONNX Model Zoo](https://huggingface.co/onnxmodelzoo), [YOLOX](https://github.com/Megvii-BaseDetection/YOLOX/releases). Mind their licences:
those of Ultralytics (YOLO 5, 8, 11) are under the AGPL.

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

Real models with `video::Detector`: from a frame of 1280 x 720 to the boxes, 30 times a second, p50 / p99 in ms. One or two other programs
were using a core each meanwhile.

| | CPU | GPU | NPU |
|---|---|---|---|
| MobileNet v2, Core ML | 9.8 / 10.8 | 5.8 / 7.5 | 3.0 / 3.5 |
| ResNet 50, Core ML | 14.3 / 14.9 | 9.6 / 13.0 | 4.3 / 5.0 |
| YOLOv3 tiny, Core ML | 11.9 / 12.7 | 13.2 / 16.0 | 7.7 / 8.6 |
| YOLOv8n, ONNX | 42.9 / 45.9 | 11.5 / 14.7 | 24.2 / 25.4 |
| YOLOX nano, ONNX | 13.9 / 16.9 | 6.5 / 8.5 | 13.4 / 14.2 |

One after the other without a pause most are faster, because the devices do not go to sleep: MobileNet on the NPU 1.4 ms, ResNet 50 2.7 ms.
Core ML or ONNX Runtime called directly need the same, within 0.4 ms.

A complete program with a camera, motion sensors, two devices and models that change:
[perception](https://github.com/qbuem/qbuem-stack/tree/main/examples/11-advanced-apps/perception/perception_example.cpp).
