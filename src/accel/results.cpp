#include <qbuem/accel/results.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <numeric>

namespace qbuem::accel {
namespace {

std::unexpected<std::error_code> wrong() { return std::unexpected(std::make_error_code(std::errc::invalid_argument)); }

bool is_sound(const Box &b) noexcept {
  return std::isfinite(b.x) && std::isfinite(b.y) && std::isfinite(b.width) && std::isfinite(b.height) && b.width > 0 && b.height > 0 && std::isfinite(b.score);
}

/// The best class of a box: `n` scores, each `step` after the last.
Class best_of(const float *scores, std::size_t n, std::size_t step) noexcept {
  Class c{.label = 0, .score = -1};
  for (std::size_t i = 0; i < n; ++i)
    if (scores[i * step] > c.score) c = {.label = i, .score = scores[i * step]};
  return c;
}

// Without branches, so that the compiler computes several at once. All of both is computed, and one of it taken.
float wide(uint16_t h) noexcept {
  const uint32_t sign = (h & 0x8000U) << 16U;
  const uint32_t rest = (h & 0x7FFFU) << 13U;
  const uint32_t exponent = rest & 0x0F800000U;
  const uint32_t usual = rest + 0x38000000U + (exponent == 0x0F800000U ? 0x38000000U : 0U); // the largest: infinite, or no number
  const float small = std::bit_cast<float>(rest + 0x38800000U) - std::bit_cast<float>(0x38800000U);
  return std::bit_cast<float>(sign | (exponent == 0 ? std::bit_cast<uint32_t>(small) : usual));
}
uint16_t half(float f) noexcept {
  const auto bits = std::bit_cast<uint32_t>(f);
  const uint32_t sign = bits & 0x80000000U;
  const uint32_t rest = bits ^ sign;
  // Added to 0.5 the last bit is worth 2^-24, as that of the smallest numbers of 16 bits: the processor rounds.
  const uint32_t small = std::bit_cast<uint32_t>(std::bit_cast<float>(std::min(rest, 0x38800000U)) + 0.5F) - 0x3F000000U;
  const uint32_t usual = (rest - 0x38000000U + 0xFFFU + ((rest >> 13U) & 1U)) >> 13U;
  const uint32_t large = rest > 0x7F800000U ? 0x7E00U : 0x7C00U;
  return static_cast<uint16_t>((sign >> 16U) | (rest < 0x38800000U ? small : rest >= 0x477FF000U ? large : usual));
}

} // namespace

void widen(std::span<const uint16_t> from, std::span<float> to) noexcept {
  const std::size_t n = std::min(from.size(), to.size());
  for (std::size_t i = 0; i < n; ++i) to[i] = wide(from[i]);
}
void narrow(std::span<const float> from, std::span<uint16_t> to) noexcept {
  const std::size_t n = std::min(from.size(), to.size());
  for (std::size_t i = 0; i < n; ++i) to[i] = half(from[i]);
}

std::vector<Class> best(std::span<const float> scores, std::size_t most) {
  std::vector<Class> all; // few, so putting each into its place is faster than a sorted index of all
  most = std::min(most, scores.size());
  all.reserve(most + 1);
  for (std::size_t i = 0; i < scores.size() && most > 0; ++i) {
    const float s = scores[i];
    if (std::isnan(s) || (all.size() == most && s <= all.back().score)) continue;
    const auto at = std::ranges::upper_bound(all, s, std::greater{}, &Class::score);
    all.insert(at, {.label = i, .score = s});
    if (all.size() > most) all.pop_back();
  }
  return all;
}

void softmax(std::span<float> scores) noexcept {
  if (scores.empty()) return;
  const float most = std::ranges::max(scores); // so that nothing gets too large
  float sum = 0;
  for (float &s : scores) sum += s = std::exp(s - most);
  for (float &s : scores) s /= sum;
}

float overlap(const Box &a, const Box &b) noexcept {
  const float w = std::min(a.x + a.width, b.x + b.width) - std::max(a.x, b.x);
  const float h = std::min(a.y + a.height, b.y + b.height) - std::max(a.y, b.y);
  if (!(w > 0) || !(h > 0)) return 0;
  const float both = w * h;
  return both / (a.width * a.height + b.width * b.height - both);
}

void keep_best(std::vector<Box> &boxes, float most_overlap, std::size_t most) {
  std::erase_if(boxes, [](const Box &b) { return !is_sound(b); });
  std::ranges::stable_sort(boxes, std::greater{}, &Box::score);
  std::size_t kept = 0;
  for (std::size_t i = 0; i < boxes.size() && kept < most; ++i) {
    const bool other = std::none_of(boxes.begin(), boxes.begin() + static_cast<std::ptrdiff_t>(kept),
                                    [&](const Box &k) { return k.label == boxes[i].label && overlap(k, boxes[i]) > most_overlap; });
    if (other) boxes[kept++] = boxes[i];
  }
  boxes.resize(kept);
}

Result<std::vector<Box>> yolo_boxes(std::span<const float> output, const YoloOptions &o) {
  const std::size_t each = o.classes + (o.kind == Yolo::Columns ? 4 : 5);
  if (o.classes == 0 || o.width == 0 || o.height == 0 || output.empty() || output.size() % each != 0) return wrong();
  const std::size_t n = output.size() / each;
  const auto width = static_cast<float>(o.width);
  const auto height = static_cast<float>(o.height);
  std::vector<Box> all;
  const auto add = [&](float x, float y, float w, float h, Class c) {
    const Box b{.x = (x - w / 2) / width, .y = (y - h / 2) / height, .width = w / width, .height = h / height, .score = c.score, .label = c.label};
    if (is_sound(b)) all.push_back(b);
  };
  if (o.kind == Yolo::Columns) {
    // The best class of all boxes at once: along the rows, as they are in memory.
    std::vector<Class> likely(n, Class{.label = 0, .score = -1});
    for (std::size_t c = 0; c < o.classes; ++c) {
      const float *row = output.data() + (4 + c) * n;
      for (std::size_t i = 0; i < n; ++i)
        if (row[i] > likely[i].score) likely[i] = {.label = c, .score = row[i]};
    }
    for (std::size_t i = 0; i < n; ++i)
      if (likely[i].score >= o.least) add(output[i], output[n + i], output[2 * n + i], output[3 * n + i], likely[i]);
    return all;
  }
  const auto row = [&](std::size_t i, auto &&place) {
    const float *r = output.data() + i * each;
    if (!(r[4] >= o.least)) return; // the score cannot be more
    Class c = best_of(r + 5, o.classes, 1);
    c.score *= r[4];
    if (c.score >= o.least) place(r, c);
  };
  if (o.kind == Yolo::Rows) {
    for (std::size_t i = 0; i < n; ++i) row(i, [&](const float *r, Class c) { add(r[0], r[1], r[2], r[3], c); });
    return all;
  }
  constexpr std::array<std::size_t, 3> kGrids{8, 16, 32};
  std::size_t cells = 0;
  for (const std::size_t g : kGrids) cells += (o.width / g) * (o.height / g);
  if (cells != n) return wrong();
  std::size_t i = 0;
  for (const std::size_t g : kGrids) {
    const auto size = static_cast<float>(g);
    for (std::size_t y = 0; y < o.height / g; ++y)
      for (std::size_t x = 0; x < o.width / g; ++x, ++i)
        row(i, [&](const float *r, Class c) { add((r[0] + static_cast<float>(x)) * size, (r[1] + static_cast<float>(y)) * size, std::exp(r[2]) * size, std::exp(r[3]) * size, c); });
  }
  return all;
}

Result<std::vector<Box>> boxes_of(std::span<const float> where, std::span<const float> scores, Corners corners, float least) {
  const std::size_t n = where.size() / 4;
  if (n == 0 || where.size() % 4 != 0 || scores.empty() || scores.size() % n != 0) return wrong();
  const std::size_t classes = scores.size() / n;
  std::vector<Box> all;
  for (std::size_t i = 0; i < n; ++i) {
    const Class c = best_of(scores.data() + i * classes, classes, 1);
    if (!(c.score >= least)) continue;
    const float *p = where.data() + 4 * i;
    Box b{.score = c.score, .label = c.label};
    if (corners == Corners::Middle) {
      b.width = p[2];
      b.height = p[3];
      b.x = p[0] - p[2] / 2;
      b.y = p[1] - p[3] / 2;
    } else {
      const bool y_first = corners == Corners::Yx;
      b.x = p[y_first ? 1 : 0];
      b.y = p[y_first ? 0 : 1];
      b.width = p[y_first ? 3 : 2] - b.x;
      b.height = p[y_first ? 2 : 3] - b.y;
    }
    if (is_sound(b)) all.push_back(b);
  }
  return all;
}

} // namespace qbuem::accel
