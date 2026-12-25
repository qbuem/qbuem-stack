#include <qbuem/accel/onnx.hpp>

#include "protobuf.hpp"

#include <qbuem/core/offload_pool.hpp>

#define ORT_API_MANUAL_INIT
#include <onnxruntime_cxx_api.h>

#include <algorithm>
#include <charconv>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <map>
#include <mutex>
#include <optional>
#include <unordered_map>

namespace qbuem::accel {
namespace {

using detail::Message;

std::unexpected<std::error_code> failed(std::errc e) { return std::unexpected(std::make_error_code(e)); }
void say(const FileOptions &options, std::string what) {
  if (options.why != nullptr) *options.why = std::move(what);
}

/// Of the whole program, and never destroyed: jobs may end in threads until its last moment.
struct Runtime {
  Ort::Env env{ORT_LOGGING_LEVEL_ERROR, "qbuem"};
  OffloadPool threads;
};
/// Null if the library is too old.
Runtime *runtime() {
  static Runtime *const r = []() -> Runtime * {
    ::setenv("ORT_DISABLE_TELEMETRY", "1", 0); // NOLINT(concurrency-mt-unsafe): see use_onnx()
    const OrtApi *const api = OrtGetApiBase()->GetApi(ORT_API_VERSION);
    if (api == nullptr) return nullptr;
    Ort::InitApi(api);
    try {
      auto *const made = new Runtime; // NOLINT(cppcoreguidelines-owning-memory)
      if (const char *v = std::getenv("ORT_DISABLE_TELEMETRY"); v != nullptr && std::string_view(v) == "1") made->env.DisableTelemetryEvents(); // NOLINT(concurrency-mt-unsafe)
      return made;
    } catch (const std::exception &) {
      return nullptr;
    }
  }();
  return r;
}

std::optional<Type> type_of(ONNXTensorElementDataType t) {
  switch (t) {
  case ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT: return Type::Float32;
  case ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT16: return Type::Float16;
  case ONNX_TENSOR_ELEMENT_DATA_TYPE_INT32: return Type::Int32;
  case ONNX_TENSOR_ELEMENT_DATA_TYPE_INT64: return Type::Int64;
  case ONNX_TENSOR_ELEMENT_DATA_TYPE_BOOL: // 0 or 1
  case ONNX_TENSOR_ELEMENT_DATA_TYPE_UINT8: return Type::Uint8;
  default: return std::nullopt;
  }
}

/// `{0: 'person', 1: "driver's cab"}`, as Ultralytics writes it. Empty if it is anything else.
std::vector<std::string> labels_from(std::string_view text) {
  std::vector<std::string> all;
  const auto skip = [&] {
    while (!text.empty() && (text.front() == ' ' || text.front() == '{' || text.front() == ',')) text.remove_prefix(1);
  };
  for (skip(); !text.empty() && text.front() != '}'; skip()) {
    std::size_t number = 0;
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), number);
    if (error != std::errc{} || number != all.size()) return {};
    text.remove_prefix(static_cast<std::size_t>(end - text.data()));
    const std::size_t quote = text.find_first_of("'\"");
    if (quote == std::string_view::npos || text.substr(0, quote).find_first_not_of(": ") != std::string_view::npos) return {};
    const std::size_t last = text.find(text[quote], quote + 1);
    if (last == std::string_view::npos) return {};
    all.emplace_back(text.substr(quote + 1, last - quote - 1));
    text.remove_prefix(last + 1);
  }
  return all;
}

/// Another directory for each file and each change of it: ONNX Runtime itself only looks at the name.
std::string cache_for(const std::string &path, const std::string &cache) {
  std::error_code e;
  const auto size = std::filesystem::file_size(path, e);
  const auto time = static_cast<int64_t>(std::filesystem::last_write_time(path, e).time_since_epoch().count());
  uint64_t h = 14695981039346656037ULL;
  for (const char c : std::filesystem::absolute(path, e).string() + ' ' + std::to_string(size) + ' ' + std::to_string(time) + ' ' + OrtGetApiBase()->GetVersionString())
    h = (h ^ static_cast<unsigned char>(c)) * 1099511628211ULL;
  auto to = std::filesystem::path(cache) / (std::filesystem::path(path).stem().string() + '-' + std::to_string(h));
  std::filesystem::create_directories(to, e);
  return to.string();
}

void choose(Ort::SessionOptions &session, Kind kind, const std::string &path, const FileOptions &options) {
  std::string name = options.provider;
  if (name.empty() && kind != Kind::Cpu)
#ifdef __APPLE__
    name = "CoreML";
#else
    name = "CUDA";
#endif
  if (name.ends_with("ExecutionProvider")) name.resize(name.size() - std::strlen("ExecutionProvider"));
  if (name.empty() || name == "CPU") return;
  if (name == "CUDA") {
    session.AppendExecutionProvider_CUDA(OrtCUDAProviderOptions{});
  } else if (name == "TensorRT" || name == "Tensorrt") {
    session.AppendExecutionProvider_TensorRT(OrtTensorRTProviderOptions{});
  } else if (name == "ROCM") {
    session.AppendExecutionProvider_ROCM(OrtROCMProviderOptions{});
  } else if (name == "CoreML") {
    std::unordered_map<std::string, std::string> how{
        {"ModelFormat", "MLProgram"},
        {"MLComputeUnits", kind == Kind::Npu ? "CPUAndNeuralEngine" : kind == Kind::Gpu ? "CPUAndGPU" : "CPUOnly"},
        {"RequireStaticInputShapes", "1"}};
    if (!options.cache.empty() && !path.empty()) how.emplace("ModelCacheDirectory", cache_for(path, options.cache));
    session.AppendExecutionProvider("CoreML", how);
  } else {
    session.AppendExecutionProvider(name, {});
  }
}

class OnnxModel final : public Model {
public:
  explicit OnnxModel(Runtime &r) : runtime_(r) {}

  /// The model is in `path`, or in `content` if that is not empty.
  std::error_code load(Kind kind, const std::string &path, std::string_view content, const FileOptions &options) {
    const auto make = [&](const std::vector<std::pair<std::string, int64_t>> &sizes) {
      Ort::SessionOptions how;
      how.SetGraphOptimizationLevel(ORT_ENABLE_ALL);
      if (options.threads > 0) how.SetIntraOpNumThreads(options.threads);
      how.AddConfigEntry("session.intra_op.allow_spinning", options.spin ? "1" : "0");
      how.AddConfigEntry("session.record_ep_graph_assignment_info", "1");
      for (const auto &[name, size] : sizes) how.AddFreeDimensionOverrideByName(name.c_str(), size);
      choose(how, kind, path, options);
      return content.empty() ? Ort::Session(runtime_.env, path.c_str(), how) : Ort::Session(runtime_.env, content.data(), content.size(), how);
    };
    session_ = make({});
    std::vector<std::pair<std::string, int64_t>> sizes;
    if (const auto e = describe_inputs(options, sizes)) return e;
    // Once more, knowing the sizes: it can prepare more, and knows those of the outputs.
    if (!sizes.empty()) session_ = make(sizes);
    if (const auto e = try_out(options)) return e;

    const auto about = session_.GetModelMetadata();
    Ort::AllocatorWithDefaultOptions memory;
    if (const auto names = about.LookupCustomMetadataMapAllocated("names", memory)) labels_ = labels_from(names.get());
    std::error_code ignored;
    memory_ = content.empty() ? static_cast<std::size_t>(std::filesystem::file_size(path, ignored)) : content.size();
    if (ignored) memory_ = 0;
    placement_ = std::string("ONNX Runtime ") + OrtGetApiBase()->GetVersionString();
    std::map<std::string, std::size_t> parts;
    for (const auto &g : session_.GetEpGraphAssignmentInfo()) parts[g.GetEpName()] += g.GetNodes().size();
    for (const auto &[name, n] : parts) placement_ += ", " + name + " " + std::to_string(n);
    return {};
  }
  [[nodiscard]] std::string placement() const override { return placement_; }

private:
  static std::error_code refuse(const FileOptions &options, const std::string &what, const char *why) {
    say(options, what + ": " + why);
    return std::make_error_code(std::errc::not_supported);
  }

  std::error_code describe_inputs(const FileOptions &options, std::vector<std::pair<std::string, int64_t>> &sizes) {
    Ort::AllocatorWithDefaultOptions memory;
    for (std::size_t i = 0; i < session_.GetInputCount(); ++i) {
      Tensor t{.name = session_.GetInputNameAllocated(i, memory).get()};
      const auto type_info = session_.GetInputTypeInfo(i);
      if (type_info.GetONNXType() != ONNX_TYPE_TENSOR) return refuse(options, "input " + t.name, "no array");
      const auto info = type_info.GetTensorTypeAndShapeInfo();
      const auto type = type_of(info.GetElementType());
      if (!type) return refuse(options, "input " + t.name, "an unusual type");
      t.type = *type;
      const auto shape = info.GetShape();
      const auto names = info.GetSymbolicDimensions();
      const auto wanted = options.shapes.find(t.name);
      if (wanted != options.shapes.end() && wanted->second.size() != shape.size()) return refuse(options, "input " + t.name, "FileOptions::shapes has another number of sizes for it");
      for (std::size_t d = 0; d < shape.size(); ++d) {
        std::size_t size = shape[d] > 0 ? static_cast<std::size_t>(shape[d]) : 0;
        if (wanted != options.shapes.end()) {
          if (size != 0 && size != wanted->second[d]) return refuse(options, "input " + t.name, "it only takes another size than FileOptions::shapes has");
          size = wanted->second[d];
        } else if (size == 0 && d == 0) {
          size = 1; // how many at a time
        }
        if (size == 0) return refuse(options, "input " + t.name, "it has no usual size: say which, with FileOptions::shapes");
        if (shape[d] <= 0 && names[d] != nullptr && *names[d] != 0) sizes.emplace_back(names[d], static_cast<int64_t>(size));
        t.shape.push_back(size);
      }
      if (t.shape.empty()) t.shape = {1};
      input_shapes_.emplace_back(shape.empty() ? std::vector<int64_t>{} : std::vector<int64_t>(t.shape.begin(), t.shape.end()));
      input_types_.push_back(info.GetElementType());
      inputs_.push_back(std::move(t));
    }
    for (const Tensor &t : inputs_) input_names_.push_back(t.name.c_str());
    if (inputs_.empty()) return refuse(options, "the model", "it has no inputs");
    return {};
  }

  /// One run, which tells what the outputs are really like.
  std::error_code try_out(const FileOptions &options) {
    Ort::AllocatorWithDefaultOptions memory;
    std::vector<std::vector<int64_t>> said;
    for (std::size_t i = 0; i < session_.GetOutputCount(); ++i) {
      Tensor t{.name = session_.GetOutputNameAllocated(i, memory).get()};
      const auto type_info = session_.GetOutputTypeInfo(i);
      if (type_info.GetONNXType() != ONNX_TYPE_TENSOR) return refuse(options, "output " + t.name, "no array");
      const auto info = type_info.GetTensorTypeAndShapeInfo();
      const auto type = type_of(info.GetElementType());
      if (!type) return refuse(options, "output " + t.name, "an unusual type");
      t.type = *type;
      output_types_.push_back(info.GetElementType());
      said.push_back(info.GetShape());
      outputs_.push_back(std::move(t));
    }
    for (const Tensor &t : outputs_) output_names_.push_back(t.name.c_str());

    std::vector<Pages> pages;
    std::vector<Ort::Value> in;
    for (std::size_t i = 0; i < inputs_.size(); ++i) in.push_back(value_of(pages.emplace_back(inputs_[i].bytes()).bytes().first(inputs_[i].bytes()), input_shapes_[i], input_types_[i]));
    const auto result = session_.Run(Ort::RunOptions{nullptr}, input_names_.data(), in.data(), in.size(), output_names_.data(), output_names_.size());
    for (std::size_t i = 0; i < outputs_.size(); ++i) {
      Tensor &t = outputs_[i];
      const auto shape = result[i].GetTensorTypeAndShapeInfo().GetShape();
      if (const auto wanted = options.shapes.find(t.name); wanted != options.shapes.end()) {
        if (wanted->second.size() != shape.size() || std::ranges::contains(wanted->second, 0U)) return refuse(options, "output " + t.name, "FileOptions::shapes has something else for it");
        t.shape = wanted->second;
        t.variable = true;
        output_shapes_.emplace_back(t.shape.begin(), t.shape.end());
        continue;
      }
      bool ones = true; // all before it
      for (std::size_t d = 0; d < shape.size(); ++d) {
        auto size = static_cast<std::size_t>(shape[d]);
        // One where nobody has said how many: one picture at a time gives one answer.
        if (ones && !t.variable && (size == 0 || (size != 1 && (d >= said[i].size() || said[i][d] < 0)))) {
          t.variable = true;
          size = std::max({options.most_rows, size, std::size_t{1}});
        } else if (size == 0) {
          return refuse(options, "output " + t.name, "more than its first size is variable");
        }
        ones = ones && size == 1;
        t.shape.push_back(size);
      }
      output_shapes_.emplace_back(t.shape.begin(), t.shape.end());
      if (t.shape.empty()) t.shape = {1};
    }
    return outputs_.empty() ? refuse(options, "the model", "it has no outputs") : std::error_code{};
  }

  static Ort::Value value_of(std::span<std::byte> memory, const std::vector<int64_t> &shape, ONNXTensorElementDataType type) {
    static const auto *const where = new Ort::MemoryInfo(Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault)); // NOLINT(cppcoreguidelines-owning-memory)
    return Ort::Value::CreateTensor(*where, memory.data(), memory.size(), shape.data(), shape.size(), type);
  }

  class OnnxWork final : public Work {
  public:
    OnnxWork(OnnxModel &model, std::span<const std::span<std::byte>> in, std::span<const std::span<std::byte>> out) : model_(model), out_(out.begin(), out.end()) {
      for (std::size_t i = 0; i < in.size(); ++i) inputs_.push_back(value_of(in[i], model.input_shapes_[i], model.input_types_[i]));
      for (std::size_t i = 0; i < out.size(); ++i)
        outputs_.push_back(model.outputs_[i].variable ? Ort::Value{nullptr} : value_of(out[i], model.output_shapes_[i], model.output_types_[i]));
    }
    void start(Done done) noexcept override {
      try {
        if (!model_.runtime_.threads.submit([this, done] { done(compute()); })) done(std::make_error_code(std::errc::operation_canceled));
      } catch (...) {
        done(std::make_error_code(std::errc::resource_unavailable_try_again));
      }
    }

  private:
    std::error_code compute() noexcept {
      try {
        model_.session_.Run(Ort::RunOptions{nullptr}, model_.input_names_.data(), inputs_.data(), inputs_.size(), model_.output_names_.data(), outputs_.data(), outputs_.size());
        for (std::size_t i = 0; i < outputs_.size(); ++i) {
          if (!model_.outputs_[i].variable) continue;
          const Ort::Value given = std::exchange(outputs_[i], Ort::Value{nullptr});
          if (!fetch(given, i)) return std::make_error_code(std::errc::io_error);
        }
        return {};
      } catch (const std::exception &) {
        for (std::size_t i = 0; i < outputs_.size(); ++i)
          if (model_.outputs_[i].variable) outputs_[i] = Ort::Value{nullptr};
        return std::make_error_code(std::errc::io_error);
      }
    }
    /// As much as fits; the rest is 0. The first size that is not 1 is the variable one, so the bytes are one after the other.
    [[nodiscard]] bool fetch(const Ort::Value &given, std::size_t i) const {
      const Tensor &t = model_.outputs_[i];
      const auto shape = given.GetTensorTypeAndShapeInfo().GetShape();
      if (shape.size() != t.shape.size()) return false;
      std::size_t bytes = size_of(t.type);
      bool found = false;
      for (std::size_t d = 0; d < shape.size(); ++d) {
        const auto size = static_cast<std::size_t>(shape[d]);
        if (size != t.shape[d] && std::exchange(found, true)) return false;
        bytes *= size;
      }
      bytes = std::min(bytes, out_[i].size());
      if (bytes != 0) std::memcpy(out_[i].data(), given.GetTensorRawData(), bytes);
      std::ranges::fill(out_[i].subspan(bytes), std::byte{});
      return true;
    }

    OnnxModel &model_; ///< The job keeps it.
    std::vector<std::span<std::byte>> out_;
    std::vector<Ort::Value> inputs_;
    std::vector<Ort::Value> outputs_;
  };

  Result<std::unique_ptr<Work>> make_work(std::span<const std::span<std::byte>> in, std::span<const std::span<std::byte>> out) override {
    try {
      return std::make_unique<OnnxWork>(*this, in, out);
    } catch (const Ort::Exception &) {
      return failed(std::errc::invalid_argument);
    }
  }

  Runtime &runtime_;
  Ort::Session session_{nullptr};
  std::vector<std::vector<int64_t>> input_shapes_; ///< Empty for a single number.
  std::vector<std::vector<int64_t>> output_shapes_;
  std::vector<ONNXTensorElementDataType> input_types_;
  std::vector<ONNXTensorElementDataType> output_types_;
  std::vector<const char *> input_names_;
  std::vector<const char *> output_names_;
  std::string placement_;
};

Result<std::shared_ptr<Model>> load(Kind kind, const std::string &path, std::string_view content, const FileOptions &options) {
  Runtime *const r = runtime();
  if (r == nullptr) {
    say(options, "ONNX Runtime cannot be used");
    return failed(std::errc::not_supported);
  }
  std::error_code e;
  if (content.empty() && !std::filesystem::exists(path, e)) {
    say(options, "there is no such file");
    return failed(std::errc::no_such_file_or_directory);
  }
  try {
    auto model = std::make_shared<OnnxModel>(*r);
    if (const auto error = model->load(kind, path, content, options)) return std::unexpected(error);
    return model;
  } catch (const std::exception &x) {
    say(options, x.what());
    return failed(std::errc::invalid_argument);
  }
}

/// The GPU of a machine without macOS.
class Cuda final : public Device {
public:
  [[nodiscard]] Kind kind() const noexcept override { return Kind::Gpu; }
  [[nodiscard]] std::string_view name() const noexcept override { return "CUDA"; }
  Result<std::shared_ptr<Model>> load(const Network &network) override {
    if (!network.valid()) return failed(std::errc::invalid_argument);
    return accel::load(Kind::Gpu, {}, to_onnx(network), {});
  }
};

} // namespace

Result<void> use_onnx() {
  if (runtime() == nullptr) return failed(std::errc::not_supported);
  static std::once_flag once;
  std::call_once(once, [] {
    add_loader(".onnx", [](Kind kind, const std::string &path, const FileOptions &options) { return load(kind, path, {}, options); });
    if (std::ranges::contains(onnx_providers(), "CUDAExecutionProvider"))
      add_backend([] { return std::vector<std::shared_ptr<Device>>{std::make_shared<Cuda>()}; });
  });
  return {};
}

std::vector<std::string> onnx_providers() {
  if (runtime() == nullptr) return {};
  return Ort::GetAvailableProviders();
}

// https://github.com/onnx/onnx/blob/main/onnx/onnx.proto
std::string to_onnx(const Network &network) {
  constexpr uint64_t kFloat = 1;
  const auto value = [](std::string_view name, std::size_t size) {
    const auto shape = Message().message(1, Message().number(1, 1)).message(1, Message().number(1, size));
    return Message().bytes(1, name).message(2, Message().message(1, Message().number(1, kFloat).message(2, shape)));
  };
  Message graph;
  std::string from = "input";
  std::size_t inputs = network.inputs;
  for (std::size_t i = 0; i < network.layers.size(); ++i) {
    const Layer &l = network.layers[i];
    const std::string to = i + 1 == network.layers.size() ? "output" : "layer" + std::to_string(i);
    const std::string sum = l.relu ? to + "_sum" : to;
    // The weights have a row for each output, which is Gemm's transB.
    constexpr uint64_t kInt = 2;
    Message node;
    node.bytes(1, from).bytes(1, to + "_weights");
    if (!l.bias.empty()) node.bytes(1, to + "_bias");
    node.bytes(2, sum).bytes(4, "Gemm").message(5, Message().bytes(1, "transB").number(3, 1).number(20, kInt));
    graph.message(1, node);
    if (l.relu) graph.message(1, Message().bytes(1, sum).bytes(2, to).bytes(4, "Relu"));
    graph.message(5, Message().number(1, l.outputs).number(1, inputs).number(2, kFloat).bytes(8, to + "_weights").floats(9, l.weights));
    if (!l.bias.empty()) graph.message(5, Message().number(1, l.outputs).number(2, kFloat).bytes(8, to + "_bias").floats(9, l.bias));
    from = to;
    inputs = l.outputs;
  }
  graph.bytes(2, "network").message(11, value("input", network.inputs)).message(12, value("output", network.outputs()));
  return Message().number(1, 8).message(7, graph).message(8, Message().number(2, 13)).data_;
}

} // namespace qbuem::accel
