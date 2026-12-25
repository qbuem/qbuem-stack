#pragma once

#include <qbuem/video/frame.hpp>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>

namespace qbuem::video::detail {

inline uint8_t clamp8(int v) noexcept { return static_cast<uint8_t>(std::clamp(v, 0, 255)); }

/// BT.601, values from 0 to 255.
inline uint8_t luma(int r, int g, int b) noexcept { return static_cast<uint8_t>((19595 * r + 38470 * g + 7471 * b + 32768) >> 16); }

// The compiler makes vectors of these loops, as long as it knows that what they write is not what they read.

template <std::size_t N, std::size_t R, std::size_t B>
void read_rgb(uint32_t w, const uint8_t *__restrict a, const uint8_t *__restrict b, uint8_t *__restrict y0, uint8_t *__restrict y1,
              uint8_t *__restrict cb, uint8_t *__restrict cr) noexcept {
  for (std::size_t x = 0; x < w; ++x) y0[x] = luma(a[N * x + R], a[N * x + 1], a[N * x + B]);
  for (std::size_t x = 0; x < w; ++x) y1[x] = luma(b[N * x + R], b[N * x + 1], b[N * x + B]);
  if (cb == nullptr) return;
  const auto blue_of = [](int red, int green, int blue) { return clamp8(((-11059 * red - 21709 * green + 32768 * blue + (1 << 17)) >> 18) + 128); };
  const auto red_of = [](int red, int green, int blue) { return clamp8(((32768 * red - 27439 * green - 5329 * blue + (1 << 17)) >> 18) + 128); };
  for (std::size_t x = 0; x < w / 2; ++x) {
    const std::size_t i = 2 * N * x;
    const int red = a[i + R] + a[i + N + R] + b[i + R] + b[i + N + R];
    const int green = a[i + 1] + a[i + N + 1] + b[i + 1] + b[i + N + 1];
    const int blue = a[i + B] + a[i + N + B] + b[i + B] + b[i + N + B];
    cb[x] = blue_of(red, green, blue);
    cr[x] = red_of(red, green, blue);
  }
  if (w % 2 == 0) return;
  const std::size_t i = N * (w - 1);
  const int red = 2 * (a[i + R] + b[i + R]);
  const int green = 2 * (a[i + 1] + b[i + 1]);
  const int blue = 2 * (a[i + B] + b[i + B]);
  cb[w / 2] = blue_of(red, green, blue);
  cr[w / 2] = red_of(red, green, blue);
}

/// What the brightness and the two colours add to red, green and blue, as numbers of 16 bits after the point.
struct ToRgb {
  int scale;
  int black;
  int rv;
  int gu;
  int gv;
  int bu;
};
inline constexpr ToRgb kFull{.scale = 65536, .black = 0, .rv = 91881, .gu = -22554, .gv = -46802, .bu = 116130};
inline constexpr ToRgb kVideo{.scale = 76309, .black = 16, .rv = 104597, .gu = -25675, .gv = -53279, .bu = 132201};

template <std::size_t N, std::size_t R, std::size_t B>
void write_rgb(uint32_t w, uint8_t *__restrict out, const uint8_t *__restrict in, const uint8_t *__restrict cb, const uint8_t *__restrict cr, ToRgb by) noexcept {
  constexpr std::size_t kPart = 64; // so many at a time, with what the colours add in between
  std::array<int, kPart> red;
  std::array<int, kPart> green;
  std::array<int, kPart> blue;
  for (std::size_t from = 0; from < w; from += kPart) {
    const std::size_t n = std::min<std::size_t>(kPart, w - from);
    for (std::size_t c = 0; c < (n + 1) / 2; ++c) {
      const int u = cb[from / 2 + c] - 128;
      const int v = cr[from / 2 + c] - 128;
      red[2 * c] = red[2 * c + 1] = by.rv * v;
      green[2 * c] = green[2 * c + 1] = by.gu * u + by.gv * v;
      blue[2 * c] = blue[2 * c + 1] = by.bu * u;
    }
    uint8_t *__restrict o = out + N * from;
    const uint8_t *__restrict y = in + from;
    for (std::size_t x = 0; x < n; ++x) {
      const int l = (y[x] - by.black) * by.scale + 32768;
      o[N * x + R] = clamp8((l + red[x]) >> 16);
      o[N * x + 1] = clamp8((l + green[x]) >> 16);
      o[N * x + B] = clamp8((l + blue[x]) >> 16);
      if constexpr (N == 4) o[N * x + 3] = 255;
    }
  }
}

/// Rows y and y + 1 as Y, and their colours at half the width and height. `y` is even. The second row is the first again
/// at the lower end of an odd height. cb and cr may be null.
inline void read_strip(const Frame &f, uint32_t y, uint8_t *y0, uint8_t *y1, uint8_t *cb, uint8_t *cr) noexcept {
  const uint32_t w = f.width();
  const uint32_t half = (w + 1) / 2;
  const uint32_t next = std::min(y + 1, f.height() - 1);
  const auto p = f.plane();
  const uint8_t *a = p.row(y);
  const uint8_t *b = p.row(next);
  switch (f.pixels()) {
  case Pixels::Gray:
  case Pixels::I420:
  case Pixels::Nv12:
    std::memcpy(y0, a, w);
    std::memcpy(y1, b, w);
    if (cb == nullptr) return;
    if (f.pixels() == Pixels::Gray) {
      std::memset(cb, 128, half);
      std::memset(cr, 128, half);
    } else if (f.pixels() == Pixels::I420) {
      std::memcpy(cb, f.plane(1).row(y / 2), half);
      std::memcpy(cr, f.plane(2).row(y / 2), half);
    } else {
      const uint8_t *c = f.plane(1).row(y / 2);
      for (uint32_t x = 0; x < half; ++x) {
        cb[x] = c[2 * x];
        cr[x] = c[2 * x + 1];
      }
    }
    return;
  case Pixels::Yuyv:
    for (uint32_t x = 0; x < w; ++x) y0[x] = a[2 * x];
    for (uint32_t x = 0; x < w; ++x) y1[x] = b[2 * x];
    if (cb == nullptr) return;
    for (uint32_t x = 0; x < half; ++x) {
      cb[x] = static_cast<uint8_t>((a[4 * x + 1] + b[4 * x + 1] + 1) / 2);
      cr[x] = static_cast<uint8_t>((a[4 * x + 3] + b[4 * x + 3] + 1) / 2);
    }
    return;
  case Pixels::Rgb:
  case Pixels::Bgra: break;
  case Pixels::Jpeg: return;
  }
  if (f.pixels() == Pixels::Rgb) read_rgb<3, 0, 2>(w, a, b, y0, y1, cb, cr);
  else read_rgb<4, 2, 0>(w, a, b, y0, y1, cb, cr);
}

/// The other way, for all but Jpeg. `full` tells what the values mean.
inline void write_strip(Frame &f, uint32_t y, const uint8_t *y0, const uint8_t *y1, const uint8_t *cb, const uint8_t *cr, bool full) noexcept {
  const uint32_t w = f.width();
  const uint32_t half = (w + 1) / 2;
  const bool two = y + 1 < f.height();
  const auto p = f.edit();
  switch (f.pixels()) {
  case Pixels::Gray:
  case Pixels::I420:
  case Pixels::Nv12:
    std::memcpy(p.row(y), y0, w);
    if (two) std::memcpy(p.row(y + 1), y1, w);
    if (f.pixels() == Pixels::I420) {
      std::memcpy(f.edit(1).row(y / 2), cb, half);
      std::memcpy(f.edit(2).row(y / 2), cr, half);
    } else if (f.pixels() == Pixels::Nv12) {
      uint8_t *c = f.edit(1).row(y / 2);
      for (uint32_t x = 0; x < half; ++x) {
        c[2 * x] = cb[x];
        c[2 * x + 1] = cr[x];
      }
    }
    return;
  case Pixels::Yuyv:
    for (uint32_t r = 0; r < (two ? 2U : 1U); ++r) {
      uint8_t *out = p.row(y + r);
      const uint8_t *in = r == 0 ? y0 : y1;
      for (uint32_t x = 0; x < half; ++x) {
        out[4 * x] = in[2 * x];
        out[4 * x + 1] = cb[x];
        out[4 * x + 2] = in[2 * x + 1];
        out[4 * x + 3] = cr[x];
      }
    }
    return;
  case Pixels::Rgb:
  case Pixels::Bgra: break;
  case Pixels::Jpeg: return;
  }
  const ToRgb by = full ? kFull : kVideo;
  for (uint32_t r = 0; r < (two ? 2U : 1U); ++r) {
    if (f.pixels() == Pixels::Rgb) write_rgb<3, 0, 2>(w, p.row(y + r), r == 0 ? y0 : y1, cb, cr, by);
    else write_rgb<4, 2, 0>(w, p.row(y + r), r == 0 ? y0 : y1, cb, cr, by);
  }
}

/// From 16..235 and 16..240 to 0..255.
struct Expand {
  std::array<uint8_t, 256> y{};
  std::array<uint8_t, 256> c{};
  constexpr Expand() noexcept {
    for (int i = 0; i < 256; ++i) {
      y[static_cast<std::size_t>(i)] = static_cast<uint8_t>(std::clamp(((i - 16) * 255 * 2 + 219) / (2 * 219), 0, 255));
      const int d = (i - 128) * 255;
      c[static_cast<std::size_t>(i)] = static_cast<uint8_t>(std::clamp(128 + (d + (d < 0 ? -112 : 112)) / 224, 0, 255));
    }
  }
};
inline constexpr Expand kExpand;

} // namespace qbuem::video::detail
