#include "strip.hpp"

#include <qbuem/core/error.hpp>
#include <qbuem/video/filter.hpp>
#include <qbuem/video/stream.hpp>

#include <cmath>
#include <utility>

namespace qbuem::video {

namespace {

using qbuem::detail::failed;
constexpr uint32_t half(uint32_t n) { return (n + 1) / 2; }
constexpr bool is_rgb(Pixels p) { return p == Pixels::Rgb || p == Pixels::Bgra; }

/// How a plane is made: so many bytes side by side belong to a pixel.
struct Layer {
  uint32_t width = 0;
  uint32_t height = 0;
  std::size_t channels = 1;
};
Layer layer_of(const Format &f, int plane) {
  if (plane == 0) return {.width = f.width, .height = f.height, .channels = f.pixels == Pixels::Rgb ? 3U : f.pixels == Pixels::Bgra ? 4U : 1U};
  return {.width = half(f.width), .height = half(f.height), .channels = f.pixels == Pixels::Nv12 ? 2U : 1U};
}

template <std::size_t N, typename F>
void with_channels_at(std::size_t n, F &f) {
  if (n == N) f.template operator()<N>();
}
/// Calls f<1>(), f<2>(), f<3>() or f<4>(), so that the compiler knows the number.
template <typename F>
void with_channels(std::size_t n, F f) {
  with_channels_at<1>(n, f);
  with_channels_at<2>(n, f);
  with_channels_at<3>(n, f);
  with_channels_at<4>(n, f);
}

/// Where the pixel `i` of `to` begins in a line of `from`.
std::vector<uint32_t> borders(uint32_t from, uint32_t to) {
  std::vector<uint32_t> b(std::size_t{to} + 1);
  for (std::size_t i = 0; i <= to; ++i) b[i] = static_cast<uint32_t>(i * from / to);
  return b;
}

/// To exactly half of both sides, which is what is wanted most often.
template <std::size_t N>
void halve(const uint8_t *__restrict a, const uint8_t *__restrict b, uint8_t *__restrict o, uint32_t w) noexcept {
  for (std::size_t x = 0; x < w; ++x)
    for (std::size_t c = 0; c < N; ++c)
      o[N * x + c] = static_cast<uint8_t>((a[2 * N * x + c] + a[2 * N * x + N + c] + b[2 * N * x + c] + b[2 * N * x + N + c] + 2) >> 2);
}

/// Both sides are smaller, or the same.
void shrink(const ConstPlane &in, const Layer &a, const Plane &out, const Layer &b) {
  if (a.width == 2 * b.width && a.height == 2 * b.height) {
    with_channels(a.channels, [&]<std::size_t N>() {
      for (uint32_t y = 0; y < b.height; ++y) halve<N>(in.row(2 * std::size_t{y}), in.row(2 * std::size_t{y} + 1), out.row(y), b.width);
    });
    return;
  }
  const auto xs = borders(a.width, b.width);
  const auto ys = borders(a.height, b.height);
  std::vector<uint32_t> sums(std::size_t{a.width} * a.channels);
  with_channels(a.channels, [&]<std::size_t N>() {
    for (uint32_t y = 0; y < b.height; ++y) {
      const uint32_t rows = ys[y + 1] - ys[y];
      const uint8_t *first = in.row(ys[y]);
      for (std::size_t x = 0; x < sums.size(); ++x) sums[x] = first[x];
      for (uint32_t r = 1; r < rows; ++r) {
        const uint8_t *row = in.row(ys[y] + r);
        for (std::size_t x = 0; x < sums.size(); ++x) sums[x] += row[x];
      }
      uint8_t *o = out.row(y);
      uint32_t columns = 0;
      float scale = 0;
      for (uint32_t x = 0; x < b.width; ++x) {
        const uint32_t n = xs[x + 1] - xs[x];
        if (n != columns) {
          columns = n;
          scale = 1.0F / static_cast<float>(n * rows);
        }
        for (std::size_t c = 0; c < N; ++c) {
          uint32_t s = 0;
          for (uint32_t i = xs[x]; i < xs[x + 1]; ++i) s += sums[i * N + c];
          o[x * N + c] = static_cast<uint8_t>(static_cast<float>(s) * scale + 0.5F);
        }
      }
    }
  });
}

void stretch(const ConstPlane &in, const Layer &a, const Plane &out, const Layer &b) {
  struct At {
    uint32_t first;
    uint32_t second;
    uint32_t part; ///< Of the second, of 256.
  };
  const auto places = [](uint32_t from, uint32_t to) {
    std::vector<At> all(to);
    for (uint32_t i = 0; i < to; ++i) {
      const double at = std::max(0.0, (i + 0.5) * from / to - 0.5);
      const auto n = std::min(static_cast<uint32_t>(at), from - 1);
      all[i] = {.first = n, .second = std::min(n + 1, from - 1), .part = static_cast<uint32_t>((at - n) * 256)};
    }
    return all;
  };
  const auto xs = places(a.width, b.width);
  const auto ys = places(a.height, b.height);
  with_channels(a.channels, [&]<std::size_t N>() {
    std::vector<uint32_t> line(std::size_t{a.width} * N);
    for (uint32_t y = 0; y < b.height; ++y) {
      const uint8_t *p = in.row(ys[y].first);
      const uint8_t *q = in.row(ys[y].second);
      const uint32_t part = ys[y].part;
      for (std::size_t x = 0; x < line.size(); ++x) line[x] = p[x] * (256 - part) + q[x] * part;
      uint8_t *o = out.row(y);
      for (uint32_t x = 0; x < b.width; ++x)
        for (std::size_t c = 0; c < N; ++c)
          o[x * N + c] = static_cast<uint8_t>((line[xs[x].first * N + c] * (256 - xs[x].part) + line[xs[x].second * N + c] * xs[x].part + 32768) >> 16U);
    }
  });
}

void copy(const Frame &in, Frame &out) {
  for (int i = 0; i < in.format().planes(); ++i) {
    const auto p = in.plane(static_cast<std::size_t>(i));
    const auto q = out.edit(static_cast<std::size_t>(i));
    for (uint32_t y = 0; y < p.rows; ++y) std::memcpy(q.row(y), p.row(y), p.row_bytes);
  }
}

} // namespace

// ─── Functions ────────────────────────────────────────────────────────────────

Result<void> convert(const Frame &in, Frame &out) {
  if (!in || !out || in.pixels() == Pixels::Jpeg || out.pixels() == Pixels::Jpeg || in.width() != out.width() || in.height() != out.height())
    return failed(std::errc::invalid_argument);
  const uint32_t w = in.width();
  const uint32_t h = in.height();
  if (in.pixels() == out.pixels()) {
    copy(in, out);
    out.full_range = in.full_range;
    return {};
  }
  if (is_rgb(in.pixels()) && is_rgb(out.pixels())) {
    const std::size_t from = in.pixels() == Pixels::Rgb ? 3 : 4;
    const std::size_t to = 7 - from;
    for (uint32_t y = 0; y < h; ++y) {
      const uint8_t *a = in.plane().row(y);
      uint8_t *b = out.edit().row(y);
      for (std::size_t x = 0; x < w; ++x) {
        b[x * to] = a[x * from + 2];
        b[x * to + 1] = a[x * from + 1];
        b[x * to + 2] = a[x * from];
        if (to == 4) b[x * 4 + 3] = 255;
      }
    }
    return {};
  }
  const bool full = in.full_range || is_rgb(in.pixels());
  std::vector<uint8_t> rows(std::size_t{2} * (w + 1) + std::size_t{2} * half(w));
  uint8_t *y0 = rows.data();
  uint8_t *y1 = y0 + w + 1;
  uint8_t *cb = y1 + w + 1;
  uint8_t *cr = cb + half(w);
  const bool colours = out.pixels() != Pixels::Gray;
  for (uint32_t y = 0; y < h; y += 2) {
    detail::read_strip(in, y, y0, y1, colours ? cb : nullptr, cr);
    detail::write_strip(out, y, y0, y1, cb, cr, full);
  }
  out.full_range = full;
  return {};
}

Result<void> resize(const Frame &in, Frame &out) {
  if (!in || !out || in.pixels() != out.pixels()) return failed(std::errc::invalid_argument);
  if (in.pixels() == Pixels::Yuyv || in.pixels() == Pixels::Jpeg) return failed(std::errc::not_supported);
  out.full_range = in.full_range;
  if (in.format() == out.format()) {
    copy(in, out);
    return {};
  }
  for (int i = 0; i < in.format().planes(); ++i) {
    const auto n = static_cast<std::size_t>(i);
    const Layer a = layer_of(in.format(), i);
    const Layer b = layer_of(out.format(), i);
    if (b.width <= a.width && b.height <= a.height) shrink(in.plane(n), a, out.edit(n), b);
    else stretch(in.plane(n), a, out.edit(n), b);
  }
  return {};
}

namespace {

/// Fills rectangles of a picture with a colour. Clipped.
class Brush {
public:
  Brush(Frame &frame, std::array<uint8_t, 3> rgb) : f_(frame), rgb_(rgb) {
    const int red = rgb[0];
    const int green = rgb[1];
    const int blue = rgb[2];
    double y = detail::luma(red, green, blue);
    double cb = (blue - y) * 0.564;
    double cr = (red - y) * 0.713;
    if (!f_.full_range) {
      y = 16 + y * 219 / 255;
      cb *= 224.0 / 255;
      cr *= 224.0 / 255;
    }
    yuv_ = {static_cast<uint8_t>(y), detail::clamp8(static_cast<int>(std::lround(128 + cb))), detail::clamp8(static_cast<int>(std::lround(128 + cr)))};
  }
  static Result<void> check(Frame &f) {
    if (!f.unique()) return failed(std::errc::operation_not_permitted);
    if (f.pixels() == Pixels::Yuyv || f.pixels() == Pixels::Jpeg) return failed(std::errc::not_supported);
    return {};
  }
  void fill(uint64_t x0, uint64_t y0, uint64_t x1, uint64_t y1) {
    x1 = std::min<uint64_t>(x1, f_.width());
    y1 = std::min<uint64_t>(y1, f_.height());
    if (x0 >= x1 || y0 >= y1) return;
    const Plane p = f_.edit();
    for (uint64_t y = y0; y < y1; ++y) {
      uint8_t *row = p.row(y);
      if (f_.pixels() == Pixels::Rgb) {
        for (uint64_t x = x0; x < x1; ++x) std::copy(rgb_.begin(), rgb_.end(), row + 3 * x);
      } else if (f_.pixels() == Pixels::Bgra) {
        const std::array<uint8_t, 4> bgra{rgb_[2], rgb_[1], rgb_[0], 255};
        for (uint64_t x = x0; x < x1; ++x) std::copy(bgra.begin(), bgra.end(), row + 4 * x);
      } else {
        std::memset(row + x0, yuv_[0], x1 - x0);
      }
    }
    if (f_.pixels() != Pixels::I420 && f_.pixels() != Pixels::Nv12) return;
    for (uint64_t y = y0 / 2; y < (y1 + 1) / 2; ++y) {
      for (uint64_t x = x0 / 2; x < (x1 + 1) / 2; ++x) {
        if (f_.pixels() == Pixels::Nv12) {
          f_.edit(1).row(y)[2 * x] = yuv_[1];
          f_.edit(1).row(y)[2 * x + 1] = yuv_[2];
        } else {
          f_.edit(1).row(y)[x] = yuv_[1];
          f_.edit(2).row(y)[x] = yuv_[2];
        }
      }
    }
  }

private:
  Frame &f_;
  std::array<uint8_t, 3> rgb_;
  std::array<uint8_t, 3> yuv_{};
};

// The letters from 32 to 126: five columns each, the lowest bit is the upper row.
constexpr std::size_t kLetters = 95;
constexpr std::array<uint8_t, 5 * kLetters> kFont{
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x5F, 0x00, 0x00, 0x00, 0x07, 0x00, 0x07, 0x00, 0x14, 0x7F, 0x14, 0x7F, 0x14,
    0x24, 0x2A, 0x7F, 0x2A, 0x12, 0x23, 0x13, 0x08, 0x64, 0x62, 0x36, 0x49, 0x55, 0x22, 0x50, 0x00, 0x05, 0x03, 0x00, 0x00,
    0x00, 0x1C, 0x22, 0x41, 0x00, 0x00, 0x41, 0x22, 0x1C, 0x00, 0x14, 0x08, 0x3E, 0x08, 0x14, 0x08, 0x08, 0x3E, 0x08, 0x08,
    0x00, 0x50, 0x30, 0x00, 0x00, 0x08, 0x08, 0x08, 0x08, 0x08, 0x00, 0x60, 0x60, 0x00, 0x00, 0x20, 0x10, 0x08, 0x04, 0x02,
    0x3E, 0x51, 0x49, 0x45, 0x3E, 0x00, 0x42, 0x7F, 0x40, 0x00, 0x42, 0x61, 0x51, 0x49, 0x46, 0x21, 0x41, 0x45, 0x4B, 0x31,
    0x18, 0x14, 0x12, 0x7F, 0x10, 0x27, 0x45, 0x45, 0x45, 0x39, 0x3C, 0x4A, 0x49, 0x49, 0x30, 0x01, 0x71, 0x09, 0x05, 0x03,
    0x36, 0x49, 0x49, 0x49, 0x36, 0x06, 0x49, 0x49, 0x29, 0x1E, 0x00, 0x36, 0x36, 0x00, 0x00, 0x00, 0x56, 0x36, 0x00, 0x00,
    0x08, 0x14, 0x22, 0x41, 0x00, 0x14, 0x14, 0x14, 0x14, 0x14, 0x00, 0x41, 0x22, 0x14, 0x08, 0x02, 0x01, 0x51, 0x09, 0x06,
    0x32, 0x49, 0x79, 0x41, 0x3E, 0x7E, 0x11, 0x11, 0x11, 0x7E, 0x7F, 0x49, 0x49, 0x49, 0x36, 0x3E, 0x41, 0x41, 0x41, 0x22,
    0x7F, 0x41, 0x41, 0x22, 0x1C, 0x7F, 0x49, 0x49, 0x49, 0x41, 0x7F, 0x09, 0x09, 0x09, 0x01, 0x3E, 0x41, 0x49, 0x49, 0x7A,
    0x7F, 0x08, 0x08, 0x08, 0x7F, 0x00, 0x41, 0x7F, 0x41, 0x00, 0x20, 0x40, 0x41, 0x3F, 0x01, 0x7F, 0x08, 0x14, 0x22, 0x41,
    0x7F, 0x40, 0x40, 0x40, 0x40, 0x7F, 0x02, 0x0C, 0x02, 0x7F, 0x7F, 0x04, 0x08, 0x10, 0x7F, 0x3E, 0x41, 0x41, 0x41, 0x3E,
    0x7F, 0x09, 0x09, 0x09, 0x06, 0x3E, 0x41, 0x51, 0x21, 0x5E, 0x7F, 0x09, 0x19, 0x29, 0x46, 0x46, 0x49, 0x49, 0x49, 0x31,
    0x01, 0x01, 0x7F, 0x01, 0x01, 0x3F, 0x40, 0x40, 0x40, 0x3F, 0x1F, 0x20, 0x40, 0x20, 0x1F, 0x3F, 0x40, 0x38, 0x40, 0x3F,
    0x63, 0x14, 0x08, 0x14, 0x63, 0x07, 0x08, 0x70, 0x08, 0x07, 0x61, 0x51, 0x49, 0x45, 0x43, 0x00, 0x7F, 0x41, 0x41, 0x00,
    0x02, 0x04, 0x08, 0x10, 0x20, 0x00, 0x41, 0x41, 0x7F, 0x00, 0x04, 0x02, 0x01, 0x02, 0x04, 0x40, 0x40, 0x40, 0x40, 0x40,
    0x00, 0x01, 0x02, 0x04, 0x00, 0x20, 0x54, 0x54, 0x54, 0x78, 0x7F, 0x48, 0x44, 0x44, 0x38, 0x38, 0x44, 0x44, 0x44, 0x20,
    0x38, 0x44, 0x44, 0x48, 0x7F, 0x38, 0x54, 0x54, 0x54, 0x18, 0x08, 0x7E, 0x09, 0x01, 0x02, 0x0C, 0x52, 0x52, 0x52, 0x3E,
    0x7F, 0x08, 0x04, 0x04, 0x78, 0x00, 0x44, 0x7D, 0x40, 0x00, 0x20, 0x40, 0x44, 0x3D, 0x00, 0x7F, 0x10, 0x28, 0x44, 0x00,
    0x00, 0x41, 0x7F, 0x40, 0x00, 0x7C, 0x04, 0x18, 0x04, 0x78, 0x7C, 0x08, 0x04, 0x04, 0x78, 0x38, 0x44, 0x44, 0x44, 0x38,
    0x7C, 0x14, 0x14, 0x14, 0x08, 0x08, 0x14, 0x14, 0x18, 0x7C, 0x7C, 0x08, 0x04, 0x04, 0x08, 0x48, 0x54, 0x54, 0x54, 0x20,
    0x04, 0x3F, 0x44, 0x40, 0x20, 0x3C, 0x40, 0x40, 0x20, 0x7C, 0x1C, 0x20, 0x40, 0x20, 0x1C, 0x3C, 0x40, 0x30, 0x40, 0x3C,
    0x44, 0x28, 0x10, 0x28, 0x44, 0x0C, 0x50, 0x50, 0x50, 0x3C, 0x44, 0x64, 0x54, 0x4C, 0x44, 0x00, 0x08, 0x36, 0x41, 0x00,
    0x00, 0x00, 0x7F, 0x00, 0x00, 0x00, 0x41, 0x36, 0x08, 0x00, 0x08, 0x04, 0x08, 0x10, 0x08,
};
constexpr std::array<uint8_t, 5> kUnknown{0x7F, 0x41, 0x41, 0x41, 0x7F};

} // namespace

Result<void> draw_rect(Frame &f, Rect r, std::array<uint8_t, 3> rgb, uint32_t thick) {
  if (const auto ok = Brush::check(f); !ok) return ok;
  Brush brush(f, rgb);
  const uint64_t x0 = r.x;
  const uint64_t y0 = r.y;
  const uint64_t x1 = x0 + r.width;
  const uint64_t y1 = y0 + r.height;
  const uint64_t across = std::min<uint64_t>(thick, r.width);
  const uint64_t down = std::min<uint64_t>(thick, r.height);
  brush.fill(x0, y0, x1, y0 + down);
  brush.fill(x0, y1 - down, x1, y1);
  brush.fill(x0, y0, x0 + across, y1);
  brush.fill(x1 - across, y0, x1, y1);
  return {};
}

Result<void> fill_rect(Frame &f, Rect r, std::array<uint8_t, 3> rgb) {
  if (const auto ok = Brush::check(f); !ok) return ok;
  Brush(f, rgb).fill(r.x, r.y, uint64_t{r.x} + r.width, uint64_t{r.y} + r.height);
  return {};
}

std::array<uint32_t, 2> text_size(std::string_view text, uint32_t size) noexcept {
  if (text.empty()) return {0, 0};
  std::size_t widest = 0;
  std::size_t lines = 0;
  for (std::size_t at = 0; at <= text.size(); ++lines) {
    const std::size_t end = std::min(text.find('\n', at), text.size());
    widest = std::max(widest, end - at);
    at = end + 1;
  }
  // A dot of space around, and between letters and lines.
  const auto dots = [size](std::size_t n) { return static_cast<uint32_t>(std::min<uint64_t>(uint64_t{n} * size, UINT32_MAX)); };
  return {dots(widest * 6 + 1), dots(lines * 8 + 1)};
}

Result<void> draw_text(Frame &f, uint32_t x, uint32_t y, std::string_view text, const TextStyle &style) {
  if (const auto ok = Brush::check(f); !ok) return ok;
  const uint64_t s = std::clamp(style.size, 1U, 1000U);
  const auto [width, height] = text_size(text, static_cast<uint32_t>(s));
  if (style.behind) Brush(f, *style.behind).fill(x, y, uint64_t{x} + width, uint64_t{y} + height);
  Brush brush(f, style.rgb);
  uint64_t left = x + s;
  uint64_t top = y + s;
  for (const char c : text) {
    if (c == '\n') {
      left = x + s;
      top += 8 * s;
      if (top >= f.height()) break;
      continue;
    }
    if (left < f.width()) {
      const auto n = static_cast<std::size_t>(static_cast<unsigned char>(c)) - 32;
      const uint8_t *columns = n < kLetters ? kFont.data() + 5 * n : kUnknown.data();
      // Rows of dots that are next to each other in one go.
      for (unsigned row = 0; row < 7; ++row) {
        for (unsigned i = 0; i < 5;) {
          if ((columns[i] >> row & 1U) == 0) {
            ++i;
            continue;
          }
          unsigned k = i;
          while (k < 5 && (columns[k] >> row & 1U) != 0) ++k;
          brush.fill(left + i * s, top + row * s, left + k * s, top + (row + 1) * s);
          i = k;
        }
      }
    }
    left += 6 * s;
  }
  return {};
}

// ─── Filters ──────────────────────────────────────────────────────────────────

Result<Frame> Filter::room(const Format &format, const Frame &like) {
  if (!pool_ || pool_->format() != format) {
    auto p = FramePool::make(format, kPictures);
    if (!p) return std::unexpected(p.error());
    pool_.emplace(std::move(*p));
  }
  Frame f = pool_->try_get();
  if (!f) return failed(std::errc::no_buffer_space);
  f.number = like.number;
  f.taken = like.taken;
  f.full_range = like.full_range;
  f.standby = like.standby;
  return f;
}

Result<Frame> Convert::operator()(Frame in) {
  if (!in) return failed(std::errc::invalid_argument);
  if (in.pixels() == to_) return in;
  if (in.pixels() == Pixels::Jpeg) {
    const std::span<const uint8_t> jpeg(in.plane().data, in.plane().row_bytes);
    const auto format = jpeg_format(jpeg);
    if (!format) return std::unexpected(format.error());
    // A second pool, because the result of this is changed again if something else is wanted.
    if (!decoded_ || decoded_->format() != *format) {
      auto p = FramePool::make(*format, kPictures);
      if (!p) return std::unexpected(p.error());
      decoded_.emplace(std::move(*p));
    }
    Frame f = decoded_->try_get();
    if (!f) return failed(std::errc::no_buffer_space);
    f.number = in.number;
    f.taken = in.taken;
    if (const auto r = decode_jpeg(jpeg, f); !r) return std::unexpected(r.error());
    if (f.pixels() == to_) return f;
    in = std::move(f);
  }
  auto out = room({.width = in.width(), .height = in.height(), .pixels = to_}, in);
  if (!out) return out;
  if (const auto r = convert(in, *out); !r) return std::unexpected(r.error());
  return out;
}

Result<Frame> Resize::operator()(Frame in) {
  if (!in) return failed(std::errc::invalid_argument);
  if (in.pixels() == Pixels::Yuyv || in.pixels() == Pixels::Jpeg) {
    auto p = planar_(std::move(in));
    if (!p) return p;
    in = std::move(*p);
  }
  if (in.width() == width_ && in.height() == height_) return in;
  auto out = room({.width = width_, .height = height_, .pixels = in.pixels()}, in);
  if (!out) return out;
  if (const auto r = resize(in, *out); !r) return std::unexpected(r.error());
  return out;
}

Flip::Flip(bool mirror, bool upside_down) {
  controls_.add({.name = "mirror", .kind = Control::Kind::Toggle, .preset = mirror ? 1.0 : 0.0}, mirror_)
      .add({.name = "upside_down", .kind = Control::Kind::Toggle, .preset = upside_down ? 1.0 : 0.0}, upside_down_);
}

Result<Frame> Flip::operator()(Frame in) {
  const bool mirror = mirror_.load(std::memory_order_relaxed) != 0;
  const bool upside_down = upside_down_.load(std::memory_order_relaxed) != 0;
  if (!in) return failed(std::errc::invalid_argument);
  if (!mirror && !upside_down) return in;
  if (in.pixels() == Pixels::Yuyv || in.pixels() == Pixels::Jpeg) {
    auto p = planar_(std::move(in));
    if (!p) return p;
    in = std::move(*p);
  }
  auto out = room(in.format(), in);
  if (!out) return out;
  for (int i = 0; i < in.format().planes(); ++i) {
    const Layer l = layer_of(in.format(), i);
    const auto from = in.plane(static_cast<std::size_t>(i));
    const auto to = out->edit(static_cast<std::size_t>(i));
    with_channels(l.channels, [&]<std::size_t N>() {
      for (uint32_t y = 0; y < l.height; ++y) {
        const uint8_t *a = from.row(upside_down ? l.height - 1 - y : y);
        uint8_t *b = to.row(y);
        if (!mirror) {
          std::memcpy(b, a, from.row_bytes);
          continue;
        }
        for (std::size_t x = 0; x < l.width; ++x)
          for (std::size_t c = 0; c < N; ++c) b[x * N + c] = a[(l.width - 1 - x) * N + c];
      }
    });
  }
  return out;
}

Adjust::Adjust() {
  controls_.add({.name = "brightness", .min = -1, .max = 1, .preset = 0}, brightness_)
      .add({.name = "contrast", .min = 0, .max = 4, .preset = 1}, contrast_)
      .add({.name = "gamma", .min = 0.1, .max = 10, .preset = 1}, gamma_)
      .add({.name = "saturation", .min = 0, .max = 4, .preset = 1}, saturation_);
}

void Adjust::prepare(const Frame &like, const std::array<double, 4> &wanted) {
  const bool full = like.full_range || is_rgb(like.pixels());
  if (made_ && made_for_ == wanted && made_full_ == full) return;
  made_ = true;
  made_for_ = wanted;
  made_full_ = full;
  const double black = full ? 0 : 16;
  const double range = full ? 255 : 219;
  for (std::size_t i = 0; i < 256; ++i) {
    const double v = std::clamp((static_cast<double>(i) - black) / range, 0.0, 1.0);
    const double light = std::clamp((std::pow(v, 1 / wanted[2]) - 0.5) * wanted[1] + 0.5 + wanted[0], 0.0, 1.0);
    light_[i] = static_cast<uint8_t>(std::lround(black + light * range));
    colour_[i] = static_cast<uint8_t>(std::lround(std::clamp((static_cast<double>(i) - 128) * wanted[3] + 128, full ? 0.0 : 16.0, full ? 255.0 : 240.0)));
  }
}

Result<Frame> Adjust::operator()(Frame in) {
  if (!in) return failed(std::errc::invalid_argument);
  if (in.pixels() == Pixels::Jpeg) return failed(std::errc::not_supported);
  const std::array<double, 4> wanted{brightness_.load(std::memory_order_relaxed), contrast_.load(std::memory_order_relaxed),
                                     gamma_.load(std::memory_order_relaxed), saturation_.load(std::memory_order_relaxed)};
  if (wanted == std::array<double, 4>{0, 1, 1, 1}) return in;
  prepare(in, wanted);
  Frame out;
  if (in.unique()) {
    out = in;
  } else {
    auto r = room(in.format(), in);
    if (!r) return r;
    out = std::move(*r);
  }
  for (int i = 0; i < in.format().planes(); ++i) {
    const auto from = in.plane(static_cast<std::size_t>(i));
    const auto to = out.edit(static_cast<std::size_t>(i));
    for (uint32_t y = 0; y < from.rows; ++y) {
      const uint8_t *a = from.row(y);
      uint8_t *b = to.row(y);
      if (in.pixels() == Pixels::Yuyv) {
        for (std::size_t x = 0; x < from.row_bytes; x += 2) {
          b[x] = light_[a[x]];
          b[x + 1] = colour_[a[x + 1]];
        }
      } else {
        const auto &table = i == 0 ? light_ : colour_;
        for (std::size_t x = 0; x < from.row_bytes; ++x) b[x] = table[a[x]];
        if (in.pixels() == Pixels::Bgra)
          for (std::size_t x = 3; x < from.row_bytes; x += 4) b[x] = 255;
      }
    }
  }
  return out;
}

Blur::Blur(int radius) {
  controls_.add({.name = "radius", .kind = Control::Kind::Integer, .min = 0, .max = 32, .preset = static_cast<double>(std::clamp(radius, 0, 32))}, radius_);
}

Result<Frame> Blur::operator()(Frame in) {
  const auto radius = static_cast<int>(radius_.load(std::memory_order_relaxed));
  if (!in) return failed(std::errc::invalid_argument);
  if (radius == 0) return in;
  if (in.pixels() == Pixels::Yuyv || in.pixels() == Pixels::Jpeg) {
    auto p = planar_(std::move(in));
    if (!p) return p;
    in = std::move(*p);
  }
  auto out = room(in.format(), in);
  if (!out) return out;
  for (int i = 1; i < in.format().planes(); ++i) {
    const auto from = in.plane(static_cast<std::size_t>(i));
    const auto to = out->edit(static_cast<std::size_t>(i));
    for (uint32_t y = 0; y < from.rows; ++y) std::memcpy(to.row(y), from.row(y), from.row_bytes);
  }
  const Layer l = layer_of(in.format(), 0);
  const auto from = in.plane();
  const auto to = out->edit();
  const auto w = static_cast<int>(l.width);
  const auto h = static_cast<int>(l.height);
  const int side = 2 * radius + 1;
  const float scale = 1.0F / static_cast<float>(side * side);
  // Sums of the columns: a row comes in below, and one goes out above. At the border its pixels are repeated.
  sums_.assign(static_cast<std::size_t>(w) * l.channels, 0);
  const auto row = [&](int y) { return from.row(static_cast<std::size_t>(std::clamp(y, 0, h - 1))); };
  for (int y = -radius; y <= radius; ++y) {
    const uint8_t *a = row(y);
    for (std::size_t x = 0; x < sums_.size(); ++x) sums_[x] += a[x];
  }
  with_channels(l.channels, [&]<std::size_t N>() {
    for (int y = 0; y < h; ++y) {
      uint8_t *b = to.row(static_cast<std::size_t>(y));
      for (std::size_t c = 0; c < N; ++c) {
        const auto at = [&](int x) { return sums_[static_cast<std::size_t>(std::clamp(x, 0, w - 1)) * N + c]; };
        uint32_t s = 0;
        for (int x = -radius; x <= radius; ++x) s += at(x);
        for (int x = 0; x < w; ++x) {
          b[static_cast<std::size_t>(x) * N + c] = static_cast<uint8_t>(static_cast<float>(s) * scale + 0.5F);
          s += at(x + radius + 1) - at(x - radius);
        }
      }
      const uint8_t *come = row(y + radius + 1);
      const uint8_t *go = row(y - radius);
      for (std::size_t x = 0; x < sums_.size(); ++x) sums_[x] += static_cast<uint32_t>(come[x]) - go[x];
    }
  });
  return out;
}

// ─── Chain ────────────────────────────────────────────────────────────────────

namespace {
/// Passes on to a filter's own controls, with `on` before them.
Controls &both(ControlSet &out, Controls *inner) {
  if (inner == nullptr) return out;
  for (Control &c : inner->list()) {
    const std::string name = c.name;
    const bool read_only = c.read_only;
    auto get = [inner, name] { return inner->get(name); };
    if (read_only) out.add(std::move(c), std::move(get));
    else out.add(std::move(c), std::move(get), [inner, name](double v) { return inner->set(name, v); });
  }
  return out;
}
} // namespace

Chain &Chain::add(std::string name, std::unique_ptr<Filter> filter) {
  Link l{.filter = std::move(filter), .on = std::make_unique<std::atomic<double>>(1), .controls = std::make_unique<ControlSet>()};
  l.controls->add({.name = "on", .kind = Control::Kind::Toggle, .preset = 1}, *l.on);
  panel_.add(std::move(name), both(*l.controls, l.filter->controls()));
  links_.push_back(std::move(l));
  return *this;
}

Result<Frame> Chain::operator()(Frame in) {
  for (const Link &l : links_) {
    if (l.on->load(std::memory_order_relaxed) == 0) continue;
    auto r = (*l.filter)(std::move(in));
    if (!r) return r;
    in = std::move(*r);
  }
  return in;
}

// ─── ToTensor ─────────────────────────────────────────────────────────────────

ToTensor::ToTensor(const TensorOptions &o) : options_(o), convert_(o.gray ? Pixels::Gray : Pixels::Rgb) {
  for (std::size_t c = 0; c < 3; ++c)
    for (std::size_t i = 0; i < 256; ++i) {
      table_[c][i] = (static_cast<float>(i) / 255.0F - o.mean[c]) / o.deviation[c];
      bytes_[c][i] = static_cast<uint8_t>(i);
    }
}

std::size_t ToTensor::size() const noexcept { return std::size_t{options_.width} * options_.height * (options_.gray ? 1 : 3); }

Rect ToTensor::place(const Format &in) const noexcept {
  Rect r{.width = options_.width, .height = options_.height};
  if (!options_.keep_shape || in.width == 0 || in.height == 0) return r;
  if (uint64_t{in.width} * r.height > uint64_t{in.height} * r.width) r.height = std::max<uint32_t>(1, static_cast<uint32_t>(uint64_t{in.height} * r.width / in.width));
  else r.width = std::max<uint32_t>(1, static_cast<uint32_t>(uint64_t{in.width} * r.height / in.height));
  r.x = (options_.width - r.width) / 2;
  r.y = (options_.height - r.height) / 2;
  return r;
}
Rect ToTensor::back(const Format &in, double x, double y, double width, double height) const noexcept {
  const Rect p = place(in);
  const auto turn = [](double v, uint32_t all, uint32_t begin, uint32_t size, uint32_t to) {
    const double at = (v * all - begin) / size * to;
    return at > 0 ? std::min(at, static_cast<double>(to)) : 0.0; // also if it is no number
  };
  const double x0 = turn(x, options_.width, p.x, p.width, in.width);
  const double y0 = turn(y, options_.height, p.y, p.height, in.height);
  const double x1 = turn(x + width, options_.width, p.x, p.width, in.width);
  const double y1 = turn(y + height, options_.height, p.y, p.height, in.height);
  return {.x = static_cast<uint32_t>(x0), .y = static_cast<uint32_t>(y0), .width = static_cast<uint32_t>(std::max(0.0, x1 - x0)), .height = static_cast<uint32_t>(std::max(0.0, y1 - y0))};
}

Result<void> ToTensor::operator()(const Frame &in, std::span<float> out) {
  if (out.size() != size()) return failed(std::errc::invalid_argument);
  return fill(in, out, options_.gray ? 1 : 3, table_);
}
Result<void> ToTensor::operator()(const Frame &in, std::span<uint8_t> out) {
  const std::size_t four = std::size_t{options_.width} * options_.height * 4;
  if (!options_.gray && out.size() == four) return fill(in, out, 4, bytes_);
  if (out.size() != size()) return failed(std::errc::invalid_argument);
  return fill(in, out, options_.gray ? 1 : 3, bytes_);
}

template <typename T>
Result<void> ToTensor::fill(const Frame &in, std::span<T> out, std::size_t channels, const std::array<std::array<T, 256>, 3> &table) {
  if (!in) return failed(std::errc::invalid_argument);
  if (const Rect p = place(in.format()); !resize_ || p != place_) {
    resize_.emplace(p.width, p.height);
    place_ = p;
  }
  auto f = (*resize_)(in);
  if (f) f = convert_(std::move(*f));
  if (!f) return std::unexpected(f.error());
  const std::size_t w = options_.width;
  const std::size_t all = w * options_.height;
  const bool planar = (options_.planar && channels == 3) || channels == 1;
  const auto p = f->plane();
  if (place_.width != options_.width || place_.height != options_.height) {
    constexpr std::size_t kGray = 114; // what networks are trained with
    if (planar)
      for (std::size_t c = 0; c < channels; ++c) std::ranges::fill(out.subspan(c * all, all), table[c][kGray]);
    else
      for (std::size_t i = 0; i < out.size(); ++i) out[i] = table[std::min<std::size_t>(i % channels, 2)][kGray];
  }
  // Gray may be from 16 to 235 still.
  const bool expand = options_.gray && !f->full_range;
  for (uint32_t y = 0; y < p.rows; ++y) {
    const uint8_t *a = p.row(y);
    const std::size_t first = (y + place_.y) * w + place_.x;
    if (options_.gray) {
      for (std::size_t x = 0; x < place_.width; ++x) out[first + x] = table[0][expand ? detail::kExpand.y[a[x]] : a[x]];
      continue;
    }
    for (std::size_t c = 0; c < 3; ++c) {
      const std::size_t from = options_.bgr ? 2 - c : c;
      const auto &values = table[from]; // mean and deviation are those of the colour, wherever it goes
      T *b = out.data() + (planar ? c * all + first : first * channels + c);
      if (planar)
        for (std::size_t x = 0; x < place_.width; ++x) b[x] = values[a[3 * x + from]];
      else
        for (std::size_t x = 0; x < place_.width; ++x) b[channels * x] = values[a[3 * x + from]];
    }
    if (channels == 4)
      for (std::size_t x = 0; x < place_.width; ++x) out[(first + x) * 4 + 3] = T{255};
  }
  return {};
}

// ─── Motion ───────────────────────────────────────────────────────────────────

Motion::Motion() {
  controls_.add({.name = "threshold", .min = 0.005, .max = 1, .preset = 0.08}, threshold_)
      .add({.name = "memory", .min = 0, .max = 0.99, .preset = 0.5}, memory_);
}

Result<Motion::Seen> Motion::operator()(const Frame &in) {
  if (!in) return failed(std::errc::invalid_argument);
  if (in.pixels() == Pixels::Jpeg) return failed(std::errc::not_supported);
  if (in.standby) return Seen{};
  // The mean brightness of spots of 8 x 8 pixels: one pixel says little, because of the noise.
  constexpr uint32_t kSpot = 8;
  const uint32_t w = std::max(in.width() / kSpot, 1U);
  const uint32_t h = std::max(in.height() / kSpot, 1U);
  spots_.assign(std::size_t{w} * h, 0);
  const auto p = in.plane();
  const std::size_t step = p.row_bytes / in.width();
  const std::size_t from = is_rgb(in.pixels()) ? 1 : 0; // green is most of what the eye sees
  const uint32_t across = std::min(kSpot, in.width());
  const uint32_t down = std::min(kSpot, in.height());
  for (uint32_t y = 0; y < h * down; ++y) {
    const uint8_t *row = p.row(y) + from;
    float *out = spots_.data() + std::size_t{y / down} * w;
    for (uint32_t x = 0; x < w; ++x) {
      uint32_t s = 0;
      for (uint32_t i = 0; i < across; ++i) s += row[(x * across + i) * step];
      out[x] += static_cast<float>(s);
    }
  }
  const bool first = of_ != in.format();
  of_ = in.format();
  if (first) {
    background_ = spots_;
    return Seen{};
  }
  const auto limit = static_cast<float>(threshold_.load(std::memory_order_relaxed) * 255 * across * down);
  const auto keep = static_cast<float>(memory_.load(std::memory_order_relaxed));
  uint32_t n = 0;
  uint32_t x0 = w;
  uint32_t y0 = h;
  uint32_t x1 = 0;
  uint32_t y1 = 0;
  for (uint32_t y = 0; y < h; ++y) {
    for (uint32_t x = 0; x < w; ++x) {
      const std::size_t i = std::size_t{y} * w + x;
      if (std::abs(spots_[i] - background_[i]) > limit) {
        ++n;
        x0 = std::min(x0, x);
        x1 = std::max(x1, x + 1);
        y0 = std::min(y0, y);
        y1 = y + 1;
      }
      background_[i] = keep * background_[i] + (1 - keep) * spots_[i];
    }
  }
  if (n == 0) return Seen{};
  return Seen{.share = static_cast<double>(n) / (w * h), .where = {.x = x0 * across, .y = y0 * down, .width = (x1 - x0) * across, .height = (y1 - y0) * down}};
}

} // namespace qbuem::video
