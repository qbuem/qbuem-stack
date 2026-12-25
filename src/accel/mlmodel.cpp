// The format of Core ML's files, as much as is needed for layers one after the other. It is a protocol buffer:
// https://apple.github.io/coremltools/mlmodel/Format/Model.html

#include "backends.hpp"
#include "protobuf.hpp"

namespace qbuem::accel::detail {
namespace {

Message feature(std::string_view name, std::size_t size) {
  constexpr uint64_t kFloat32 = 65568;
  return Message().bytes(1, name).message(3, Message().message(5, Message().number(1, size).number(2, kFloat32)));
}

} // namespace

std::string to_mlmodel(const Network &network) {
  Message layers;
  std::size_t inputs = network.inputs;
  std::string from = "input";
  for (std::size_t i = 0; i < network.layers.size(); ++i) {
    const Layer &l = network.layers[i];
    const std::string to = i + 1 == network.layers.size() ? "output" : "layer" + std::to_string(i);
    const std::string sum = l.relu ? to + "_sum" : to;
    Message product;
    product.number(1, inputs).number(2, l.outputs).message(20, Message().floats(1, l.weights));
    if (!l.bias.empty()) product.number(10, 1).message(21, Message().floats(1, l.bias));
    layers.message(1, Message().bytes(1, sum).bytes(2, from).bytes(3, sum).message(140, product));
    // Activation 10 is ReLU, which has no parameters.
    if (l.relu) layers.message(1, Message().bytes(1, to).bytes(2, sum).bytes(3, to).message(130, Message().message(10, Message())));
    from = to;
    inputs = l.outputs;
  }
  return Message()
      .number(1, 1)
      .message(2, Message().message(1, feature("input", network.inputs)).message(10, feature("output", network.outputs())))
      .message(500, layers)
      .data_;
}

} // namespace qbuem::accel::detail
