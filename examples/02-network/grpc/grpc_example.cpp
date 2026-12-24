/**
 * @file grpc_example.cpp
 * @brief A gRPC service with all four kinds of methods.
 *
 *   ./grpc_example 50051
 *   grpcurl -plaintext -import-path . -proto greeter.proto -d '{"name": "you"}' \
 *           localhost:50051 example.Greeter/Hello
 *
 * With Protocol Buffers, use the generated classes as message types and leave out the Codec. This
 * example does without, and so encodes the one field of its messages itself:
 *
 *   syntax = "proto3";
 *   package example;
 *   message Text { string name = 1; }
 *   service Greeter {
 *     rpc Hello(Text) returns (Text);
 *     rpc Letters(Text) returns (stream Text);
 *     rpc Join(stream Text) returns (Text);
 *     rpc Shout(stream Text) returns (stream Text);
 *   }
 */

#include <qbuem/grpc/grpc.hpp>

#include <algorithm>
#include <cstdlib>
#include <string>

using namespace qbuem;

struct Text {
  std::string name;
};

template <>
struct qbuem::grpc::Codec<Text> {
  // Field 1, a string: 0x0A, the size as a varint, the bytes.
  static bool encode(const Text &m, std::string &out) {
    out += '\x0A';
    size_t n = m.name.size();
    for (; n >= 0x80; n >>= 7U) out += static_cast<char>(0x80U | (n & 0x7FU));
    out += static_cast<char>(n);
    out += m.name;
    return true;
  }
  static bool decode(std::string_view in, Text &m) {
    if (in.empty()) return true; // a field with its default value is left out
    if (in[0] != '\x0A') return false;
    size_t at = 1;
    size_t n = 0;
    for (unsigned shift = 0; at < in.size() && shift < 32; shift += 7U) {
      const auto byte = static_cast<uint8_t>(in[at++]);
      n |= size_t{byte & 0x7FU} << shift;
      if (byte < 0x80) break;
    }
    if (n != in.size() - at) return false;
    m.name.assign(in.substr(at));
    return true;
  }
};

namespace {

Task<grpc::Outcome<Text>> hello(const Text &in, grpc::Call &) {
  if (in.name.empty()) co_return std::unexpected(grpc::Status(grpc::Code::InvalidArgument, "who are you?"));
  co_return Text{"Hello " + in.name};
}

Task<grpc::Status> letters(const Text &in, grpc::Writer<Text> &out) {
  for (const char c : in.name)
    if (!co_await out.write(Text{std::string(1, c)})) co_return grpc::Status(grpc::Code::Cancelled);
  co_return grpc::Status{};
}

Task<grpc::Outcome<Text>> join(grpc::Reader<Text> &in) {
  Text all;
  while (const auto t = co_await in.read()) all.name += t->name;
  co_return all;
}

Task<grpc::Status> shout(grpc::Reader<Text> &in, grpc::Writer<Text> &out) {
  while (auto t = co_await in.read()) {
    std::ranges::transform(t->name, t->name.begin(), [](char c) { return c >= 'a' && c <= 'z' ? static_cast<char>(c - 32) : c; });
    if (!co_await out.write(*t)) break;
  }
  co_return grpc::Status{};
}

} // namespace

int main(int argc, char **argv) {
  App app;
  grpc::Service(app, "example.Greeter")
      .unary<Text, Text>("Hello", hello)
      .server_stream<Text, Text>("Letters", letters)
      .client_stream<Text, Text>("Join", join)
      .bidi<Text, Text>("Shout", shout);
  return app.listen(argc > 1 ? std::atoi(argv[1]) : 50051) ? EXIT_SUCCESS : EXIT_FAILURE;
}
