// JPEG (ITU T.81), baseline: what cameras send, and what every browser shows.

#include "strip.hpp"

#include <qbuem/video/stream.hpp>

#include <bit>
#include <memory>

namespace qbuem::video {

namespace {

using Bytes = std::span<const uint8_t>;
std::unexpected<std::error_code> failed(std::errc e) { return std::unexpected(std::make_error_code(e)); }

constexpr std::array<uint8_t, 64> kZigzag{0,  1,  8,  16, 9,  2,  3,  10, 17, 24, 32, 25, 18, 11, 4,  5,  12, 19, 26, 33, 40, 48,
                                          41, 34, 27, 20, 13, 6,  7,  14, 21, 28, 35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23,
                                          30, 37, 44, 51, 58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63};

// The tables of Annex K, in the order of the picture.
constexpr std::array<uint8_t, 64> kLumaQuant{16, 11, 10, 16, 24, 40, 51,  61,  12, 12, 14, 19, 26, 58,  60,  55,  14, 13, 16, 24, 40,  57,
                                             69, 56, 14, 17, 22, 29, 51,  87,  80, 62, 18, 22, 37, 56,  68,  109, 103, 77, 24, 35, 55, 64,
                                             81, 104, 113, 92, 49, 64, 78, 87, 103, 121, 120, 101, 72, 92, 95, 98, 112, 100, 103, 99};
constexpr std::array<uint8_t, 64> kColourQuant{17, 18, 24, 47, 99, 99, 99, 99, 18, 21, 26, 66, 99, 99, 99, 99, 24, 26, 56, 99, 99, 99,
                                               99, 99, 47, 66, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99,
                                               99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99};

struct HuffmanSpec {
  std::array<uint8_t, 16> counts{}; ///< Of codes with 1 to 16 bits.
  std::array<uint8_t, 256> symbols{};
  int size = 0;
};
template <std::size_t N>
constexpr HuffmanSpec spec(const std::array<uint8_t, 16> &counts, const std::array<uint8_t, N> &symbols) {
  HuffmanSpec s{.counts = counts, .size = static_cast<int>(N)};
  std::copy(symbols.begin(), symbols.end(), s.symbols.begin());
  return s;
}
constexpr std::array<uint8_t, 12> kDigits{0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11};
constexpr HuffmanSpec kLumaDc = spec({0, 1, 5, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0}, kDigits);
constexpr HuffmanSpec kColourDc = spec({0, 3, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0}, kDigits);
constexpr HuffmanSpec kLumaAc = spec(
    {0, 2, 1, 3, 3, 2, 4, 3, 5, 5, 4, 4, 0, 0, 1, 0x7d},
    std::array<uint8_t, 162>{
        0x01, 0x02, 0x03, 0x00, 0x04, 0x11, 0x05, 0x12, 0x21, 0x31, 0x41, 0x06, 0x13, 0x51, 0x61, 0x07, 0x22, 0x71, 0x14, 0x32, 0x81,
        0x91, 0xa1, 0x08, 0x23, 0x42, 0xb1, 0xc1, 0x15, 0x52, 0xd1, 0xf0, 0x24, 0x33, 0x62, 0x72, 0x82, 0x09, 0x0a, 0x16, 0x17, 0x18,
        0x19, 0x1a, 0x25, 0x26, 0x27, 0x28, 0x29, 0x2a, 0x34, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3a, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48,
        0x49, 0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5a, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69, 0x6a, 0x73, 0x74, 0x75,
        0x76, 0x77, 0x78, 0x79, 0x7a, 0x83, 0x84, 0x85, 0x86, 0x87, 0x88, 0x89, 0x8a, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99,
        0x9a, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa7, 0xa8, 0xa9, 0xaa, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba, 0xc2, 0xc3,
        0xc4, 0xc5, 0xc6, 0xc7, 0xc8, 0xc9, 0xca, 0xd2, 0xd3, 0xd4, 0xd5, 0xd6, 0xd7, 0xd8, 0xd9, 0xda, 0xe1, 0xe2, 0xe3, 0xe4, 0xe5,
        0xe6, 0xe7, 0xe8, 0xe9, 0xea, 0xf1, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8, 0xf9, 0xfa});
constexpr HuffmanSpec kColourAc = spec(
    {0, 2, 1, 2, 4, 4, 3, 4, 7, 5, 4, 4, 0, 1, 2, 0x77},
    std::array<uint8_t, 162>{
        0x00, 0x01, 0x02, 0x03, 0x11, 0x04, 0x05, 0x21, 0x31, 0x06, 0x12, 0x41, 0x51, 0x07, 0x61, 0x71, 0x13, 0x22, 0x32, 0x81, 0x08,
        0x14, 0x42, 0x91, 0xa1, 0xb1, 0xc1, 0x09, 0x23, 0x33, 0x52, 0xf0, 0x15, 0x62, 0x72, 0xd1, 0x0a, 0x16, 0x24, 0x34, 0xe1, 0x25,
        0xf1, 0x17, 0x18, 0x19, 0x1a, 0x26, 0x27, 0x28, 0x29, 0x2a, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3a, 0x43, 0x44, 0x45, 0x46, 0x47,
        0x48, 0x49, 0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5a, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69, 0x6a, 0x73, 0x74,
        0x75, 0x76, 0x77, 0x78, 0x79, 0x7a, 0x82, 0x83, 0x84, 0x85, 0x86, 0x87, 0x88, 0x89, 0x8a, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97,
        0x98, 0x99, 0x9a, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa7, 0xa8, 0xa9, 0xaa, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba,
        0xc2, 0xc3, 0xc4, 0xc5, 0xc6, 0xc7, 0xc8, 0xc9, 0xca, 0xd2, 0xd3, 0xd4, 0xd5, 0xd6, 0xd7, 0xd8, 0xd9, 0xda, 0xe2, 0xe3, 0xe4,
        0xe5, 0xe6, 0xe7, 0xe8, 0xe9, 0xea, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8, 0xf9, 0xfa});

// ─── The transform ────────────────────────────────────────────────────────────
// Arai, Agui and Nakajima. All 8 columns at once, which compilers turn into vectors, then the same after a transposition.
// Its results are scaled by kScale for row and column; that is put into the tables for the quantization.

using Row = std::array<float, 8>;
using Block = std::array<Row, 8>;
constexpr Row kScale{1.0F, 1.387039845F, 1.306562965F, 1.175875602F, 1.0F, 0.785694958F, 0.541196100F, 0.275899379F};

void transpose(Block &b) noexcept {
  for (std::size_t i = 0; i < 8; ++i)
    for (std::size_t j = 0; j < i; ++j) std::swap(b[i][j], b[j][i]);
}

void forward(Block &d) noexcept {
  for (std::size_t i = 0; i < 8; ++i) {
    const float t0 = d[0][i] + d[7][i];
    const float t7 = d[0][i] - d[7][i];
    const float t1 = d[1][i] + d[6][i];
    const float t6 = d[1][i] - d[6][i];
    const float t2 = d[2][i] + d[5][i];
    const float t5 = d[2][i] - d[5][i];
    const float t3 = d[3][i] + d[4][i];
    const float t4 = d[3][i] - d[4][i];
    const float a = t0 + t3;
    const float b = t0 - t3;
    const float c = t1 + t2;
    const float z1 = (t1 - t2 + b) * 0.707106781F;
    d[0][i] = a + c;
    d[4][i] = a - c;
    d[2][i] = b + z1;
    d[6][i] = b - z1;
    const float o1 = t4 + t5;
    const float o2 = t6 + t7;
    const float z5 = (o1 - o2) * 0.382683433F;
    const float z2 = 0.541196100F * o1 + z5;
    const float z4 = 1.306562965F * o2 + z5;
    const float z3 = (t5 + t6) * 0.707106781F;
    const float p = t7 + z3;
    const float q = t7 - z3;
    d[5][i] = q + z2;
    d[3][i] = q - z2;
    d[1][i] = p + z4;
    d[7][i] = p - z4;
  }
}

void backward(Block &d) noexcept {
  for (std::size_t i = 0; i < 8; ++i) {
    const float a = d[0][i] + d[4][i];
    const float b = d[0][i] - d[4][i];
    const float c = d[2][i] + d[6][i];
    const float e = (d[2][i] - d[6][i]) * 1.414213562F - c;
    const float t0 = a + c;
    const float t3 = a - c;
    const float t1 = b + e;
    const float t2 = b - e;
    const float z13 = d[5][i] + d[3][i];
    const float z10 = d[5][i] - d[3][i];
    const float z11 = d[1][i] + d[7][i];
    const float z12 = d[1][i] - d[7][i];
    const float t7 = z11 + z13;
    const float z5 = (z10 + z12) * 1.847759065F;
    const float t6 = z5 - 2.613125930F * z10 - t7;
    const float t5 = (z11 - z13) * 1.414213562F - t6;
    const float t4 = 1.082392200F * z12 - z5 + t5;
    d[0][i] = t0 + t7;
    d[7][i] = t0 - t7;
    d[1][i] = t1 + t6;
    d[6][i] = t1 - t6;
    d[2][i] = t2 + t5;
    d[5][i] = t2 - t5;
    d[4][i] = t3 + t4;
    d[3][i] = t3 - t4;
  }
}

// ─── Encoder ──────────────────────────────────────────────────────────────────

struct Code {
  uint16_t bits = 0;
  uint8_t length = 0;
};
constexpr std::array<Code, 256> codes_of(const HuffmanSpec &s) {
  std::array<Code, 256> out{};
  uint32_t code = 0;
  std::size_t k = 0;
  for (std::size_t length = 1; length <= 16; ++length, code <<= 1U)
    for (int i = 0; i < s.counts[length - 1]; ++i) out[s.symbols[k++]] = {.bits = static_cast<uint16_t>(code++), .length = static_cast<uint8_t>(length)};
  return out;
}

class BitWriter {
public:
  /// `at` needs room: for all that is written, twice.
  explicit BitWriter(uint8_t *at) noexcept : at_(at) {}
  void put(uint32_t bits, uint32_t length) noexcept {
    held_ = held_ << length | bits;
    n_ += length;
    if (n_ >= 32) flush();
  }
  uint8_t *finish() noexcept {
    put(0x7F, 7);
    while (n_ >= 8) byte();
    return at_;
  }

  /// Where the next byte goes. A few bits may not have been written yet.
  [[nodiscard]] uint8_t *position() const noexcept { return at_; }
  void move_to(uint8_t *at) noexcept { at_ = at; }

private:
  void flush() noexcept {
    const auto word = static_cast<uint32_t>(held_ >> (n_ - 32));
    if (((~word - 0x01010101U) & word & 0x80808080U) == 0) { // no byte is 0xFF
      const uint32_t big = std::endian::native == std::endian::little ? __builtin_bswap32(word) : word;
      std::memcpy(at_, &big, 4);
      at_ += 4;
      n_ -= 32;
      return;
    }
    while (n_ >= 8) byte();
  }
  void byte() noexcept {
    const auto b = static_cast<uint8_t>(held_ >> (n_ - 8));
    n_ -= 8;
    *at_++ = b;
    if (b == 0xFF) *at_++ = 0;
  }
  uint8_t *at_;
  uint64_t held_ = 0;
  uint32_t n_ = 0;
};

class Encoding {
public:
  Encoding(const Block &quant, const std::array<Code, 256> &dc, const std::array<Code, 256> &ac) noexcept : quant_(quant), dc_(dc), ac_(ac) {}

  void block(BitWriter &out, const uint8_t *pixels, std::size_t stride) noexcept {
    Block b;
    for (std::size_t y = 0; y < 8; ++y)
      for (std::size_t x = 0; x < 8; ++x) b[y][x] = static_cast<float>(pixels[y * stride + x]) - 128.0F;
    forward(b);
    transpose(b);
    forward(b); // the result is transposed, and so are quant_ and the order below
    std::array<int16_t, 64> v;
    uint64_t used = 0;
    for (std::size_t y = 0; y < 8; ++y) {
      for (std::size_t x = 0; x < 8; ++x) {
        const float f = b[y][x] * quant_[y][x];
        v[y * 8 + x] = static_cast<int16_t>(static_cast<int>(f + 16384.5F) - 16384);
      }
    }
    std::array<int16_t, 64> z;
    for (std::size_t i = 0; i < 64; ++i) z[i] = v[(kZigzag[i] % 8U) * 8U + kZigzag[i] / 8U];
    for (std::size_t i = 1; i < 64; ++i) used |= static_cast<uint64_t>(z[i] != 0) << i;

    const int diff = z[0] - std::exchange(last_, z[0]);
    const uint32_t n = size_of(diff);
    put(out, dc_[n], diff, n);
    std::size_t at = 0;
    while (used != 0) {
      const auto i = static_cast<std::size_t>(std::countr_zero(used));
      used &= used - 1;
      std::size_t zeros = i - at - 1;
      at = i;
      for (; zeros >= 16; zeros -= 16) out.put(ac_[0xF0].bits, ac_[0xF0].length);
      const uint32_t s = size_of(z[i]);
      put(out, ac_[zeros << 4U | s], z[i], s);
    }
    if (at != 63) out.put(ac_[0].bits, ac_[0].length);
  }

private:
  static uint32_t size_of(int v) noexcept { return static_cast<uint32_t>(std::bit_width(static_cast<uint32_t>(v < 0 ? -v : v))); }
  static void put(BitWriter &out, Code c, int v, uint32_t n) noexcept {
    const uint32_t bits = static_cast<uint32_t>(v < 0 ? v - 1 : v) & ((1U << n) - 1U);
    out.put(static_cast<uint32_t>(c.bits) << n | bits, c.length + n);
  }
  const Block &quant_;
  const std::array<Code, 256> &dc_;
  const std::array<Code, 256> &ac_;
  int last_ = 0;
};

constexpr auto kLumaDcCodes = codes_of(kLumaDc);
constexpr auto kLumaAcCodes = codes_of(kLumaAc);
constexpr auto kColourDcCodes = codes_of(kColourDc);
constexpr auto kColourAcCodes = codes_of(kColourAc);

void append(std::vector<uint8_t> &out, std::initializer_list<int> bytes) {
  for (const int b : bytes) out.push_back(static_cast<uint8_t>(b));
}

} // namespace

Result<void> encode_jpeg(const Frame &f, int quality, std::vector<uint8_t> &out) {
  if (!f || quality < 1 || quality > 100) return failed(std::errc::invalid_argument);
  if (f.pixels() == Pixels::Jpeg) {
    const auto p = f.plane();
    out.assign(p.data, p.data + p.row_bytes);
    return {};
  }
  const bool gray = f.pixels() == Pixels::Gray;
  const bool expand = !f.full_range && f.pixels() != Pixels::Rgb && f.pixels() != Pixels::Bgra;
  const std::size_t w = f.width();
  const std::size_t h = f.height();
  const std::size_t wide = (w + 15) / 16 * 16;

  out.clear();
  append(out, {0xFF, 0xD8, 0xFF, 0xE0, 0, 16, 'J', 'F', 'I', 'F', 0, 1, 1, 0, 0, 1, 0, 1, 0, 0});
  const int percent = quality < 50 ? 5000 / quality : 200 - 2 * quality;
  std::array<Block, 2> quant; // to multiply with
  for (std::size_t t = 0; t < (gray ? 1U : 2U); ++t) {
    append(out, {0xFF, 0xDB, 0, 67, static_cast<int>(t)});
    for (const uint8_t i : kZigzag) {
      const int q = std::clamp(((t == 0 ? kLumaQuant : kColourQuant)[i] * percent + 50) / 100, 1, 255);
      out.push_back(static_cast<uint8_t>(q));
      quant[t][i % 8U][i / 8U] = 1.0F / (static_cast<float>(q) * kScale[i / 8U] * kScale[i % 8U] * 8.0F);
    }
  }
  append(out, {0xFF, 0xC0, 0, gray ? 11 : 17, 8, static_cast<int>(h >> 8U), static_cast<int>(h & 255U), static_cast<int>(w >> 8U), static_cast<int>(w & 255U), gray ? 1 : 3});
  if (gray) append(out, {1, 0x11, 0});
  else append(out, {1, 0x22, 0, 2, 0x11, 1, 3, 0x11, 1});
  const auto table = [&](int id, const HuffmanSpec &s) {
    append(out, {0xFF, 0xC4, 0, 19 + s.size, id});
    out.insert(out.end(), s.counts.begin(), s.counts.end());
    out.insert(out.end(), s.symbols.begin(), s.symbols.begin() + s.size);
  };
  table(0x00, kLumaDc);
  table(0x10, kLumaAc);
  if (!gray) {
    table(0x01, kColourDc);
    table(0x11, kColourAc);
  }
  if (gray) append(out, {0xFF, 0xDA, 0, 8, 1, 1, 0, 0, 63, 0});
  else append(out, {0xFF, 0xDA, 0, 12, 3, 1, 0, 2, 0x11, 3, 0x11, 0, 63, 0});

  // 16 rows at a time, with the last pixel repeated to the right and below.
  std::vector<uint8_t> strip(wide * 16 + wide * 8);
  uint8_t *const luma = strip.data();
  uint8_t *const cb = luma + wide * 16;
  uint8_t *const cr = cb + wide * 4;
  const std::size_t half = (w + 1) / 2;
  const auto extend = [](uint8_t *row, std::size_t from, std::size_t to) { std::memset(row + from, row[from - 1], to - from); };
  const auto map = [](uint8_t *row, std::size_t n, const std::array<uint8_t, 256> &by) {
    for (std::size_t i = 0; i < n; ++i) row[i] = by[row[i]];
  };
  Encoding y_blocks(quant[0], kLumaDcCodes, kLumaAcCodes);
  Encoding cb_blocks(quant[1], kColourDcCodes, kColourAcCodes);
  Encoding cr_blocks(quant[1], kColourDcCodes, kColourAcCodes);

  // A block has at most 64 * (16 + 11) bits, and each byte may become two.
  const std::size_t most = wide / 16 * 6 * 64 * 27 / 8 * 2 + 64;
  const auto written = std::make_unique_for_overwrite<uint8_t[]>(most); // NOLINT(modernize-avoid-c-arrays)
  BitWriter bits(written.get());
  for (std::size_t top = 0; top < h; top += 16) {
    for (std::size_t r = 0; r < 16; r += 2) {
      uint8_t *y0 = luma + r * wide;
      uint8_t *b = cb + r / 2 * (wide / 2);
      uint8_t *c = cr + r / 2 * (wide / 2);
      if (top + r >= h) { // below
        std::memcpy(y0, y0 - wide, wide);
        std::memcpy(y0 + wide, y0 - wide, wide);
        if (!gray) {
          std::memcpy(b, b - wide / 2, wide / 2);
          std::memcpy(c, c - wide / 2, wide / 2);
        }
        continue;
      }
      detail::read_strip(f, static_cast<uint32_t>(top + r), y0, y0 + wide, gray ? nullptr : b, c);
      if (expand) {
        map(y0, w, detail::kExpand.y);
        map(y0 + wide, w, detail::kExpand.y);
        if (!gray) {
          map(b, half, detail::kExpand.c);
          map(c, half, detail::kExpand.c);
        }
      }
      extend(y0, w, wide);
      extend(y0 + wide, w, wide);
      if (!gray) {
        extend(b, half, wide / 2);
        extend(c, half, wide / 2);
      }
    }
    if (gray) { // blocks from left to right, then the next row of them
      for (std::size_t r = 0; r < 16 && top + r < h; r += 8)
        for (std::size_t x = 0; x < w; x += 8) y_blocks.block(bits, luma + r * wide + x, wide);
    } else {
      for (std::size_t x = 0; x < wide; x += 16) {
        for (const std::size_t r : {std::size_t{0}, std::size_t{8}})
          for (const std::size_t d : {std::size_t{0}, std::size_t{8}}) y_blocks.block(bits, luma + r * wide + x + d, wide);
        cb_blocks.block(bits, cb + x / 2, wide / 2);
        cr_blocks.block(bits, cr + x / 2, wide / 2);
      }
    }
    out.insert(out.end(), written.get(), bits.position());
    bits.move_to(written.get());
  }
  out.insert(out.end(), written.get(), bits.finish());
  append(out, {0xFF, 0xD9});
  return {};
}

// ─── Decoder ──────────────────────────────────────────────────────────────────

namespace {

class HuffmanDecoder {
public:
  /// False if there are more codes than fit.
  bool make(const HuffmanSpec &s) noexcept {
    fast_.fill(0);
    symbols_ = s.symbols;
    int32_t code = 0;
    int32_t k = 0;
    for (uint32_t length = 1; length <= 16; ++length) {
      const int32_t n = s.counts[length - 1];
      if (code + n > (1 << length)) return false;
      offset_[length] = k - code;
      for (int32_t i = 0; i < n; ++i, ++code, ++k) {
        if (length > kFast) continue;
        const auto first = static_cast<std::size_t>(code) << (kFast - length);
        std::fill_n(fast_.begin() + static_cast<std::ptrdiff_t>(first), std::size_t{1} << (kFast - length),
                    static_cast<uint16_t>(length << 8U | symbols_[static_cast<std::size_t>(k)]));
      }
      end_[length] = n == 0 ? -1 : code << (16 - length); // of 16 bits: those below have this length
      code <<= 1;
    }
    there_ = true;
    return true;
  }
  [[nodiscard]] bool there() const noexcept { return there_; }
  /// From the next 16 bits: how many of them it is, and the symbol. 0: there is no such code.
  [[nodiscard]] std::pair<uint32_t, uint8_t> find(uint32_t next) const noexcept {
    if (const uint16_t f = fast_[next >> (16 - kFast)]; f != 0) return {f >> 8U, static_cast<uint8_t>(f)};
    for (uint32_t length = kFast + 1; length <= 16; ++length)
      if (static_cast<int32_t>(next) < end_[length])
        return {length, symbols_[static_cast<std::size_t>(offset_[length] + static_cast<int32_t>(next >> (16 - length))) & 255U]};
    return {0, 0};
  }

private:
  static constexpr uint32_t kFast = 9;
  std::array<uint16_t, 1U << kFast> fast_{};
  std::array<uint8_t, 256> symbols_{};
  std::array<int32_t, 17> end_{};
  std::array<int32_t, 17> offset_{};
  bool there_ = false;
};

class BitReader {
public:
  explicit BitReader(Bytes data) noexcept : at_(data.data()), end_(data.data() + data.size()) {}
  /// At least 16 bits, with zeros after the end.
  void fill() noexcept {
    while (n_ <= 48) {
      uint64_t b = 0;
      if (at_ != end_ && (*at_ != 0xFF || (end_ - at_ > 1 && at_[1] == 0))) {
        b = *at_;
        at_ += b == 0xFF ? 2 : 1;
      } else {
        made_up_ += 8;
      }
      held_ |= b << (56 - n_);
      n_ += 8;
    }
  }
  [[nodiscard]] uint32_t peek16() const noexcept { return static_cast<uint32_t>(held_ >> 48U); }
  void skip(uint32_t n) noexcept {
    held_ <<= n;
    n_ -= n;
  }
  uint32_t take(uint32_t n) noexcept { // 1 to 16
    const auto v = static_cast<uint32_t>(held_ >> (64 - n));
    skip(n);
    return v;
  }
  /// Bits have been used that were not there.
  [[nodiscard]] bool past_end() const noexcept { return made_up_ > n_; }
  /// Go to the marker RSTn.
  bool restart(uint32_t n) noexcept {
    held_ = 0;
    n_ = made_up_ = 0;
    while (end_ - at_ >= 2 && (at_[0] != 0xFF || at_[1] == 0 || at_[1] == 0xFF)) ++at_;
    if (end_ - at_ < 2 || at_[1] != 0xD0 + n) return false;
    at_ += 2;
    return true;
  }

private:
  const uint8_t *at_;
  const uint8_t *end_;
  uint64_t held_ = 0;
  uint32_t n_ = 0;
  uint32_t made_up_ = 0;
};

struct Component {
  uint8_t id = 0;
  uint8_t across = 1; ///< Blocks in a unit.
  uint8_t down = 1;
  uint8_t quant = 0;
  uint8_t dc = 0;
  uint8_t ac = 0;
  int last = 0;
};

struct Header {
  uint32_t width = 0;
  uint32_t height = 0;
  std::size_t count = 0; ///< Components.
  std::array<Component, 3> parts{};
  std::array<Block, 4> quant{};
  std::array<bool, 4> has_quant{};
  std::array<HuffmanDecoder, 4> dc{};
  std::array<HuffmanDecoder, 4> ac{};
  uint32_t restart = 0;
  Bytes data{}; ///< The compressed pixels.
};

/// All before the pixels. With `size_only` it stops as soon as the size is known.
Result<void> parse(Bytes in, Header &h, bool size_only) {
  constexpr auto kBad = std::errc::bad_message;
  if (in.size() < 4 || in[0] != 0xFF || in[1] != 0xD8) return failed(std::errc::illegal_byte_sequence);
  in = in.subspan(2);
  for (;;) {
    if (in.size() < 4 || in[0] != 0xFF) return failed(kBad);
    const uint8_t marker = in[1];
    if (marker == 0xFF) { // these may be repeated
      in = in.subspan(1);
      continue;
    }
    const std::size_t length = std::size_t{in[2]} << 8U | in[3];
    if (length < 2 || in.size() < 2 + length) return failed(kBad);
    Bytes s = in.subspan(4, length - 2);
    in = in.subspan(2 + length);
    switch (marker) {
    case 0xDB:
      while (!s.empty()) {
        const std::size_t id = s[0] & 15U;
        const std::size_t size = (s[0] >> 4U) != 0 ? 2 : 1;
        if (id > 3 || s.size() < 1 + 64 * size) return failed(kBad);
        for (std::size_t i = 0; i < 64; ++i) {
          const uint32_t q = size == 1 ? s[1 + i] : static_cast<uint32_t>(s[1 + 2 * i] << 8U | s[2 + 2 * i]);
          const std::size_t row = kZigzag[i] / 8U;
          const std::size_t column = kZigzag[i] % 8U;
          h.quant[id][row][column] = static_cast<float>(q) * kScale[row] * kScale[column] / 8.0F;
        }
        h.has_quant[id] = true;
        s = s.subspan(1 + 64 * size);
      }
      break;
    case 0xC4:
      while (!s.empty() && !size_only) {
        if (s.size() < 17 || (s[0] & 0xE0U) != 0 || (s[0] & 15U) > 3) return failed(kBad);
        HuffmanSpec spec;
        std::copy_n(s.begin() + 1, 16, spec.counts.begin());
        for (const uint8_t n : spec.counts) spec.size += n;
        const auto size = static_cast<std::size_t>(spec.size);
        if (size > 256 || s.size() < 17 + size) return failed(kBad);
        std::copy_n(s.begin() + 17, size, spec.symbols.begin());
        if (!((s[0] & 0x10U) != 0 ? h.ac : h.dc)[s[0] & 15U].make(spec)) return failed(kBad);
        s = s.subspan(17 + size);
      }
      break;
    case 0xC0:
    case 0xC1: {
      if (h.count != 0 || s.size() < 6) return failed(kBad);
      if (s[0] != 8) return failed(std::errc::not_supported);
      h.height = static_cast<uint32_t>(s[1] << 8U | s[2]);
      h.width = static_cast<uint32_t>(s[3] << 8U | s[4]);
      const std::size_t n = s[5];
      if (n != 1 && n != 3) return failed(std::errc::not_supported);
      if (s.size() < 6 + 3 * n || !Format{.width = h.width, .height = h.height, .pixels = Pixels::Gray}.valid()) return failed(kBad);
      h.count = n;
      for (std::size_t i = 0; i < n; ++i) {
        Component &c = h.parts[i];
        c.id = s[6 + 3 * i];
        c.across = s[7 + 3 * i] >> 4U;
        c.down = s[7 + 3 * i] & 15U;
        c.quant = s[8 + 3 * i];
        if (c.quant > 3) return failed(kBad);
      }
      if (n == 1) h.parts[0].across = h.parts[0].down = 1; // of no meaning then
      const Component &y = h.parts[0];
      if (y.across == 0 || y.across > 2 || y.down == 0 || y.down > 2) return failed(std::errc::not_supported);
      for (std::size_t i = 1; i < n; ++i)
        if (h.parts[i].across != 1 || h.parts[i].down != 1) return failed(std::errc::not_supported);
      if (size_only) return {};
      break;
    }
    case 0xDD:
      if (s.size() < 2) return failed(kBad);
      h.restart = static_cast<uint32_t>(s[0] << 8U | s[1]);
      break;
    case 0xDA: {
      if (h.count == 0 || s.size() < 4 + 2 * h.count || s[0] != h.count) return failed(h.count == 0 ? kBad : std::errc::not_supported);
      for (std::size_t i = 0; i < h.count; ++i) {
        Component &c = h.parts[i];
        c.dc = s[2 + 2 * i] >> 4U;
        c.ac = s[2 + 2 * i] & 15U;
        if (s[1 + 2 * i] != c.id || c.dc > 3 || c.ac > 3 || !h.has_quant[c.quant]) return failed(kBad);
      }
      h.data = in;
      return {};
    }
    default:
      if (marker >= 0xC2 && marker <= 0xCF && marker != 0xC8 && marker != 0xCC) return failed(std::errc::not_supported); // progressive and others
      if (marker == 0xD8 || marker == 0xD9) return failed(kBad);
    }
  }
}

class Decoding {
public:
  Decoding(const Header &h, BitReader &bits) noexcept : h_(h), bits_(bits) {}

  /// One block to `out`. False if the data make no sense.
  bool block(Component &c, uint8_t *out, std::size_t stride) noexcept {
    const Block &quant = h_.quant[c.quant];
    Block b{};
    bits_.fill();
    const auto [length, size] = h_.dc[c.dc].find(bits_.peek16());
    if (length == 0 || size > 11) return false;
    bits_.skip(length);
    if (size != 0) c.last += value(size);
    c.last = std::clamp(c.last, -32768, 32767);
    b[0][0] = static_cast<float>(c.last) * quant[0][0];
    const HuffmanDecoder &ac = h_.ac[c.ac];
    bool flat = true;
    for (std::size_t i = 1; i < 64; ++i) {
      bits_.fill();
      const auto [n, symbol] = ac.find(bits_.peek16());
      if (n == 0) return false;
      bits_.skip(n);
      const uint32_t s = symbol & 15U;
      const std::size_t zeros = symbol >> 4U;
      if (s == 0) {
        if (zeros != 15) break;
        i += 15;
        continue;
      }
      i += zeros;
      if (i > 63) return false;
      const std::size_t at = kZigzag[i];
      b[at % 8][at / 8] = static_cast<float>(value(s)) * quant[at / 8][at % 8]; // transposed: that saves a transposition
      flat = false;
    }
    if (bits_.past_end()) return false;
    if (flat) {
      const uint8_t v = detail::clamp8(static_cast<int>(std::clamp(b[0][0], -1000.0F, 1000.0F) + 1128.5F) - 1000);
      for (std::size_t y = 0; y < 8; ++y) std::memset(out + y * stride, v, 8);
      return true;
    }
    backward(b);
    transpose(b);
    backward(b);
    for (std::size_t y = 0; y < 8; ++y)
      for (std::size_t x = 0; x < 8; ++x) out[y * stride + x] = static_cast<uint8_t>(std::clamp(b[y][x] + 128.5F, 0.0F, 255.0F));
    return true;
  }

private:
  int value(uint32_t size) noexcept {
    const auto v = static_cast<int>(bits_.take(size));
    return v < 1 << (size - 1) ? v - (1 << size) + 1 : v;
  }
  const Header &h_;
  BitReader &bits_;
};

} // namespace

Result<Format> jpeg_format(Bytes jpeg) {
  Header h;
  if (const auto r = parse(jpeg, h, true); !r) return std::unexpected(r.error());
  return Format{.width = h.width, .height = h.height, .pixels = h.count == 1 ? Pixels::Gray : Pixels::I420};
}

Result<void> decode_jpeg(Bytes jpeg, Frame &out) {
  Header h;
  if (const auto r = parse(jpeg, h, false); !r) return r;
  if (!out || out.format() != Format{.width = h.width, .height = h.height, .pixels = h.count == 1 ? Pixels::Gray : Pixels::I420})
    return failed(std::errc::invalid_argument);
  for (std::size_t i = 0; i < h.count; ++i) { // cameras leave out the tables that everybody knows
    Component &c = h.parts[i];
    if (!h.dc[c.dc].there()) (void)h.dc[c.dc].make(c.dc == 0 ? kLumaDc : kColourDc);
    if (!h.ac[c.ac].there()) (void)h.ac[c.ac].make(c.ac == 0 ? kLumaAc : kColourAc);
  }
  const std::size_t across = h.parts[0].across;
  const std::size_t down = h.parts[0].down;
  const std::size_t unit_w = 8 * across;
  const std::size_t unit_h = 8 * down;
  const std::size_t units = (h.width + unit_w - 1) / unit_w;
  const std::size_t wide = units * unit_w;
  const std::size_t colour_wide = units * 8;
  // One row of units.
  std::vector<uint8_t> strip(wide * unit_h + 2 * colour_wide * 8);
  uint8_t *const luma = strip.data();
  const std::array<uint8_t *, 2> colours{luma + wide * unit_h, luma + wide * unit_h + colour_wide * 8};

  BitReader bits(h.data);
  Decoding decoding(h, bits);
  uint32_t until_restart = h.restart;
  uint32_t restarts = 0;
  for (std::size_t top = 0; top < h.height; top += unit_h) {
    for (std::size_t u = 0; u < units; ++u) {
      if (h.restart != 0 && until_restart-- == 0) {
        if (!bits.restart(restarts++ % 8)) return failed(std::errc::bad_message);
        until_restart = h.restart - 1;
        for (Component &c : h.parts) c.last = 0;
      }
      for (std::size_t y = 0; y < down; ++y)
        for (std::size_t x = 0; x < across; ++x)
          if (!decoding.block(h.parts[0], luma + y * 8 * wide + u * unit_w + x * 8, wide)) return failed(std::errc::bad_message);
      for (std::size_t i = 1; i < h.count; ++i)
        if (!decoding.block(h.parts[i], colours[i - 1] + u * 8, colour_wide)) return failed(std::errc::bad_message);
    }
    const std::size_t rows = std::min<std::size_t>(unit_h, h.height - top);
    for (std::size_t y = 0; y < rows; ++y) std::memcpy(out.edit().row(top + y), luma + y * wide, h.width);
    for (std::size_t i = 1; i < h.count; ++i) {
      // To half the width and height, whatever it is now. `top` is a multiple of 8.
      const Plane to = out.edit(i);
      const uint8_t *from = colours[i - 1];
      for (std::size_t y = 0; y < (rows + 1) / 2; ++y) {
        uint8_t *o = to.row(top / 2 + y);
        const uint8_t *a = from + (down == 2 ? y : 2 * y) * colour_wide;
        const uint8_t *b = down == 2 ? a : from + std::min(2 * y + 1, rows - 1) * colour_wide;
        if (across == 2) {
          for (std::size_t x = 0; x < to.row_bytes; ++x) o[x] = static_cast<uint8_t>((a[x] + b[x] + 1) / 2);
        } else {
          for (std::size_t x = 0; x < to.row_bytes; ++x) {
            const std::size_t r = std::min<std::size_t>(2 * x + 1, h.width - 1);
            o[x] = static_cast<uint8_t>((a[2 * x] + a[r] + b[2 * x] + b[r] + 2) / 4);
          }
        }
      }
    }
  }
  out.full_range = true;
  return {};
}

} // namespace qbuem::video
