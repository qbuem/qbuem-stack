#include <qbuem/http/hpack.hpp>

#include <algorithm>
#include <array>
#include <cstring>
#include <utility>

namespace qbuem {

namespace {

// ─── Huffman ─────────────────────────────────────────────────────────────────

// Lengths of the codes in RFC 7541 Appendix B. The code is canonical: codes of the same length
// follow each other in the order of the symbols. So the lengths are all there is to know.
constexpr size_t kSymbols = 257; // 256 ends a string and must not appear in one
constexpr std::array<uint8_t, kSymbols> kLengths = {
    13, 23, 28, 28, 28, 28, 28, 28, 28, 24, 30, 28, 28, 30, 28, 28, 28, 28, 28, 28, 28, 28, 30, 28, 28, 28,
    28, 28, 28, 28, 28, 28, 6,  10, 10, 12, 13, 6,  8,  11, 10, 10, 8,  11, 8,  6,  6,  6,  5,  5,  5,  6,
    6,  6,  6,  6,  6,  6,  7,  8,  15, 6,  12, 10, 13, 6,  7,  7,  7,  7,  7,  7,  7,  7,  7,  7,  7,  7,
    7,  7,  7,  7,  7,  7,  7,  7,  7,  7,  8,  7,  8,  13, 19, 13, 14, 6,  15, 5,  6,  5,  6,  5,  6,  6,
    6,  5,  7,  7,  6,  6,  6,  5,  6,  7,  6,  5,  5,  6,  7,  7,  7,  7,  7,  15, 11, 14, 13, 28, 20, 22,
    20, 20, 22, 22, 22, 23, 22, 23, 23, 23, 23, 23, 24, 23, 24, 24, 22, 23, 24, 23, 23, 23, 23, 21, 22, 23,
    22, 23, 23, 24, 22, 21, 20, 22, 22, 23, 23, 21, 23, 22, 22, 24, 21, 22, 23, 23, 21, 21, 22, 21, 23, 22,
    23, 23, 20, 22, 22, 22, 23, 22, 22, 23, 26, 26, 20, 19, 22, 23, 22, 25, 26, 26, 26, 27, 27, 26, 24, 25,
    19, 21, 26, 27, 27, 26, 27, 24, 21, 21, 26, 26, 28, 27, 27, 27, 20, 24, 20, 21, 22, 21, 21, 23, 22, 22,
    25, 25, 24, 24, 26, 23, 26, 27, 26, 26, 27, 27, 27, 27, 27, 28, 27, 27, 27, 27, 27, 26, 30};

constexpr unsigned kLongest = 30;
constexpr unsigned kFastBits = 9; // all printable characters but a few

struct Huffman {
  struct Fast {
    uint8_t symbol;
    uint8_t length; ///< 0: longer than kFastBits.
  };
  std::array<Fast, 1U << kFastBits> fast{};
  std::array<uint32_t, kLongest + 1> first{}; ///< The first code of each length ...
  std::array<uint16_t, kLongest + 1> count{};
  std::array<uint16_t, kLongest + 1> place{}; ///< ... and where its symbol is in `symbols`.
  std::array<uint16_t, kSymbols> symbols{};

  consteval Huffman() {
    for (const uint8_t l : kLengths) ++count[l];
    uint32_t code = 0;
    uint16_t n = 0;
    for (unsigned l = 1; l <= kLongest; ++l) {
      code <<= 1U;
      first[l] = code;
      place[l] = n;
      for (size_t s = 0; s < kSymbols; ++s) {
        if (kLengths[s] != l) continue;
        symbols[n++] = static_cast<uint16_t>(s);
        if (l <= kFastBits)
          for (uint32_t rest = 0; rest < (1U << (kFastBits - l)); ++rest)
            fast[(code << (kFastBits - l)) | rest] = {static_cast<uint8_t>(s), static_cast<uint8_t>(l)};
        ++code;
      }
    }
  }
};
constexpr Huffman kHuffman;
static_assert(kHuffman.first[30] + kHuffman.count[30] == 1U << 30U, "every sequence of bits is a code");

// ─── Static table ────────────────────────────────────────────────────────────

struct Pair {
  std::string_view name;
  std::string_view value;
};
constexpr std::array<Pair, 62> kStatic = {{
    {"", ""},
    {":authority", ""},
    {":method", "GET"},
    {":method", "POST"},
    {":path", "/"},
    {":path", "/index.html"},
    {":scheme", "http"},
    {":scheme", "https"},
    {":status", "200"},
    {":status", "204"},
    {":status", "206"},
    {":status", "304"},
    {":status", "400"},
    {":status", "404"},
    {":status", "500"},
    {"accept-charset", ""},
    {"accept-encoding", "gzip, deflate"},
    {"accept-language", ""},
    {"accept-ranges", ""},
    {"accept", ""},
    {"access-control-allow-origin", ""},
    {"age", ""},
    {"allow", ""},
    {"authorization", ""},
    {"cache-control", ""},
    {"content-disposition", ""},
    {"content-encoding", ""},
    {"content-language", ""},
    {"content-length", ""},
    {"content-location", ""},
    {"content-range", ""},
    {"content-type", ""},
    {"cookie", ""},
    {"date", ""},
    {"etag", ""},
    {"expect", ""},
    {"expires", ""},
    {"from", ""},
    {"host", ""},
    {"if-match", ""},
    {"if-modified-since", ""},
    {"if-none-match", ""},
    {"if-range", ""},
    {"if-unmodified-since", ""},
    {"last-modified", ""},
    {"link", ""},
    {"location", ""},
    {"max-forwards", ""},
    {"proxy-authenticate", ""},
    {"proxy-authorization", ""},
    {"range", ""},
    {"referer", ""},
    {"refresh", ""},
    {"retry-after", ""},
    {"server", ""},
    {"set-cookie", ""},
    {"strict-transport-security", ""},
    {"transfer-encoding", ""},
    {"user-agent", ""},
    {"vary", ""},
    {"via", ""},
    {"www-authenticate", ""},
}};
constexpr size_t kFirstName = 15; // before it are the pseudo-header fields
constexpr size_t kEntryOverhead = 32;

constexpr size_t slot_of(std::string_view name) noexcept {
  return (name.size() * 7 + static_cast<uint8_t>(name.front()) * 3U + static_cast<uint8_t>(name.back()) * 5U) % 256;
}
/// Where to find the static entry of a name; the next slot if that is another's.
constexpr std::array<uint8_t, 256> kSlots = [] {
  std::array<uint8_t, 256> slots{};
  for (size_t i = kFirstName; i < kStatic.size(); ++i) {
    size_t s = slot_of(kStatic[i].name);
    while (slots[s] != 0) s = (s + 1) % slots.size();
    slots[s] = static_cast<uint8_t>(i);
  }
  return slots;
}();

size_t static_index(std::string_view name) noexcept {
  if (name.empty()) return 0;
  for (size_t s = slot_of(name); kSlots[s] != 0; s = (s + 1) % kSlots.size())
    if (kStatic[kSlots[s]].name == name) return kSlots[s];
  return 0;
}

void put_integer(std::string &out, uint8_t pattern, unsigned prefix_bits, uint64_t value) {
  const uint64_t max = (1U << prefix_bits) - 1;
  if (value < max) {
    out += static_cast<char>(pattern | value);
    return;
  }
  out += static_cast<char>(pattern | max);
  for (value -= max; value >= 128; value >>= 7U) out += static_cast<char>((value & 127U) | 128U);
  out += static_cast<char>(value);
}

} // namespace

bool hpack_huffman_decode(std::span<const uint8_t> in, std::string &out) {
  out.resize(in.size() * 8 / 5 + 1); // no code is shorter than 5 bits
  char *to = out.data();
  const uint8_t *p = in.data();
  const uint8_t *const end = p + in.size();
  uint64_t bits = 0; // the next ones are at the top
  unsigned n = 0;
  for (;;) {
    while (n <= 56 && p != end) {
      bits |= uint64_t{*p++} << (56 - n);
      n += 8;
    }
    const auto quick = kHuffman.fast[bits >> (64 - kFastBits)];
    unsigned length = quick.length;
    uint16_t symbol = quick.symbol;
    if (length == 0) {
      for (length = kFastBits + 1;; ++length) {
        const auto after_first = static_cast<uint32_t>(bits >> (64 - length)) - kHuffman.first[length];
        if (after_first < kHuffman.count[length]) {
          symbol = kHuffman.symbols[kHuffman.place[length] + after_first];
          break;
        }
      }
    }
    if (length > n) break;
    if (symbol == 256) return false;
    *to++ = static_cast<char>(symbol);
    bits <<= length;
    n -= length;
  }
  // The last byte is filled up with the beginning of the code for the end: ones, less than 8.
  if (n >= 8 || (n > 0 && (bits >> (64 - n)) != (1U << n) - 1)) return false;
  out.resize(static_cast<size_t>(to - out.data()));
  return true;
}

// ─── Decoder ─────────────────────────────────────────────────────────────────

bool HpackDecoder::integer(unsigned prefix_bits, uint64_t &out) noexcept {
  if (at_ == end_) return false;
  const uint8_t max = static_cast<uint8_t>((1U << prefix_bits) - 1);
  out = *at_++ & max;
  if (out < max) return true;
  for (unsigned shift = 0; shift <= 28; shift += 7) { // more than 2^35 is nonsense here
    if (at_ == end_) return false;
    const uint8_t b = *at_++;
    out += uint64_t{b & 127U} << shift;
    if ((b & 128U) == 0) return true;
  }
  return false;
}

bool HpackDecoder::text(std::string &buffer, std::string_view &out) {
  if (at_ == end_) return false;
  const bool huffman = (*at_ & 128U) != 0;
  uint64_t size = 0;
  if (!integer(7, size) || size > static_cast<uint64_t>(end_ - at_)) return false;
  const std::span<const uint8_t> raw(at_, static_cast<size_t>(size));
  at_ += size;
  if (!huffman) {
    out = {reinterpret_cast<const char *>(raw.data()), raw.size()};
    return true;
  }
  if (!hpack_huffman_decode(raw, buffer)) return false;
  out = buffer;
  return true;
}

bool HpackDecoder::lookup(uint64_t index, std::string_view &name, std::string_view &value) const noexcept {
  if (index == 0) return false;
  if (index < kStatic.size()) {
    name = kStatic[index].name;
    value = kStatic[index].value;
    return true;
  }
  index -= kStatic.size();
  if (index >= table_entries()) return false;
  const Entry &e = entries_[entries_.size() - 1 - index];
  name = {bytes_.data() + e.at, e.name};
  value = {bytes_.data() + e.at + e.name, e.value};
  return true;
}

void HpackDecoder::shrink(size_t size) noexcept {
  while (size_ > size) {
    const Entry &e = entries_[oldest_++];
    size_ -= e.name + e.value + kEntryOverhead;
  }
  if (oldest_ == entries_.size()) {
    entries_.clear();
    bytes_.clear();
    oldest_ = 0;
  }
}

/// Leaves the views at the new entry, or, if it has no room at all, at the buffers.
void HpackDecoder::insert(std::string_view &name, std::string_view &value) {
  const size_t size = name.size() + value.size() + kEntryOverhead;
  // The name may be that of an entry which now has to go, or bytes_ may move.
  if (name.data() >= bytes_.data() && name.data() < bytes_.data() + bytes_.size()) name = name_buffer_.assign(name);
  if (size > max_size_) {
    shrink(0);
    return;
  }
  shrink(max_size_ - size);
  if (oldest_ > 0 && oldest_ >= entries_.size() - oldest_) { // half of it is gone: move up
    const uint32_t gone = entries_[oldest_].at;
    bytes_.erase(0, gone);
    entries_.erase(entries_.begin(), entries_.begin() + static_cast<std::ptrdiff_t>(oldest_));
    for (Entry &e : entries_) e.at -= gone;
    oldest_ = 0;
  }
  const Entry e{static_cast<uint32_t>(bytes_.size()), static_cast<uint32_t>(name.size()),
                static_cast<uint32_t>(value.size())};
  bytes_ += name;
  bytes_ += value;
  entries_.push_back(e);
  size_ += size;
  name = {bytes_.data() + e.at, e.name};
  value = {bytes_.data() + e.at + e.name, e.value};
}

HpackDecoder::Step HpackDecoder::next(std::string_view &name, std::string_view &value) {
  uint64_t n = 0;
  while (at_ != end_ && (*at_ & 0xE0U) == 0x20U) { // a new size of the table: only at the beginning
    if (!first_ || !integer(5, n) || n > limit_) return Step::Error;
    max_size_ = static_cast<size_t>(n);
    shrink(max_size_);
  }
  if (at_ == end_) return Step::End;
  first_ = false;

  if ((*at_ & 0x80U) != 0) // from a table
    return integer(7, n) && lookup(n, name, value) ? Step::Field : Step::Error;

  const bool keep = (*at_ & 0x40U) != 0;
  if (!integer(keep ? 6 : 4, n)) return Step::Error;
  if (n != 0 ? !lookup(n, name, value) : !text(name_buffer_, name)) return Step::Error;
  if (!text(value_buffer_, value)) return Step::Error;
  if (keep) insert(name, value);
  return Step::Field;
}

// ─── Encoder ─────────────────────────────────────────────────────────────────

void HpackEncoder::status(std::string &out, int code) {
  switch (code) {
  case 200: out += '\x88'; return;
  case 204: out += '\x89'; return;
  case 206: out += '\x8a'; return;
  case 304: out += '\x8b'; return;
  case 400: out += '\x8c'; return;
  case 404: out += '\x8d'; return;
  case 500: out += '\x8e'; return;
  default: break;
  }
  out += '\x08'; // the name from entry 8
  out += '\x03';
  out += static_cast<char>('0' + code / 100 % 10);
  out += static_cast<char>('0' + code / 10 % 10);
  out += static_cast<char>('0' + code % 10);
}

void HpackEncoder::field(std::string &out, std::string_view name, std::string_view value, bool secret) {
  constexpr size_t kShort = 64;
  std::array<char, kShort> small; // NOLINT(cppcoreguidelines-pro-type-member-init)
  std::string large;
  char *lower = small.data();
  if (name.size() > kShort) {
    large.resize(name.size());
    lower = large.data();
  }
  std::ranges::transform(name, lower, [](char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c + 32) : c; });
  const std::string_view low(lower, name.size());

  const size_t index = static_index(low);
  put_integer(out, secret ? 0x10 : 0x00, 4, index);
  if (index == 0) {
    put_integer(out, 0, 7, low.size());
    out += low;
  }
  put_integer(out, 0, 7, value.size());
  out += value;
}

} // namespace qbuem
