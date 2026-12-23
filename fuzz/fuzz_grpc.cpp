// The messages of a gRPC call, cut in any way: the same as when they come in one piece.
#include <qbuem/grpc/grpc.hpp>

#include <cstdlib>
#include <string>
#include <vector>

using namespace qbuem;

namespace {

struct Parts : RequestStream {
  std::string_view rest;
  size_t cut;
  std::string part;
  Step<std::string_view> read() override {
    part = rest.substr(0, cut);
    rest.remove_prefix(part.size());
    if (part.size() % 2 == 0) return part;
    return [](std::string_view p) -> Task<std::string_view> { co_return p; }(part); // it comes later
  }
  [[nodiscard]] bool is_complete() const noexcept override { return rest.empty(); }
};

struct Outcome {
  std::vector<std::string> messages;
  grpc::Code code = grpc::Code::Ok;
  bool operator==(const Outcome &) const = default;
};

Task<void> read_all(grpc::Call &call, Outcome &o) {
  while (const auto m = co_await call.read_bytes()) o.messages.emplace_back(*m);
  o.code = call.error().code;
}

Outcome run(std::string_view wire, size_t cut) {
  Parts parts;
  parts.rest = wire;
  parts.cut = cut;
  Request req;
  req.set_stream(&parts);
  Response res;
  grpc::Call call(req, res, {.max_message = 500});
  Outcome o;
  auto task = read_all(call, o);
  (void)task.resume();
  if (!task.handle.done()) std::abort();
  return o;
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
  if (size == 0) return 0;
  const std::string_view text(reinterpret_cast<const char *>(data) + 1, size - 1);
  (void)grpc::Call::parse_timeout(text);
  (void)grpc::Call::percent_encode(text);
  if (run(text, SIZE_MAX) != run(text, 1U + data[0] % 64U)) std::abort();
  return 0;
}
