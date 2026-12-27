#pragma once

/**
 * @file qbuem/accel/accel.hpp
 * @brief Neural networks on a CPU, GPU or NPU, with the same code for all of them.
 * @defgroup qbuem_accel Accelerators
 *
 * Link to `qbuem-stack::accel`.
 *
 * @code
 * auto device = accel::find(accel::Kind::Gpu);          // or Npu, or Cpu, which is always there
 * auto model = device->load(network);                   // or load_file("detector.mlpackage")
 *
 * accel::Pages in(4096), out(4096);                     // or memory shared with another process
 * auto job = (*model)->bind(in.bytes().first(...), out.bytes().first(...));
 *
 * Task<void> stage() {
 *   auto done = co_await job->run();                    // the thread does something else meanwhile
 *   use(out.as<float>());
 * }
 * @endcode
 *
 * | device | where | network | file |
 * |--------|-------|---------|------|
 * | CPU    | everywhere | yes | macOS: Core ML |
 * | GPU    | macOS, Apple silicon | Metal Performance Shaders Graph | Core ML |
 * | NPU    | macOS 14, Apple silicon | Core ML | Core ML |
 *
 * Other files with add_loader(). What the outputs of usual models mean: results.hpp.
 *
 * For another one implement Device, Model and Work, and call add_backend(). `Work::start()` is all that has to do with
 * waiting: begin, and call `done` from wherever the end becomes known.
 *
 * To give something to a GPU or an NPU and get it back takes long compared with a small network. measure() tells what is
 * the fastest here.
 */

#include <qbuem/common.hpp>
#include <qbuem/core/task.hpp>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace qbuem::accel {

/// What computes: the processor, the graphics unit, or the unit for neural networks.
enum class Kind : uint8_t { Cpu, Gpu, Npu };
/// "CPU", "GPU" or "NPU".
[[nodiscard]] std::string_view name_of(Kind kind) noexcept;

// ─── What is computed ─────────────────────────────────────────────────────────

/// `result = weights * input + bias`, and with `relu` nothing below 0.
struct Layer {
  /// How many numbers it gives. It takes as many as the layer before it gives.
  std::size_t outputs = 0;
  std::vector<float> weights{}; ///< A row of all inputs for each output, one after the other.
  std::vector<float> bias{};    ///< One for each output, or empty.
  bool relu = false; ///< Afterwards everything below 0 becomes 0.
};

/// Layers one after the other: what every device can do. Others come from a file.
struct Network {
  /// How many numbers the first layer takes.
  std::size_t inputs = 0;
  /// One after the other.
  std::vector<Layer> layers{};

  /// How many numbers the last layer gives, 0 if there is none.
  [[nodiscard]] std::size_t outputs() const noexcept { return layers.empty() ? 0 : layers.back().outputs; }
  /// Of all weights.
  [[nodiscard]] std::size_t bytes() const noexcept;
  /// Whether the sizes fit together.
  [[nodiscard]] bool valid() const noexcept;
};

/// What the numbers in a tensor are.
enum class Type : uint8_t { Float32, Float16, Int32, Uint8, Int64 };
/// Bytes that one number takes.
[[nodiscard]] std::size_t size_of(Type type) noexcept;

/// An input or output of a model.
struct Tensor {
  /// What the file calls it.
  std::string name{};
  /// How many in each direction, the outermost first.
  std::vector<std::size_t> shape{};
  /// What the numbers are.
  Type type = Type::Float32;
  /// Its size depends on what is in the input, such as the number of things found. `shape` is the largest: more is cut off, and
  /// if there are fewer the rest is 0.
  bool variable = false;
  /// A picture: Uint8 with the shape {height, width, 4}, which are blue, green, red and nothing; or {height, width}, gray.
  bool picture = false;

  /// Bytes that the whole tensor takes.
  [[nodiscard]] std::size_t bytes() const noexcept;
};

// ─── Memory ───────────────────────────────────────────────────────────────────

/// Bytes of a page of memory here.
[[nodiscard]] std::size_t page_size() noexcept;

/// Whole pages, set to 0. Memory that begins at a page need not be copied for a GPU that shares it with the CPU.
class Pages {
public:
  /// @throws std::bad_alloc
  explicit Pages(std::size_t bytes);

  /// All of it.
  [[nodiscard]] std::span<std::byte> bytes() const noexcept { return {data_.get(), size_}; }
  /// All of it as numbers of type `T`.
  template <typename T>
  [[nodiscard]] std::span<T> as() const noexcept {
    return {reinterpret_cast<T *>(data_.get()), size_ / sizeof(T)};
  }

private:
  struct Free {
    void operator()(std::byte *p) const noexcept;
  };
  std::unique_ptr<std::byte, Free> data_;
  std::size_t size_;
};

// ─── For devices ──────────────────────────────────────────────────────────────

namespace detail {
struct RunState;
}

/// Tells that the work is over. To be called once for each start, from any thread, also from within start().
class Done {
public:
  /// Over, with an error or without one.
  void operator()(std::error_code error = {}) const noexcept;

private:
  friend class Job;
  explicit Done(std::shared_ptr<detail::RunState> state) noexcept : state_(std::move(state)) {}
  std::shared_ptr<detail::RunState> state_;
};

/// What a device has to know to compute a model with certain memory. Made once, started often, never twice at a time.
/// It is not destroyed between start() and `done`.
class Work {
public:
  Work() = default;
  Work(const Work &) = delete;
  Work &operator=(const Work &) = delete;
  virtual ~Work() = default;
  /// Must not block for long.
  virtual void start(Done done) noexcept = 0;
};

// ─── For everybody ────────────────────────────────────────────────────────────

/**
 * @brief A model together with the memory that it reads and writes. For one user at a time.
 *
 * All that can be prepared is done by Model::bind(). For several inputs at the same time make several jobs.
 */
class [[nodiscard]] Job {
public:
  /// For devices: `work` can be started again and again, `keep` lives as long as the job.
  Job(std::shared_ptr<const void> keep, std::unique_ptr<Work> work);
  Job(Job &&) noexcept = default;
  Job &operator=(Job &&other) noexcept;
  Job(const Job &) = delete;
  Job &operator=(const Job &) = delete;
  /// Waits until the device does not use the memory any more.
  ~Job();

  /**
   * @brief Compute. The result is in the outputs when this gives one.
   *
   * It has begun when this returns. The coroutine goes on in the reactor where it was, or in some thread of the device if
   * there was none. It may be destroyed while it waits: the device goes on, and until it is done the job is busy.
   *
   * `device_or_resource_busy` if the last one is not over, or its result has not been awaited.
   */
  Step<Result<void>> run();
  /// The same for a thread that may wait. Not in a reactor.
  Result<void> run_blocking();
  /// Whether run() would say that it is busy.
  [[nodiscard]] bool busy() const noexcept;

private:
  void wait() const noexcept;
  bool begin();

  std::shared_ptr<const void> keep_;
  std::unique_ptr<Work> work_;
  std::shared_ptr<detail::RunState> state_;
};

/// Something a device is ready to compute. May be used by several threads.
class Model : public std::enable_shared_from_this<Model> {
public:
  Model() = default;
  Model(const Model &) = delete;
  Model &operator=(const Model &) = delete;
  virtual ~Model() = default;

  /// What it takes, in the order in which bind() wants the memory.
  [[nodiscard]] const std::vector<Tensor> &inputs() const noexcept { return inputs_; }
  /// What it gives, in the order in which bind() wants the memory.
  [[nodiscard]] const std::vector<Tensor> &outputs() const noexcept { return outputs_; }
  /// What the classes are called, in the order of the output, if the file says it.
  [[nodiscard]] const std::vector<std::string> &labels() const noexcept { return labels_; }
  /// Where it will really be computed, as far as that is known: a system may give an NPU's work to the CPU.
  [[nodiscard]] virtual std::string placement() const = 0;
  /// Bytes that it takes, about: those of its weights. A device may need more.
  [[nodiscard]] std::size_t memory() const noexcept { return memory_; }

  /**
   * @brief Prepare to compute with this memory: one piece for each input and output, of exactly Tensor::bytes().
   *
   * The memory must stay until the job is gone. It is not copied if the device can use it where it is; for that it should
   * begin at a page. `invalid_argument` if the sizes are wrong.
   */
  Result<Job> bind(std::span<const std::span<std::byte>> inputs, std::span<const std::span<std::byte>> outputs);
  /// For one input and one output.
  Result<Job> bind(std::span<std::byte> input, std::span<std::byte> output) { return bind({&input, 1}, {&output, 1}); }

protected:
  /// To be written for a device: prepare a run with memory that has the right sizes, see bind().
  virtual Result<std::unique_ptr<Work>> make_work(std::span<const std::span<std::byte>> inputs,
                                                  std::span<const std::span<std::byte>> outputs) = 0;
  /// For inputs(), filled by the device.
  std::vector<Tensor> inputs_;
  /// For outputs(), filled by the device.
  std::vector<Tensor> outputs_;
  /// For labels(), filled by the device.
  std::vector<std::string> labels_;
  /// For memory(), filled by the device.
  std::size_t memory_ = 0;
};

/// How a model is read from a file, see Device::load_file().
struct FileOptions {
  /// For inputs that allow several sizes, by their name. Without it: what the file has as usual, and one item at a time.
  /// For an output, how much room there is for one that Tensor::variable would not be right about: the largest that is wanted.
  std::map<std::string, std::vector<std::size_t>> shapes{};
  std::size_t most_rows = 100; ///< Of an output that is Tensor::variable.
  /// A directory for what the system makes of the file, so that it need not do so each time. Empty: it does. Core ML.
  std::string cache{};
  std::string *why = nullptr;  ///< If it fails, what the system says about it.
};

/// Something that computes neural networks. From devices() or find(), or a class of your own, see add_backend().
class Device {
public:
  Device() = default;
  Device(const Device &) = delete;
  Device &operator=(const Device &) = delete;
  virtual ~Device() = default;

  /// What it is.
  [[nodiscard]] virtual Kind kind() const noexcept = 0;
  /// What the system calls it, for people.
  [[nodiscard]] virtual std::string_view name() const noexcept = 0;

  /// Get ready to compute it, which can take from milliseconds to seconds, and blocks. The network is not needed after it.
  virtual Result<std::shared_ptr<Model>> load(const Network &network) = 0;
  /**
   * @brief The same with a file: `.mlmodel`, `.mlpackage` or `.mlmodelc` on macOS, others as add_loader() says.
   *
   * The model is tried once, so that the first real run is not the slow one, and the sizes of all outputs are known.
   * `not_supported` if this device does not read such files, or the model has something that is no array.
   */
  Result<std::shared_ptr<Model>> load_file(const std::string &path, const FileOptions &options = {});

protected:
  /// To be written for a device that reads files itself. As it is here it gives `not_supported`.
  virtual Result<std::shared_ptr<Model>> read_file(const std::string &path, const FileOptions &options);
};

/// Gives the devices it finds.
using Backend = std::function<std::vector<std::shared_ptr<Device>>()>;
/// For devices that this library does not know. They come before its own.
void add_backend(Backend backend);
/// For files whose name ends with `ending`, for all devices. It gets the device for which it is.
using Loader = std::function<Result<std::shared_ptr<Model>>(Kind kind, const std::string &path, const FileOptions &options)>;
/// Register such a loader.
void add_loader(std::string ending, Loader loader);
/// All there are. The last one is the CPU.
[[nodiscard]] std::vector<std::shared_ptr<Device>> devices();
/// The first one of that kind, or null.
[[nodiscard]] std::shared_ptr<Device> find(Kind kind);

/// What measure() found out about one device.
struct Measured {
  /// The device.
  std::shared_ptr<Device> device;
  /// The model, loaded there and ready to be used.
  std::shared_ptr<Model> model{};
  std::chrono::nanoseconds typical{}; ///< Half of the runs were faster.
};
/**
 * @brief Load it on each of the devices and try. The fastest is first; those that cannot do it are not there.
 *
 * @param pause Between two runs: as in the program later, because a GPU or NPU that has nothing to do goes to sleep, and is
 *              slower then.
 *
 * Blocks for `devices * runs * pause` and longer.
 */
[[nodiscard]] std::vector<Measured> measure(const Network &network, std::span<const std::shared_ptr<Device>> devices,
                                            std::chrono::nanoseconds pause, int runs = 40);
/// The same with a file. The inputs are 0, which hardly any network computes faster than something else.
[[nodiscard]] std::vector<Measured> measure(const std::string &path, std::span<const std::shared_ptr<Device>> devices,
                                            std::chrono::nanoseconds pause, int runs = 40, const FileOptions &options = {});

} // namespace qbuem::accel
