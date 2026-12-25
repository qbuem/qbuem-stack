#pragma once

/**
 * @file qbuem/accel/onnx.hpp
 * @brief Files with neural networks in the ONNX format, on Linux too, with ONNX Runtime.
 * @ingroup qbuem_accel
 *
 * Link to `qbuem-stack::accel-onnx`, which is there with the CMake option `QBUEM_ONNX`.
 *
 * @code
 * int main() {
 *   accel::use_onnx();                                   // first of all
 *   auto model = accel::find(accel::Kind::Cpu)->load_file("detector.onnx");
 *   ...
 * }
 * @endcode
 *
 * | device | with |
 * |--------|------|
 * | CPU    | its own |
 * | GPU    | macOS: Core ML; Linux: CUDA, if this ONNX Runtime has it |
 * | NPU    | macOS: Core ML |
 *
 * Others with FileOptions::provider. What a provider cannot do, ONNX Runtime does on the CPU; Model::placement() says how much that is.
 * CUDA, TensorRT and the other providers for Linux have not been tried by us.
 */

#include <qbuem/accel/accel.hpp>

namespace qbuem::accel {

/**
 * @brief From now on devices read `.onnx`, and if ONNX Runtime has CUDA find(Kind::Gpu) gives that.
 *
 * The usual ONNX Runtime sends data about its use to Microsoft. This switches that off, with the environment variable
 * `ORT_DISABLE_TELEMETRY`, unless that is set already. So call it at the beginning of main(), before there are other threads, and
 * before anything else uses ONNX Runtime. More than once does no harm.
 *
 * `not_supported` if the library that is found is older than the one this was built with.
 */
Result<void> use_onnx();
/// What this ONNX Runtime has been built with, as it calls them. Whether they work here, only load_file() tells.
[[nodiscard]] std::vector<std::string> onnx_providers();
/// The content of an `.onnx` file with this network. The input is called "input" and the output "output".
[[nodiscard]] std::string to_onnx(const Network &network);

} // namespace qbuem::accel
