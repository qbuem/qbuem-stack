// A schema and a message from somebody who means harm: a value or an error, and no more memory than the message allows.
#include <qbuem/msg/wire.hpp>

#include <array>
#include <cstdint>
#include <cstdlib>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace fuzz {
enum class State : uint8_t { New, Paid };
struct Point {
  float x = 0, y = 0;
};
struct Item {
  std::string name;
  int32_t count = 1;
  bool gift = false;
};
struct Order {
  int64_t id = 0;
  State state{};
  bool fast = false;
  std::array<Point, 2> at{};
  std::string who;
  std::vector<Item> items;
  std::vector<Point> path;
  std::optional<double> tip;
  std::vector<std::vector<int16_t>> deep;
  qbuem::Blob file;
  std::vector<qbuem::Blob> more;
};
} // namespace fuzz

using namespace qbuem;

static void read(const msg::Reader<fuzz::Order> &reader, std::span<const std::byte> bytes) {
  static const std::array<Blob, 2> attached{Blob::copy_of(std::array<std::byte, 3>{}), Blob()};
  const auto r = reader.read(bytes, attached);
  if (!r) return;
  size_t items = r->who.size() + r->items.size() + r->path.size() + r->deep.size();
  for (const auto &i : r->items) items += i.name.size();
  for (const auto &d : r->deep) items += d.size();
  if (items > bytes.size()) std::abort(); // each needs a byte of its own
  if (!msg::Reader<fuzz::Order>().read(msg::to_bytes(*r))) std::abort();
}

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
  const auto bytes = std::as_bytes(std::span(data, size));
  static const msg::Reader<fuzz::Order> same;
  read(same, bytes);
  auto rest = bytes;
  if (const auto schema = msg::Schema::read(rest)) {
    std::vector<std::byte> again;
    schema->write(again);
    std::span<const std::byte> in(again);
    if (msg::Schema::read(in) != *schema) std::abort();
    if (const msg::Reader<fuzz::Order> reader(*schema); reader.ok()) read(reader, rest);
  }
  return 0;
}
