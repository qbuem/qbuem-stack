// The GPU of a Mac with Apple silicon, by Metal Performance Shaders Graph. It uses the same memory as the CPU:
// newBufferWithBytesNoCopy only says where that is.

#include "backends.hpp"

#import <Metal/Metal.h>
#import <MetalPerformanceShadersGraph/MetalPerformanceShadersGraph.h>

#include <algorithm>
#include <atomic>
#include <cstring>

namespace qbuem::accel::detail {
namespace {

/// Metal blocks the thread that wants one more than this.
constexpr int kMaxAtOnce = 1024;

struct Gpu {
  id<MTLDevice> device;
  id<MTLCommandQueue> queue;
  dispatch_queue_t helper; ///< To write down the commands takes 60 to 150 us, too long for a reactor.
  std::atomic<int> running{0};
};

MPSShape *row(std::size_t n) { return @[ @1, @(n) ]; }

class MetalModel final : public Model {
public:
  MetalModel(const Network &network, std::shared_ptr<Gpu> gpu) : gpu_(std::move(gpu)) {
    inputs_ = {{.name = "input", .shape = {network.inputs}}};
    outputs_ = {{.name = "output", .shape = {network.outputs()}}};
    memory_ = network.bytes();
    MPSGraph *graph = [MPSGraph new];
    MPSGraphTensor *const in = [graph placeholderWithShape:row(network.inputs) dataType:MPSDataTypeFloat32 name:@"input"];
    MPSGraphTensor *x = in;
    std::size_t inputs = network.inputs;
    const auto constant = [&](const std::vector<float> &v, MPSShape *shape) {
      return [graph constantWithData:[NSData dataWithBytes:v.data() length:v.size() * sizeof(float)] shape:shape dataType:MPSDataTypeFloat32];
    };
    for (const Layer &l : network.layers) {
      // The graph multiplies row * matrix, so the matrix has to be turned around.
      std::vector<float> turned(l.weights.size());
      for (std::size_t o = 0; o < l.outputs; ++o)
        for (std::size_t i = 0; i < inputs; ++i) turned[i * l.outputs + o] = l.weights[o * inputs + i];
      x = [graph matrixMultiplicationWithPrimaryTensor:x secondaryTensor:constant(turned, @[ @(inputs), @(l.outputs) ]) name:nil];
      if (!l.bias.empty()) x = [graph additionWithPrimaryTensor:x secondaryTensor:constant(l.bias, row(l.outputs)) name:nil];
      if (l.relu) x = [graph reLUWithTensor:x name:nil];
      inputs = l.outputs;
    }
    MPSGraphShapedType *type = [[MPSGraphShapedType alloc] initWithShape:row(network.inputs) dataType:MPSDataTypeFloat32];
    program_ = [graph compileWithDevice:[MPSGraphDevice deviceWithMTLDevice:gpu_->device]
                                  feeds:@{in : type}
                          targetTensors:@[ x ]
                       targetOperations:nil
                  compilationDescriptor:nil];
  }

  [[nodiscard]] bool ready() const { return program_ != nil; }
  [[nodiscard]] std::string placement() const override { return "GPU, Metal"; }

private:
  /// Memory of somebody else as a buffer. If it does not begin at a page it has to be copied.
  struct Piece {
    id<MTLBuffer> buffer = nil;
    MPSGraphTensorData *tensor = nil;
    std::span<std::byte> memory;
    bool copy = false;

    static Piece of(id<MTLDevice> device, std::span<std::byte> memory) {
      Piece p{.memory = memory};
      const std::size_t page = page_size();
      if (reinterpret_cast<std::uintptr_t>(memory.data()) % page == 0) // the rest of its last page is there, too
        p.buffer = [device newBufferWithBytesNoCopy:memory.data()
                                             length:(memory.size() + page - 1) / page * page
                                            options:MTLResourceStorageModeShared
                                        deallocator:nil];
      if (p.buffer == nil) {
        p.copy = true;
        p.buffer = [device newBufferWithLength:memory.size() options:MTLResourceStorageModeShared];
      }
      if (p.buffer != nil)
        p.tensor = [[MPSGraphTensorData alloc] initWithMTLBuffer:p.buffer shape:row(memory.size() / sizeof(float)) dataType:MPSDataTypeFloat32];
      return p;
    }
  };

  class MetalWork final : public Work {
  public:
    MetalWork(std::shared_ptr<Gpu> gpu, MPSGraphExecutable *program, Piece in, Piece out)
        : gpu_(std::move(gpu)), program_(program), in_(in), out_(out), ins_(@[ in.tensor ]), outs_(@[ out.tensor ]) {}

    void start(Done done) noexcept override {
      if (gpu_->running.fetch_add(1, std::memory_order_relaxed) >= kMaxAtOnce) {
        gpu_->running.fetch_sub(1, std::memory_order_relaxed);
        return done(std::make_error_code(std::errc::resource_unavailable_try_again));
      }
      pending_.put(std::move(done));
      dispatch_async_f(gpu_->helper, this, [](void *me) { static_cast<MetalWork *>(me)->submit(); });
    }

  private:
    void submit() noexcept {
      bool sent = false;
      try {
        sent = send();
      } catch (...) {} // NOLINT(bugprone-empty-catch): of Metal, before the commands were sent
      if (sent) return;
      const Done finished = pending_.take(); // nobody else would say anything
      gpu_->running.fetch_sub(1, std::memory_order_relaxed);
      finished(std::make_error_code(std::errc::not_enough_memory));
    }
    bool send() {
      @autoreleasepool {
        if (in_.copy) std::memcpy(in_.buffer.contents, in_.memory.data(), in_.memory.size());
        MPSCommandBuffer *commands = [MPSCommandBuffer commandBufferFromCommandQueue:gpu_->queue];
        if (commands == nil) return false;
        [program_ encodeToCommandBuffer:commands inputsArray:ins_ resultsArray:outs_ executionDescriptor:nil];
        const id<MTLCommandBuffer> last = commands.rootCommandBuffer;
        if (last == nil) return false;
        MetalWork *const me = this; // is there until `done` is called
        [last addCompletedHandler:^(id<MTLCommandBuffer> over) { // in a thread of Metal
          const Done finished = me->pending_.take();
          const bool ok = over.status == MTLCommandBufferStatusCompleted;
          if (ok && me->out_.copy) std::memcpy(me->out_.memory.data(), me->out_.buffer.contents, me->out_.memory.size());
          me->gpu_->running.fetch_sub(1, std::memory_order_relaxed);
          finished(ok ? std::error_code{} : std::make_error_code(std::errc::io_error));
        }];
        [commands commit];
        return true;
      }
    }

    std::shared_ptr<Gpu> gpu_;
    MPSGraphExecutable *program_;
    Piece in_;
    Piece out_;
    NSArray<MPSGraphTensorData *> *ins_;
    NSArray<MPSGraphTensorData *> *outs_;
    Pending pending_;
  };

  Result<std::unique_ptr<Work>> make_work(std::span<const std::span<std::byte>> in, std::span<const std::span<std::byte>> out) override {
    @autoreleasepool {
      const Piece i = Piece::of(gpu_->device, in[0]);
      const Piece o = Piece::of(gpu_->device, out[0]);
      if (i.tensor == nil || o.tensor == nil) return std::unexpected(std::make_error_code(std::errc::not_enough_memory));
      return std::make_unique<MetalWork>(gpu_, program_, i, o);
    }
  }

  std::shared_ptr<Gpu> gpu_;
  MPSGraphExecutable *program_ = nil;
};

class Metal final : public Device {
public:
  explicit Metal(std::shared_ptr<Gpu> gpu) : gpu_(std::move(gpu)), name_(gpu_->device.name.UTF8String) {}
  [[nodiscard]] Kind kind() const noexcept override { return Kind::Gpu; }
  [[nodiscard]] std::string_view name() const noexcept override { return name_; }
  Result<std::shared_ptr<Model>> load(const Network &network) override {
    if (!network.valid()) return std::unexpected(std::make_error_code(std::errc::invalid_argument));
    @autoreleasepool {
      auto model = std::make_shared<MetalModel>(network, gpu_);
      if (!model->ready()) return std::unexpected(std::make_error_code(std::errc::not_supported));
      return model;
    }
  }
  Result<std::shared_ptr<Model>> read_file(const std::string &path, const FileOptions &options) override { return load_core_ml(path, Kind::Gpu, options); }

private:
  std::shared_ptr<Gpu> gpu_;
  std::string name_;
};

} // namespace

std::shared_ptr<Device> metal_device() {
  static auto *const device = [] {
    @autoreleasepool {
      auto gpu = std::make_shared<Gpu>();
      gpu->device = MTLCreateSystemDefaultDevice();
      gpu->helper = dispatch_queue_create("qbuem.accel", dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INTERACTIVE, 0));
      if (gpu->device != nil && gpu->device.hasUnifiedMemory) gpu->queue = [gpu->device newCommandQueueWithMaxCommandBufferCount:kMaxAtOnce];
      return new std::shared_ptr<Device>(gpu->queue != nil ? std::make_shared<Metal>(gpu) : nullptr);
    }
  }();
  return *device;
}

} // namespace qbuem::accel::detail
