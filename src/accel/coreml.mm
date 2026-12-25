// Core ML: the only way to the neural engine of a Mac, and what reads files with models. It decides for each layer where it is computed;
// one can only forbid a kind of device. Model::placement() says what it has planned.

#include "backends.hpp"

#import <CoreML/CoreML.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <optional>

/// The inputs of a job, made once.
@interface QbuemAccelInputs : NSObject <MLFeatureProvider>
- (instancetype)initWithValues:(NSDictionary<NSString *, MLFeatureValue *> *)values;
@end
@implementation QbuemAccelInputs {
  NSDictionary<NSString *, MLFeatureValue *> *_values;
  NSSet<NSString *> *_names;
}
- (instancetype)initWithValues:(NSDictionary<NSString *, MLFeatureValue *> *)values {
  if ((self = [super init])) {
    _values = values;
    _names = [NSSet setWithArray:values.allKeys];
  }
  return self;
}
- (NSSet<NSString *> *)featureNames {
  return _names;
}
- (MLFeatureValue *)featureValueForName:(NSString *)name {
  return _values[name];
}
@end

namespace qbuem::accel::detail {
namespace {

std::unexpected<std::error_code> failed(std::errc e) { return std::unexpected(std::make_error_code(e)); }

std::optional<MLMultiArrayDataType> type_of(Type t) {
  switch (t) {
  case Type::Float32: return MLMultiArrayDataTypeFloat32;
  case Type::Float16: return MLMultiArrayDataTypeFloat16;
  case Type::Int32: return MLMultiArrayDataTypeInt32;
  }
  return std::nullopt;
}

/// Memory of somebody else as Core ML wants it.
MLMultiArray *array_of(std::span<std::byte> memory, const Tensor &t) {
  NSMutableArray<NSNumber *> *shape = [NSMutableArray new];
  NSMutableArray<NSNumber *> *strides = [NSMutableArray new];
  std::size_t stride = 1;
  for (std::size_t i = t.shape.size(); i-- > 0;) {
    [shape insertObject:@(t.shape[i]) atIndex:0];
    [strides insertObject:@(stride) atIndex:0];
    stride *= t.shape[i];
  }
  return [[MLMultiArray alloc] initWithDataPointer:memory.data() shape:shape dataType:*type_of(t.type) strides:strides deallocator:nil error:nil];
}

/// Where Core ML did not write to our memory.
bool copy(MLMultiArray *from, MLMultiArray *to) {
  if (from == nil || from.count != to.count) return false;
  if (from == to) return true;
  if (@available(macOS 15.0, *)) return [from transferToMultiArray:to], true;
  for (NSInteger i = 0; i < from.count; ++i) to[i] = from[i];
  return true;
}

class API_AVAILABLE(macos(14.0)) CoreMlModel final : public Model {
public:
  /// `temporary` if the compiled file is ours, to be deleted.
  CoreMlModel(NSURL *compiled, bool temporary) : compiled_(compiled), temporary_(temporary) {}
  ~CoreMlModel() override {
    model_ = nil;
    if (temporary_) [NSFileManager.defaultManager removeItemAtURL:compiled_ error:nil];
  }

  std::error_code load(Kind kind) {
    MLModelConfiguration *how = [MLModelConfiguration new];
    how.computeUnits = kind == Kind::Npu   ? MLComputeUnitsCPUAndNeuralEngine
                       : kind == Kind::Gpu ? MLComputeUnitsCPUAndGPU
                                           : MLComputeUnitsCPUOnly;
    model_ = [MLModel modelWithContentsOfURL:compiled_ configuration:how error:nil];
    if (model_ == nil) return std::make_error_code(std::errc::invalid_argument);
    const bool ok = describe(model_.modelDescription.inputDescriptionsByName, inputs_) &&
                    describe(model_.modelDescription.outputDescriptionsByName, outputs_);
    if (!ok) return std::make_error_code(std::errc::not_supported);
    placement_ = ask_placement(how);
    NSDirectoryEnumerator<NSURL *> *files = [NSFileManager.defaultManager enumeratorAtURL:compiled_ includingPropertiesForKeys:@[ NSURLFileSizeKey ] options:0 errorHandler:nil];
    for (NSURL *f in files) {
      NSNumber *size = nil;
      if ([f getResourceValue:&size forKey:NSURLFileSizeKey error:nil]) memory_ += size.unsignedLongValue;
    }
    return {};
  }
  [[nodiscard]] std::string placement() const override { return placement_; }

private:
  /// By name, because the dictionary has no order. False if there is something else than arrays.
  static bool describe(NSDictionary<NSString *, MLFeatureDescription *> *from, std::vector<Tensor> &to) {
    for (NSString *name in [from.allKeys sortedArrayUsingSelector:@selector(compare:)]) {
      MLMultiArrayConstraint *a = from[name].multiArrayConstraint;
      if (a == nil || a.shape.count == 0) return false;
      Tensor t{.name = name.UTF8String};
      for (NSNumber *n in a.shape) t.shape.push_back(n.unsignedLongValue);
      if (a.dataType == MLMultiArrayDataTypeFloat16) t.type = Type::Float16;
      else if (a.dataType == MLMultiArrayDataTypeInt32) t.type = Type::Int32;
      else if (a.dataType != MLMultiArrayDataTypeFloat32) return false;
      to.push_back(std::move(t));
    }
    return !to.empty();
  }

  std::string ask_placement(MLModelConfiguration *how) const {
    if (@available(macOS 14.4, *)) {
      __block MLComputePlan *plan = nil;
      const dispatch_semaphore_t over = dispatch_semaphore_create(0);
      [MLComputePlan loadContentsOfURL:compiled_
                         configuration:how
                     completionHandler:^(MLComputePlan *p, NSError *) {
                       plan = p;
                       dispatch_semaphore_signal(over);
                     }];
      dispatch_semaphore_wait(over, DISPATCH_TIME_FOREVER);
      int npu = 0;
      int gpu = 0;
      int cpu = 0;
      const auto count = [&](MLComputePlanDeviceUsage *u) {
        if (u == nil) return; // a constant, for example
        if ([u.preferredComputeDevice isKindOfClass:MLNeuralEngineComputeDevice.class]) ++npu;
        else if ([u.preferredComputeDevice isKindOfClass:MLGPUComputeDevice.class]) ++gpu;
        else ++cpu;
      };
      for (MLModelStructureNeuralNetworkLayer *l in plan.modelStructure.neuralNetwork.layers) count([plan computeDeviceUsageForNeuralNetworkLayer:l]);
      for (MLModelStructureProgramOperation *o in plan.modelStructure.program.functions[@"main"].block.operations)
        count([plan computeDeviceUsageForMLProgramOperation:o]);
      if (npu + gpu + cpu > 0)
        return "Core ML, layers planned for NPU " + std::to_string(npu) + ", GPU " + std::to_string(gpu) + ", CPU " + std::to_string(cpu);
    }
    return "Core ML";
  }

  class CoreMlWork final : public Work {
  public:
    CoreMlWork(MLModel *model, QbuemAccelInputs *in, NSDictionary<NSString *, MLMultiArray *> *out)
        : model_(model), in_(in), out_(out), options_([MLPredictionOptions new]) {
      options_.outputBackings = out;
    }
    void start(Done done) noexcept override {
      @autoreleasepool {
        pending_.put(std::move(done));
        CoreMlWork *const me = this; // is there until `done` is called
        [model_ predictionFromFeatures:in_
                               options:options_
                     completionHandler:^(id<MLFeatureProvider> result, NSError *) { // in a thread of Core ML
                       const Done finished = me->pending_.take();
                       bool ok = result != nil;
                       for (NSString *name in me->out_) ok = ok && copy([result featureValueForName:name].multiArrayValue, me->out_[name]);
                       finished(ok ? std::error_code{} : std::make_error_code(std::errc::io_error));
                     }];
      }
    }

  private:
    MLModel *model_;
    QbuemAccelInputs *in_;
    NSDictionary<NSString *, MLMultiArray *> *out_;
    MLPredictionOptions *options_;
    Pending pending_;
  };

  Result<std::unique_ptr<Work>> make_work(std::span<const std::span<std::byte>> in, std::span<const std::span<std::byte>> out) override {
    @autoreleasepool {
      NSMutableDictionary<NSString *, MLFeatureValue *> *ins = [NSMutableDictionary new];
      NSMutableDictionary<NSString *, MLMultiArray *> *outs = [NSMutableDictionary new];
      for (std::size_t i = 0; i < in.size(); ++i) {
        MLMultiArray *a = array_of(in[i], inputs_[i]);
        if (a == nil) return failed(std::errc::invalid_argument);
        ins[@(inputs_[i].name.c_str())] = [MLFeatureValue featureValueWithMultiArray:a];
      }
      for (std::size_t i = 0; i < out.size(); ++i) {
        MLMultiArray *a = array_of(out[i], outputs_[i]);
        if (a == nil) return failed(std::errc::invalid_argument);
        outs[@(outputs_[i].name.c_str())] = a;
      }
      return std::make_unique<CoreMlWork>(model_, [[QbuemAccelInputs alloc] initWithValues:ins], outs);
    }
  }

  NSURL *compiled_;
  bool temporary_;
  MLModel *model_ = nil;
  std::string placement_;
};

/// Returns where the compiled model is, somewhere in the directory for temporary files, or nil.
API_AVAILABLE(macos(13.0)) NSURL *compile(NSURL *source) {
  __block NSURL *compiled = nil;
  const dispatch_semaphore_t over = dispatch_semaphore_create(0);
  [MLModel compileModelAtURL:source
           completionHandler:^(NSURL *url, NSError *) {
             compiled = url;
             dispatch_semaphore_signal(over);
           }];
  dispatch_semaphore_wait(over, DISPATCH_TIME_FOREVER);
  return compiled;
}

class NeuralEngine final : public Device {
public:
  [[nodiscard]] Kind kind() const noexcept override { return Kind::Npu; }
  [[nodiscard]] std::string_view name() const noexcept override { return "Apple Neural Engine"; }
  Result<std::shared_ptr<Model>> load(const Network &network) override {
    if (!network.valid()) return failed(std::errc::invalid_argument);
    @autoreleasepool {
      NSURL *file = [NSFileManager.defaultManager.temporaryDirectory
          URLByAppendingPathComponent:[NSString stringWithFormat:@"qbuem-%@.mlmodel", NSUUID.UUID.UUIDString]];
      const std::string content = to_mlmodel(network);
      if (![[NSData dataWithBytes:content.data() length:content.size()] writeToURL:file atomically:NO]) return failed(std::errc::io_error);
      auto model = load_core_ml(file.path.UTF8String, Kind::Npu);
      [NSFileManager.defaultManager removeItemAtURL:file error:nil];
      return model;
    }
  }
  Result<std::shared_ptr<Model>> load_file(const std::string &path) override { return load_core_ml(path, Kind::Npu); }
};

} // namespace

Result<std::shared_ptr<Model>> load_core_ml(const std::string &path, Kind kind) {
  if (@available(macOS 14.0, *)) {
    @autoreleasepool {
      NSURL *url = [NSURL fileURLWithPath:@(path.c_str())];
      if (![NSFileManager.defaultManager fileExistsAtPath:url.path]) return failed(std::errc::no_such_file_or_directory);
      const bool compiled = [url.pathExtension isEqualToString:@"mlmodelc"];
      if (!compiled) url = compile(url);
      if (url == nil) return failed(std::errc::invalid_argument);
      auto model = std::make_shared<CoreMlModel>(url, !compiled);
      if (const auto error = model->load(kind)) return std::unexpected(error);
      return model;
    }
  }
  return failed(std::errc::not_supported);
}

std::shared_ptr<Device> neural_engine() {
  static auto *const device = [] {
    @autoreleasepool {
      bool there = false;
      if (@available(macOS 14.0, *))
        for (id<MLComputeDeviceProtocol> d in MLAllComputeDevices()) there = there || [d isKindOfClass:MLNeuralEngineComputeDevice.class];
      return new std::shared_ptr<Device>(there ? std::make_shared<NeuralEngine>() : nullptr);
    }
  }();
  return *device;
}

} // namespace qbuem::accel::detail
