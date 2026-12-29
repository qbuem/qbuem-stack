// Core ML: the only way to the neural engine of a Mac, and what reads files with models. It decides for each layer where it is computed;
// one can only forbid a kind of device. Model::placement() says what it has planned.

#include "backends.hpp"

#import <CoreML/CoreML.h>
#import <CoreVideo/CoreVideo.h>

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

void say(const FileOptions &options, NSError *error, const char *otherwise) {
  if (options.why != nullptr) *options.why = error != nil ? error.localizedDescription.UTF8String : otherwise;
}

MLMultiArrayDataType type_of(Type t) {
  return t == Type::Float16 ? MLMultiArrayDataTypeFloat16 : t == Type::Int32 ? MLMultiArrayDataTypeInt32 : MLMultiArrayDataTypeFloat32;
}
/// Doubles are given as floats: nobody needs more, and all the rest of the program is spared a type.
std::optional<Type> type_of(MLMultiArrayDataType t) {
  switch (t) {
  case MLMultiArrayDataTypeFloat16: return Type::Float16;
  case MLMultiArrayDataTypeInt32: return Type::Int32;
  case MLMultiArrayDataTypeFloat32:
  case MLMultiArrayDataTypeDouble: return Type::Float32;
  default: return std::nullopt;
  }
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
  return [[MLMultiArray alloc] initWithDataPointer:memory.data() shape:shape dataType:type_of(t.type) strides:strides deallocator:nil error:nil];
}
/// The same for a picture. Whoever gets it has to release it.
CVPixelBufferRef picture_of(std::span<std::byte> memory, const Tensor &t) {
  const bool colour = t.shape.size() == 3;
  CVPixelBufferRef p = nullptr;
  CVPixelBufferCreateWithBytes(nullptr, t.shape[1], t.shape[0], colour ? kCVPixelFormatType_32BGRA : kCVPixelFormatType_OneComponent8, memory.data(),
                               t.shape[1] * (colour ? 4 : 1), nullptr, nullptr, nullptr, &p);
  return p;
}

std::vector<std::size_t> sizes(NSArray<NSNumber *> *from) {
  std::vector<std::size_t> to;
  for (NSNumber *n in from) to.push_back(n.unsignedLongValue);
  return to;
}

/// From an array of Core ML, which may have gaps between its rows, into ours, which has none. If the first dimension that is not 1 has
/// another size, as much as fits; the rest is 0. False if it is something else altogether.
bool copy(MLMultiArray *from, std::span<std::byte> to, const Tensor &t) {
  if (from == nil) return false;
  std::vector<std::size_t> shape = sizes(from.shape);
  std::vector<std::size_t> strides = sizes(from.strides);
  // Core ML may put ones in front of it, and that only if there are answers at all.
  while (shape.size() > t.shape.size() && shape.front() == 1) {
    shape.erase(shape.begin());
    strides.erase(strides.begin());
  }
  if (shape.size() != t.shape.size()) return false;
  for (std::size_t i = 0, free = 1; i < shape.size(); ++i) {
    if (shape[i] != t.shape[i] && free == 0) return false;
    if (shape[i] != 1 || t.shape[i] != 1) free = 0;
  }
  const bool is_double = from.dataType == MLMultiArrayDataTypeDouble;
  if (!is_double && from.dataType != type_of(t.type)) return false;
  const std::size_t each = size_of(t.type);
  const std::size_t given = is_double ? sizeof(double) : each;
  __block bool ok = true;
  const auto rows = [&](const std::byte *bytes, std::size_t size) {
    std::size_t most = 1; // where it is cut off
    std::size_t copied = 1;
    for (std::size_t i = 0; i < shape.size(); ++i) {
      copied *= std::min(shape[i], t.shape[i]);
      most *= t.shape[i];
    }
    if (copied == 0) return true;
    const std::size_t last = shape.size() - 1;
    const std::size_t row = std::min(shape[last], t.shape[last]);
    std::vector<std::size_t> at(shape.size());
    for (std::size_t done = 0; done < copied; done += row) {
      std::size_t offset = 0;
      for (std::size_t i = 0; i < last; ++i) offset += at[i] * strides[i];
      if ((offset + (row - 1) * strides[last] + 1) * given > size) return false;
      const std::byte *a = bytes + offset * given;
      std::byte *b = to.data() + done * each;
      if (!is_double && strides[last] == 1) {
        if (a != b) std::memcpy(b, a, row * each);
      } else {
        for (std::size_t x = 0; x < row; ++x) {
          if (is_double) {
            double d = 0;
            std::memcpy(&d, a + x * strides[last] * given, sizeof(d));
            const auto f = static_cast<float>(d);
            std::memcpy(b + x * each, &f, sizeof(f));
          } else {
            std::memcpy(b + x * each, a + x * strides[last] * given, each);
          }
        }
      }
      for (std::size_t i = last; i-- > 0;) {
        if (++at[i] < std::min(shape[i], t.shape[i])) break;
        at[i] = 0;
      }
    }
    if (copied < most) std::memset(to.data() + copied * each, 0, (most - copied) * each);
    return true;
  };
  if (from.count == 0) {
    std::memset(to.data(), 0, to.size());
    return true;
  }
  const auto &use = rows;
  [from getBytesWithHandler:^(const void *bytes, NSInteger size) {
    ok = use(static_cast<const std::byte *>(bytes), static_cast<std::size_t>(size));
  }];
  return ok;
}
bool copy(CVPixelBufferRef from, std::span<std::byte> to, const Tensor &t) {
  const std::size_t row = t.shape[1] * (t.shape.size() == 3 ? 4 : 1);
  if (from == nullptr || CVPixelBufferGetHeight(from) != t.shape[0] || CVPixelBufferGetWidth(from) != t.shape[1]) return false;
  if (CVPixelBufferGetPixelFormatType(from) != (t.shape.size() == 3 ? kCVPixelFormatType_32BGRA : kCVPixelFormatType_OneComponent8)) return false;
  if (CVPixelBufferLockBaseAddress(from, kCVPixelBufferLock_ReadOnly) != kCVReturnSuccess) return false;
  const auto *a = static_cast<const std::byte *>(CVPixelBufferGetBaseAddress(from));
  for (std::size_t y = 0; y < t.shape[0]; ++y) std::memcpy(to.data() + y * row, a + y * CVPixelBufferGetBytesPerRow(from), row);
  CVPixelBufferUnlockBaseAddress(from, kCVPixelBufferLock_ReadOnly);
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

  std::error_code load(Kind kind, const FileOptions &options) {
    MLModelConfiguration *how = [MLModelConfiguration new];
    how.computeUnits = kind == Kind::Npu   ? MLComputeUnitsCPUAndNeuralEngine
                       : kind == Kind::Gpu ? MLComputeUnitsCPUAndGPU
                                           : MLComputeUnitsCPUOnly;
    NSError *error = nil;
    model_ = [MLModel modelWithContentsOfURL:compiled_ configuration:how error:&error];
    if (model_ == nil) {
      say(options, error, "Core ML does not load it");
      return std::make_error_code(std::errc::invalid_argument);
    }
    MLModelDescription *about = model_.modelDescription;
    for (id label in about.classLabels) labels_.emplace_back([label description].UTF8String);
    if (!describe_inputs(about, options)) return std::make_error_code(std::errc::not_supported);
    if (const auto e = try_out(about, options)) return e;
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
  /// By name, because the dictionary has no order. What may be left out is left out.
  bool describe_inputs(MLModelDescription *about, const FileOptions &options) {
    const auto wrong = [&](NSString *name, const char *what) {
      if (options.why != nullptr) *options.why = std::string("input ") + name.UTF8String + ": " + what;
      return false;
    };
    NSDictionary<NSString *, MLFeatureDescription *> *from = about.inputDescriptionsByName;
    for (NSString *name in [from.allKeys sortedArrayUsingSelector:@selector(compare:)]) {
      if (from[name].optional) continue;
      Tensor t{.name = name.UTF8String};
      const auto wanted = options.shapes.find(t.name);
      if (MLImageConstraint *image = from[name].imageConstraint; image != nil) {
        const bool gray = image.pixelFormatType == kCVPixelFormatType_OneComponent8;
        if (!gray && image.pixelFormatType != kCVPixelFormatType_32BGRA) return wrong(name, "a picture with an unusual kind of pixels");
        t.type = Type::Uint8;
        t.picture = true;
        t.shape = {static_cast<std::size_t>(image.pixelsHigh), static_cast<std::size_t>(image.pixelsWide)};
        if (!gray) t.shape.push_back(4);
        if (wanted != options.shapes.end()) {
          if (wanted->second.size() != t.shape.size() || (!gray && wanted->second[2] != 4)) return wrong(name, "the shape has to be {height, width, 4}, or {height, width} if it is gray");
          t.shape = wanted->second;
        }
      } else if (MLMultiArrayConstraint *a = from[name].multiArrayConstraint; a != nil) {
        const auto type = type_of(a.dataType);
        if (!type) return wrong(name, "an unusual type");
        t.type = *type;
        t.shape = wanted != options.shapes.end() ? wanted->second : sizes(a.shape);
      } else {
        return wrong(name, "neither a picture nor an array");
      }
      if (t.shape.empty() || std::ranges::contains(t.shape, 0U)) return wrong(name, "it has no usual size: say which, with FileOptions::shapes");
      inputs_.push_back(std::move(t));
    }
    if (inputs_.empty() && options.why != nullptr) *options.why = "it has no inputs";
    return !inputs_.empty();
  }

  /// One run, which tells what the outputs are really like.
  std::error_code try_out(MLModelDescription *about, const FileOptions &options) {
    std::vector<Pages> memory;
    std::vector<std::span<std::byte>> in;
    for (const Tensor &t : inputs_) in.push_back(memory.emplace_back(t.bytes()).bytes().first(t.bytes()));
    NSError *error = nil;
    QbuemAccelInputs *values = values_of(in);
    id<MLFeatureProvider> result = values != nil ? [model_ predictionFromFeatures:values error:&error] : nil;
    if (result == nil) {
      say(options, error, "Core ML does not compute it");
      return std::make_error_code(std::errc::invalid_argument);
    }
    NSDictionary<NSString *, MLFeatureDescription *> *from = about.outputDescriptionsByName;
    for (NSString *name in [from.allKeys sortedArrayUsingSelector:@selector(compare:)]) {
      Tensor t{.name = name.UTF8String};
      MLFeatureValue *v = [result featureValueForName:name];
      if (v.type == MLFeatureTypeMultiArray) {
        const auto type = type_of(v.multiArrayValue.dataType);
        if (!type) return refuse(options, t, "an unusual type");
        t.type = *type;
        t.shape = sizes(v.multiArrayValue.shape);
        const std::vector<std::size_t> said = sizes(from[name].multiArrayConstraint.shape);
        const auto wanted = options.shapes.find(t.name);
        if (wanted != options.shapes.end()) {
          if (wanted->second.size() != t.shape.size() || std::ranges::contains(wanted->second, 0U)) return refuse(options, t, "FileOptions::shapes has something else for it");
          t.shape = wanted->second;
          t.variable = true;
          outputs_.push_back(std::move(t));
          continue;
        }
        bool ones = true; // all before it
        for (std::size_t i = 0; i < t.shape.size(); ++i) {
          const bool unsaid = i < said.size() && said[i] == 0;
          // One where nobody has said how many: one picture at a time gives one answer.
          if (ones && !t.variable && (t.shape[i] == 0 || (unsaid && t.shape[i] != 1))) {
            t.variable = true;
            t.shape[i] = std::max({options.most_rows, t.shape[i], std::size_t{1}});
          } else if (t.shape[i] == 0) {
            return refuse(options, t, "more than its first size is variable");
          }
          ones = ones && t.shape[i] == 1;
        }
        if (t.shape.empty()) t.shape = {1};
      } else if (v.type == MLFeatureTypeImage) {
        const bool gray = CVPixelBufferGetPixelFormatType(v.imageBufferValue) == kCVPixelFormatType_OneComponent8;
        if (!gray && CVPixelBufferGetPixelFormatType(v.imageBufferValue) != kCVPixelFormatType_32BGRA) return refuse(options, t, "a picture with an unusual kind of pixels");
        t.type = Type::Uint8;
        t.picture = true;
        t.shape = {CVPixelBufferGetHeight(v.imageBufferValue), CVPixelBufferGetWidth(v.imageBufferValue)};
        if (!gray) t.shape.push_back(4);
      } else if (v.type == MLFeatureTypeDictionary && !labels_.empty()) {
        t.shape = {labels_.size()}; // how likely each class is
        keys_ = about.classLabels;
      } else if ([name isEqualToString:about.predictedFeatureName]) {
        continue; // the name of the most likely one: see labels()
      } else {
        return refuse(options, t, "neither a picture nor an array");
      }
      outputs_.push_back(std::move(t));
    }
    if (outputs_.empty()) return refuse(options, {}, "there is none that is an array");
    return {};
  }
  static std::error_code refuse(const FileOptions &options, const Tensor &t, const char *what) {
    if (options.why != nullptr) *options.why = "output " + t.name + ": " + what;
    return std::make_error_code(std::errc::not_supported);
  }

  /// The inputs with this memory. Nil if that cannot be.
  QbuemAccelInputs *values_of(std::span<const std::span<std::byte>> in) const {
    NSMutableDictionary<NSString *, MLFeatureValue *> *all = [NSMutableDictionary new];
    for (std::size_t i = 0; i < in.size(); ++i) {
      MLFeatureValue *v = nil;
      if (inputs_[i].picture) {
        CVPixelBufferRef p = picture_of(in[i], inputs_[i]);
        if (p != nullptr) v = [MLFeatureValue featureValueWithPixelBuffer:p];
        CVPixelBufferRelease(p);
      } else if (MLMultiArray *a = array_of(in[i], inputs_[i]); a != nil) {
        v = [MLFeatureValue featureValueWithMultiArray:a];
      }
      if (v == nil) return nil;
      all[@(inputs_[i].name.c_str())] = v;
    }
    return [[QbuemAccelInputs alloc] initWithValues:all];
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
    CoreMlWork(const CoreMlModel &model, QbuemAccelInputs *in, std::span<const std::span<std::byte>> out)
        : model_(model), in_(in), out_(out.begin(), out.end()), options_([MLPredictionOptions new]) {
      NSMutableDictionary<NSString *, id> *direct = [NSMutableDictionary new];
      for (std::size_t i = 0; i < out.size(); ++i) {
        const Tensor &t = model.outputs_[i];
        names_.push_back(@(t.name.c_str()));
        MLMultiArrayConstraint *a = model.model_.modelDescription.outputDescriptionsByName[names_[i]].multiArrayConstraint;
        // It writes to our memory at once where it can, that is if the file says the same about size and type.
        if (a != nil && !t.variable && a.dataType == type_of(t.type) && sizes(a.shape) == t.shape)
          if (MLMultiArray *array = array_of(out[i], t); array != nil) direct[names_[i]] = array;
      }
      options_.outputBackings = direct;
    }
    void start(Done done) noexcept override {
      @autoreleasepool {
        pending_.put(std::move(done));
        CoreMlWork *const me = this; // is there until `done` is called
        try {
        [model_.model_ predictionFromFeatures:in_
                                      options:options_
                            completionHandler:^(id<MLFeatureProvider> result, NSError *) { // in a thread of Core ML
                              const Done finished = me->pending_.take();
                              std::error_code error = result != nil ? std::error_code{} : std::make_error_code(std::errc::io_error);
                              try {
                                for (std::size_t i = 0; !error && i < me->names_.size(); ++i)
                                  if (!me->fetch(result, i)) error = std::make_error_code(std::errc::io_error);
                              } catch (...) {
                                error = std::make_error_code(std::errc::not_enough_memory);
                              }
                              finished(error);
                            }];
        } catch (...) { // it has not begun, so nobody else would say anything
          pending_.take()(std::make_error_code(std::errc::not_enough_memory));
        }
      }
    }

  private:
    bool fetch(id<MLFeatureProvider> result, std::size_t i) const {
      const Tensor &t = model_.outputs_[i];
      MLFeatureValue *v = [result featureValueForName:names_[i]];
      if (t.picture) return copy(v.imageBufferValue, out_[i], t);
      if (v.type == MLFeatureTypeMultiArray) return copy(v.multiArrayValue, out_[i], t);
      auto *to = reinterpret_cast<float *>(out_[i].data());
      NSDictionary<id, NSNumber *> *likely = v.dictionaryValue;
      for (id key in model_.keys_) *to++ = likely[key].floatValue;
      return likely != nil;
    }

    const CoreMlModel &model_; ///< The job keeps it.
    QbuemAccelInputs *in_;
    std::vector<std::span<std::byte>> out_;
    std::vector<NSString *> names_;
    MLPredictionOptions *options_;
    Pending pending_;
  };

  Result<std::unique_ptr<Work>> make_work(std::span<const std::span<std::byte>> in, std::span<const std::span<std::byte>> out) override {
    @autoreleasepool {
      QbuemAccelInputs *values = values_of(in);
      if (values == nil) return failed(std::errc::invalid_argument);
      return std::make_unique<CoreMlWork>(*this, values, out);
    }
  }

  NSArray *keys_ = nil; ///< Of the probabilities.
  NSURL *compiled_;
  bool temporary_;
  MLModel *model_ = nil;
  std::string placement_;
};

/// Returns where the compiled model is, somewhere in the directory for temporary files, or nil.
API_AVAILABLE(macos(13.0)) NSURL *compile(NSURL *source, const FileOptions &options) {
  __block NSURL *compiled = nil;
  __block NSError *error = nil;
  const dispatch_semaphore_t over = dispatch_semaphore_create(0);
  [MLModel compileModelAtURL:source
           completionHandler:^(NSURL *url, NSError *e) {
             compiled = url;
             error = e;
             dispatch_semaphore_signal(over);
           }];
  dispatch_semaphore_wait(over, DISPATCH_TIME_FOREVER);
  if (compiled == nil) say(options, error, "Core ML does not compile it");
  return compiled;
}

/// Where the compiled form of `source` is kept: another name if the file or the system has changed.
NSURL *place_in_cache(NSURL *source, const std::string &cache) {
  uint64_t h = 14695981039346656037ULL;
  const auto add = [&](NSString *s) {
    for (const char *c = s.UTF8String; *c != 0; ++c) h = (h ^ static_cast<unsigned char>(*c)) * 1099511628211ULL;
  };
  const auto look = [&](NSURL *f) {
    NSDictionary *about = [NSFileManager.defaultManager attributesOfItemAtPath:f.path error:nil];
    add([NSString stringWithFormat:@"%@ %@ %.6f;", f.path, about[NSFileSize], ((NSDate *)about[NSFileModificationDate]).timeIntervalSince1970]);
  };
  add(NSProcessInfo.processInfo.operatingSystemVersionString);
  look(source);
  NSArray<NSURL *> *parts = [[NSFileManager.defaultManager enumeratorAtURL:source includingPropertiesForKeys:nil options:0 errorHandler:nil] allObjects];
  for (NSURL *f in [parts sortedArrayUsingComparator:^(NSURL *a, NSURL *b) { return [a.path compare:b.path]; }]) look(f);
  NSString *name = [NSString stringWithFormat:@"%@-%016llx.mlmodelc", source.lastPathComponent.stringByDeletingPathExtension, h];
  return [[NSURL fileURLWithPath:@(cache.c_str())] URLByAppendingPathComponent:name];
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
      auto model = load_core_ml(file.path.UTF8String, Kind::Npu, {});
      [NSFileManager.defaultManager removeItemAtURL:file error:nil];
      return model;
    }
  }

protected:
  Result<std::shared_ptr<Model>> read_file(const std::string &path, const FileOptions &options) override { return load_core_ml(path, Kind::Npu, options); }
};

} // namespace

Result<std::shared_ptr<Model>> load_core_ml(const std::string &path, Kind kind, const FileOptions &options) {
  if (@available(macOS 14.0, *)) {
    @autoreleasepool {
      NSFileManager *files = NSFileManager.defaultManager;
      NSString *name = @(path.c_str());
      if (name == nil || ![files fileExistsAtPath:name]) {
        say(options, nil, "there is no such file");
        return failed(std::errc::no_such_file_or_directory);
      }
      NSURL *source = [NSURL fileURLWithPath:name];
      if (![@[ @"mlmodel", @"mlpackage", @"mlmodelc" ] containsObject:source.pathExtension]) {
        say(options, nil, "no file for Core ML; add_loader() is for others");
        return failed(std::errc::not_supported);
      }
      const auto load = [&](NSURL *compiled, bool temporary, const FileOptions &o) -> Result<std::shared_ptr<Model>> {
        auto model = std::make_shared<CoreMlModel>(compiled, temporary);
        if (const auto error = model->load(kind, o)) return std::unexpected(error);
        return model;
      };
      if ([source.pathExtension isEqualToString:@"mlmodelc"]) return load(source, false, options);
      NSURL *kept = options.cache.empty() ? nil : place_in_cache(source, options.cache);
      if (kept != nil && [files fileExistsAtPath:kept.path])
        if (auto model = load(kept, false, options)) return model; // otherwise it is damaged, perhaps: once more
      NSURL *compiled = compile(source, options);
      if (compiled == nil) return failed(std::errc::invalid_argument);
      if (kept != nil && [files createDirectoryAtURL:kept.URLByDeletingLastPathComponent withIntermediateDirectories:YES attributes:nil error:nil]) {
        // Complete or not at all, also if another process does the same.
        if ([files fileExistsAtPath:kept.path] ? [files replaceItemAtURL:kept withItemAtURL:compiled backupItemName:nil options:0 resultingItemURL:nil error:nil]
                                               : [files moveItemAtURL:compiled toURL:kept error:nil])
          return load(kept, false, options);
      }
      return load(compiled, true, options);
    }
  }
  // not covered from here: the system is newer
  say(options, nil, "this needs macOS 14");
  return failed(std::errc::not_supported);
  // covered again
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
