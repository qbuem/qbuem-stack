// The network on the GPU of a Mac, with Metal Performance Shaders Graph.
//
// The GPU reads the frames where the camera process has put them: on Apple silicon it uses the same memory
// as the CPU, and newBufferWithBytesNoCopy only says where that is.
//
// Giving work to the GPU and getting to know that it is done takes about 0.5 ms with pauses in between, on an M1 Pro,
// however little work it is: 0.02 ms of them are for this network. A network of dense layers is faster there from
// about 2 to 6 million multiplications on. This one has 0.07.

#include "model.hpp"

#include <qbuem/core/reactor.hpp>

#import <Metal/Metal.h>
#import <MetalPerformanceShadersGraph/MetalPerformanceShadersGraph.h>

#include <coroutine>
#include <string>
#include <vector>

namespace vision {
namespace {

MPSShape *row(size_t n) { return @[ @1, @(n) ]; }

class MetalModel final : public Model {
public:
  static std::unique_ptr<Model> make(std::span<std::byte> frames, size_t stride) {
    @autoreleasepool {
      std::unique_ptr<MetalModel> m(new MetalModel);
      m->device_ = MTLCreateSystemDefaultDevice();
      if (m->device_ == nil || !m->device_.hasUnifiedMemory) return nullptr;
      m->queue_ = [m->device_ newCommandQueue];
      m->name_ = std::string("GPU, ") + m->device_.name.UTF8String;
      m->build();
      const auto shared = MTLResourceStorageModeShared;
      for (size_t at = 0; at + stride <= frames.size(); at += stride) {
        Slot s{.pixels = [m->device_ newBufferWithBytesNoCopy:frames.data() + at length:stride options:shared deallocator:nil],
               .quarters = [m->device_ newBufferWithLength:kQuarters * sizeof(float) options:shared],
               .place = [m->device_ newBufferWithLength:kPlace * sizeof(float) options:shared]};
        if (s.pixels == nil || s.quarters == nil || s.place == nil) return nullptr;
        m->slots_.push_back(s);
      }
      if (m->slots_.empty()) return nullptr;
      // The first time the graph is compiled, which takes much longer than all the work afterwards.
      if (!m->run_and_wait(m->slots_[0])) return nullptr;
      return m;
    }
  }

  [[nodiscard]] std::string_view name() const override { return name_; }
  qbuem::Step<qbuem::Result<void>> infer(uint32_t slot) override { return on_gpu(slot); }
  qbuem::Task<qbuem::Result<void>> on_gpu(uint32_t slot) {
    if (!co_await OnGpu{.model = *this, .slot = slots_[slot]}) co_return std::unexpected(std::make_error_code(std::errc::io_error));
    co_return qbuem::Result<void>{};
  }
  [[nodiscard]] std::span<const float, kQuarters> quarters(uint32_t slot) const override {
    return std::span<const float, kQuarters>(static_cast<const float *>(slots_[slot].quarters.contents), kQuarters);
  }
  [[nodiscard]] std::span<const float, kPlace> place(uint32_t slot) const override {
    return std::span<const float, kPlace>(static_cast<const float *>(slots_[slot].place.contents), kPlace);
  }

private:
  struct Slot {
    id<MTLBuffer> pixels;
    id<MTLBuffer> quarters;
    id<MTLBuffer> place;
  };

  /// This is all it takes to wait for something foreign: start it, and let its callback post the coroutine
  /// back to the reactor that it came from.
  struct OnGpu {
    MetalModel &model;
    const Slot &slot;
    bool ok = false;

    [[nodiscard]] bool await_ready() const noexcept { return false; }
    void await_suspend(std::coroutine_handle<> h) {
      @autoreleasepool {
        qbuem::Reactor *reactor = qbuem::Reactor::current();
        MPSCommandBuffer *work = model.encode(slot);
        OnGpu *me = this;
        [work.rootCommandBuffer addCompletedHandler:^(id<MTLCommandBuffer> done) { // a thread of Metal
          me->ok = done.status == MTLCommandBufferStatusCompleted;
          reactor->post([h] { h.resume(); });
        }];
        [work commit];
      }
    }
    [[nodiscard]] bool await_resume() const noexcept { return ok; }
  };

  static MPSGraphTensorData *tensor(id<MTLBuffer> buffer, size_t n) {
    return [[MPSGraphTensorData alloc] initWithMTLBuffer:buffer shape:row(n) dataType:MPSDataTypeFloat32];
  }

  MPSCommandBuffer *encode(const Slot &s) {
    MPSCommandBuffer *work = [MPSCommandBuffer commandBufferFromCommandQueue:queue_];
    [graph_ encodeToCommandBuffer:work
                            feeds:@{pixels_ : tensor(s.pixels, kPixels)}
                 targetOperations:nil
                resultsDictionary:@{quarters_ : tensor(s.quarters, kQuarters), place_ : tensor(s.place, kPlace)}
              executionDescriptor:nil];
    return work;
  }
  bool run_and_wait(const Slot &s) {
    MPSCommandBuffer *work = encode(s);
    id<MTLCommandBuffer> last = work.rootCommandBuffer;
    [work commit];
    [last waitUntilCompleted];
    return last.status == MTLCommandBufferStatusCompleted;
  }

  void build() {
    const Weights w;
    graph_ = [MPSGraph new];
    const auto constant = [&](const std::vector<float> &v, size_t rows, size_t columns) {
      return [graph_ constantWithData:[NSData dataWithBytes:v.data() length:v.size() * sizeof(float)]
                                shape:@[ @(rows), @(columns) ]
                             dataType:MPSDataTypeFloat32];
    };
    const auto times = [&](MPSGraphTensor *a, MPSGraphTensor *b) {
      return [graph_ matrixMultiplicationWithPrimaryTensor:a secondaryTensor:b name:nil];
    };
    pixels_ = [graph_ placeholderWithShape:row(kPixels) dataType:MPSDataTypeFloat32 name:@"pixels"];
    MPSGraphTensor *threshold = [graph_ constantWithScalar:Weights::kThreshold dataType:MPSDataTypeFloat32];
    MPSGraphTensor *cells = times(pixels_, constant(w.first, kPixels, kHidden));
    MPSGraphTensor *hidden =
        [graph_ reLUWithTensor:[graph_ subtractionWithPrimaryTensor:cells secondaryTensor:threshold name:nil] name:nil];
    quarters_ = times(hidden, constant(w.quarter, kHidden, kQuarters));
    place_ = times(hidden, constant(w.place, kHidden, kPlace));
  }

  std::string name_;
  id<MTLDevice> device_ = nil;
  id<MTLCommandQueue> queue_ = nil;
  MPSGraph *graph_ = nil;
  MPSGraphTensor *pixels_ = nil;
  MPSGraphTensor *quarters_ = nil;
  MPSGraphTensor *place_ = nil;
  std::vector<Slot> slots_;
};

} // namespace

std::unique_ptr<Model> make_gpu_model(std::span<std::byte> frames, size_t stride) { return MetalModel::make(frames, stride); }

} // namespace vision
