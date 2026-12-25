#pragma once

// Writes protocol buffers, which are the format of Core ML's files and of ONNX.

#include <bit>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace qbuem::accel::detail {

class Message {
public:
  Message &number(uint32_t field, uint64_t value) {
    varint(field << 3U);
    varint(value);
    return *this;
  }
  Message &bytes(uint32_t field, std::string_view value) {
    varint(field << 3U | 2U);
    varint(value.size());
    data_ += value;
    return *this;
  }
  Message &message(uint32_t field, const Message &m) { return bytes(field, m.data_); }
  Message &floats(uint32_t field, const std::vector<float> &values) {
    static_assert(std::endian::native == std::endian::little);
    return bytes(field, {reinterpret_cast<const char *>(values.data()), values.size() * sizeof(float)});
  }
  std::string data_;

private:
  void varint(uint64_t v) {
    for (; v >= 0x80; v >>= 7U) data_ += static_cast<char>(v | 0x80U);
    data_ += static_cast<char>(v);
  }
};

} // namespace qbuem::accel::detail
