#include <qbuem/accel/results.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <random>

using namespace qbuem;
using accel::Box;

TEST(AccelResults, TheBestClasses) {
  const float nan = std::numeric_limits<float>::quiet_NaN();
  const std::vector<float> scores{0.1F, nan, 0.7F, 0.2F, 0.7F, -1};
  const auto b = accel::best(scores, 3);
  ASSERT_EQ(b.size(), 3U);
  EXPECT_EQ(b[0].label, 2U); // the first of two that are the same
  EXPECT_EQ(b[1].label, 4U);
  EXPECT_EQ(b[2].label, 3U);
  EXPECT_EQ(accel::best(scores, 100).size(), 5U);
  EXPECT_TRUE(accel::best(scores, 0).empty());
  EXPECT_TRUE(accel::best({}).empty());

  std::mt19937 random(1);
  for (int round = 0; round < 200; ++round) {
    std::vector<float> all(random() % 300);
    for (float &x : all) x = static_cast<float>(random() % 50);
    const std::size_t most = random() % 12;
    std::vector<std::size_t> order(all.size());
    for (std::size_t i = 0; i < order.size(); ++i) order[i] = i;
    std::ranges::stable_sort(order, [&](std::size_t a, std::size_t b) { return all[a] > all[b]; });
    const auto found = accel::best(all, most);
    ASSERT_EQ(found.size(), std::min(most, all.size()));
    for (std::size_t i = 0; i < found.size(); ++i) ASSERT_EQ(found[i].label, order[i]);
  }
}

TEST(AccelResults, SharesOfOne) {
  std::vector<float> s{1000, 1001, 999};
  accel::softmax(s);
  EXPECT_NEAR(s[0] + s[1] + s[2], 1, 1e-6);
  EXPECT_NEAR(s[1] / s[0], std::exp(1.F), 1e-4);
  accel::softmax({});
}

TEST(AccelResults, OneBoxForEachThing) {
  const Box a{.x = 0.1F, .y = 0.1F, .width = 0.2F, .height = 0.2F, .score = 0.8F, .label = 1};
  Box moved = a;
  moved.x += 0.02F;
  moved.score = 0.9F;
  Box other = a;
  other.label = 2;
  other.score = 0.3F;
  Box far = a;
  far.x = 0.7F;
  far.score = 0.5F;
  Box broken = a;
  broken.x = std::numeric_limits<float>::quiet_NaN();
  Box empty = a;
  empty.width = 0;
  EXPECT_FLOAT_EQ(accel::overlap(a, a), 1);
  EXPECT_FLOAT_EQ(accel::overlap(a, far), 0);
  EXPECT_NEAR(accel::overlap(a, moved), 0.18F / 0.22F, 1e-5);

  std::vector<Box> boxes{a, broken, other, far, moved, empty};
  accel::keep_best(boxes);
  ASSERT_EQ(boxes.size(), 3U);
  EXPECT_FLOAT_EQ(boxes[0].score, 0.9F);
  EXPECT_FLOAT_EQ(boxes[1].score, 0.5F);
  EXPECT_EQ(boxes[2].label, 2U);
  accel::keep_best(boxes, 0.45F, 1);
  EXPECT_EQ(boxes.size(), 1U);
}

namespace {
void expect_box(const Box &b, float x, float y, float w, float h, float score, std::size_t label) {
  EXPECT_NEAR(b.x, x, 1e-5);
  EXPECT_NEAR(b.y, y, 1e-5);
  EXPECT_NEAR(b.width, w, 1e-5);
  EXPECT_NEAR(b.height, h, 1e-5);
  EXPECT_NEAR(b.score, score, 1e-5);
  EXPECT_EQ(b.label, label);
}
} // namespace

TEST(AccelResults, BoxesOfYolo) {
  // Two boxes and three classes, in both orders.
  const std::vector<float> rows{50, 40, 20, 10, 0.5F, 0.1F, 0.8F, 0.2F, /**/ 10, 10, 4, 4, 0.9F, 0.1F, 0.1F, 0.2F};
  auto r = accel::yolo_boxes(rows, {.kind = accel::Yolo::Rows, .classes = 3, .width = 100, .height = 80});
  ASSERT_TRUE(r && r->size() == 1);
  expect_box(r->front(), 0.4F, 35.F / 80, 0.2F, 0.125F, 0.4F, 1);

  const std::vector<float> columns{50, 10, 40, 10, 20, 4, 10, 4, /**/ 0.1F, 0.1F, 0.8F, 0.1F, 0.2F, 0.2F};
  r = accel::yolo_boxes(columns, {.kind = accel::Yolo::Columns, .classes = 3, .width = 100, .height = 80});
  ASSERT_TRUE(r && r->size() == 1);
  expect_box(r->front(), 0.4F, 35.F / 80, 0.2F, 0.125F, 0.8F, 1);

  // 64 x 32: grids of 8 x 4, 4 x 2 and 2 x 1. The box is in the second one, column 3, row 1.
  std::vector<float> grid(static_cast<std::size_t>(42 * 6), 0.F);
  float *cell = grid.data() + static_cast<std::size_t>((32 + 7) * 6);
  cell[0] = 0.5F;
  cell[1] = 0.25F;
  cell[4] = 1;
  cell[5] = 0.6F;
  r = accel::yolo_boxes(grid, {.kind = accel::Yolo::Grid, .classes = 1, .width = 64, .height = 32});
  ASSERT_TRUE(r && r->size() == 1);
  expect_box(r->front(), (56 - 8) / 64.F, (20 - 8) / 32.F, 16 / 64.F, 16 / 32.F, 0.6F, 0);

  EXPECT_FALSE(accel::yolo_boxes(std::span(rows).first(15), {.classes = 3}));
  EXPECT_FALSE(accel::yolo_boxes({}, {.classes = 3}));
  EXPECT_FALSE(accel::yolo_boxes(rows, {.classes = 0}));
  EXPECT_FALSE(accel::yolo_boxes(rows, {.kind = accel::Yolo::Grid, .classes = 3}));
}

TEST(AccelResults, BoxesInTwoOutputs) {
  const std::vector<float> scores{0.1F, 0.9F, 0.2F, 0.1F};
  const std::vector<float> middle{0.5F, 0.4F, 0.2F, 0.1F, 0, 0, 0, 0};
  auto r = accel::boxes_of(middle, scores, accel::Corners::Middle);
  ASSERT_TRUE(r && r->size() == 1);
  expect_box(r->front(), 0.4F, 0.35F, 0.2F, 0.1F, 0.9F, 1);
  const std::vector<float> yx{0.35F, 0.4F, 0.45F, 0.6F, 0, 0, 0, 0};
  r = accel::boxes_of(yx, scores, accel::Corners::Yx);
  ASSERT_TRUE(r && r->size() == 1);
  expect_box(r->front(), 0.4F, 0.35F, 0.2F, 0.1F, 0.9F, 1);
  const std::vector<float> xy{0.4F, 0.35F, 0.6F, 0.45F, 0, 0, 0, 0};
  r = accel::boxes_of(xy, scores, accel::Corners::Xy);
  ASSERT_TRUE(r && r->size() == 1);
  expect_box(r->front(), 0.4F, 0.35F, 0.2F, 0.1F, 0.9F, 1);
  EXPECT_FALSE(accel::boxes_of(std::span(xy).first(7), scores, accel::Corners::Xy));
  EXPECT_FALSE(accel::boxes_of(xy, std::span(scores).first(3), accel::Corners::Xy));
  EXPECT_FALSE(accel::boxes_of({}, {}, accel::Corners::Xy));
}

// Whatever a network gives, only sound boxes come out.
TEST(AccelResults, AnyNumbersAtAll) {
  std::mt19937 random(7);
  for (int round = 0; round < 3000; ++round) {
    std::vector<float> all(random() % 700);
    for (float &x : all) {
      const auto bits = static_cast<uint32_t>(random());
      if (random() % 4 == 0) std::memcpy(&x, &bits, 4);
      else x = static_cast<float>(random() % 1000) / 500;
    }
    const accel::YoloOptions o{.kind = static_cast<accel::Yolo>(random() % 3), .classes = random() % 5, .width = 8 * (random() % 9), .height = 32};
    auto boxes = accel::yolo_boxes(all, o);
    if (!boxes) boxes = accel::boxes_of(std::span(all).first(all.size() / 2), std::span(all).subspan(all.size() / 2), static_cast<accel::Corners>(random() % 3));
    if (!boxes) continue;
    accel::keep_best(*boxes, 0.45F, 20);
    ASSERT_LE(boxes->size(), 20U);
    for (const Box &b : *boxes) ASSERT_TRUE(std::isfinite(b.x) && std::isfinite(b.score) && b.width > 0 && b.height > 0);
  }
}

TEST(AccelResults, SixteenBits) {
  std::vector<uint16_t> all(65536);
  for (std::size_t i = 0; i < all.size(); ++i) all[i] = static_cast<uint16_t>(i);
  std::vector<float> wide(all.size());
  accel::widen(all, wide);
  for (std::size_t i = 0; i < all.size(); ++i) {
    const int exponent = static_cast<int>(i >> 10U & 31U);
    const auto fraction = static_cast<float>(i & 1023U);
    float is = exponent == 0 ? std::ldexp(fraction, -24) : exponent < 31 ? std::ldexp(fraction + 1024, exponent - 25) : fraction == 0 ? HUGE_VALF : NAN;
    if (i >= 32768) is = -is;
    if (std::isnan(is)) ASSERT_TRUE(std::isnan(wide[i])) << i;
    else ASSERT_EQ(wide[i], is) << i;
  }
  std::vector<uint16_t> back(all.size());
  accel::narrow(wide, back);
  for (std::size_t i = 0; i < all.size(); ++i)
    if (!std::isnan(wide[i])) ASSERT_EQ(back[i], all[i]);

  // Between two of them the nearer one, and in the middle the even one.
  for (std::size_t i = 0; i + 1 < 0x7C00; ++i) {
    const float middle = (wide[i] + wide[i + 1]) / 2;
    const std::vector<float> three{std::nextafter(middle, 0.F), middle, std::nextafter(middle, HUGE_VALF)};
    std::vector<uint16_t> h(3);
    accel::narrow(three, h);
    ASSERT_EQ(h[0], i);
    ASSERT_EQ(h[1], i + i % 2);
    ASSERT_EQ(h[2], i + 1);
  }
  const std::vector<float> large{65519.F, 65520.F, 1e30F, -HUGE_VALF, NAN};
  std::vector<uint16_t> h(5);
  accel::narrow(large, h);
  EXPECT_EQ(h[0], 0x7BFF);
  EXPECT_EQ(h[1], 0x7C00);
  EXPECT_EQ(h[2], 0x7C00);
  EXPECT_EQ(h[3], 0xFC00);
  EXPECT_GT(h[4] & 0x7FFF, 0x7C00);
}
