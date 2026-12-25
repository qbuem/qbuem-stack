#pragma once

/**
 * @file qbuem/http/hpack.hpp
 * @brief HPACK, the header compression of HTTP/2 (RFC 7541).
 * @defgroup qbuem_hpack HPACK
 * @ingroup qbuem_http
 * @{
 */

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace qbuem {

/**
 * @brief Reads header blocks. One per connection, and every block of it has to go through.
 *
 * @code
 * decoder.start(block);
 * std::string_view name, value;
 * while ((step = decoder.next(name, value)) == HpackDecoder::Step::Field) use(name, value);
 * if (step == HpackDecoder::Step::Error) close_connection(); // COMPRESSION_ERROR
 * @endcode
 */
class HpackDecoder {
public:
  /// What next() has found: a field, the end of the block, or that the block is wrong.
  enum class Step : uint8_t { Field, End, Error };

  /// @param max_table_size SETTINGS_HEADER_TABLE_SIZE as told to the other side.
  explicit HpackDecoder(size_t max_table_size = 4096) noexcept : limit_(max_table_size), max_size_(max_table_size) {}

  /// `block` has to stay until the end.
  void start(std::span<const uint8_t> block) noexcept {
    at_ = block.data();
    end_ = at_ + block.size();
    first_ = true;
  }

  /// The views are valid until the next call.
  Step next(std::string_view &name, std::string_view &value);

  /// Of the dynamic table, as RFC 7541 §4.1 counts it.
  [[nodiscard]] size_t table_size() const noexcept { return size_; }
  /// Fields in the dynamic table.
  [[nodiscard]] size_t table_entries() const noexcept { return entries_.size() - oldest_; }

private:
  struct Entry {
    uint32_t at; ///< In bytes_: the name, and then the value.
    uint32_t name;
    uint32_t value;
  };

  bool integer(unsigned prefix_bits, uint64_t &out) noexcept;
  bool text(std::string &buffer, std::string_view &out);
  bool lookup(uint64_t index, std::string_view &name, std::string_view &value) const noexcept;
  void insert(std::string_view &name, std::string_view &value);
  void shrink(size_t size) noexcept;

  const uint8_t *at_ = nullptr;
  const uint8_t *end_ = nullptr;
  bool first_ = true;    ///< No field in this block yet.
  size_t limit_;         ///< What the other side may use.
  size_t max_size_;      ///< What it does use.
  size_t size_ = 0;
  std::vector<Entry> entries_; ///< Oldest first; those before oldest_ are gone.
  size_t oldest_ = 0;
  std::string bytes_;
  std::string name_buffer_;
  std::string value_buffer_;
};

/**
 * @brief Writes header blocks.
 *
 * Uses the static table only and no Huffman code: the blocks are larger than they could be, but
 * they cost little more than a copy, and a connection needs no memory for a table.
 */
class HpackEncoder {
public:
  /// At the beginning of the first block of a connection: says that there is no dynamic table.
  static void no_table(std::string &out) { out += '\x20'; }

  /// The field `:status`.
  static void status(std::string &out, int code);

  /// `name` may have upper-case letters; they are sent as lower-case ones, as HTTP/2 demands.
  /// @param secret Tell proxies not to keep it in a table (RFC 7541 §7.1.3).
  static void field(std::string &out, std::string_view name, std::string_view value, bool secret = false);
};

/// Decode a Huffman-coded string (RFC 7541 §5.2). False if it is not valid.
bool hpack_huffman_decode(std::span<const uint8_t> in, std::string &out);

} // namespace qbuem

/** @} */
