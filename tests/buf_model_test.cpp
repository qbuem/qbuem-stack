// The spatial structures, the list and the erasure coder against plain models with random input.

#include <array>
#include <gtest/gtest.h>
#include <qbuem/buf/grid_bitset.hpp>
#include <qbuem/buf/intrusive_list.hpp>
#include <qbuem/buf/simd_erasure.hpp>
#include <qbuem/buf/spatial_grid.hpp>
#include <qbuem/buf/tiled_bitset.hpp>

#include <algorithm>
#include <atomic>
#include <bit>
#include <climits>
#include <list>
#include <map>
#include <memory>
#include <random>
#include <set>
#include <thread>
#include <vector>

using namespace qbuem;

namespace {

using Rng = std::mt19937_64;
using Cells = std::map<std::pair<int64_t, int64_t>, uint64_t>;

uint64_t range(uint32_t from, uint32_t to) {
  uint64_t m = 0;
  for (uint32_t i = from; i <= to; ++i) m |= uint64_t{1} << i;
  return m;
}

template <typename In>
Cells select(const Cells &all, uint64_t mask, In &&in) {
  Cells out;
  for (const auto &[at, bits] : all)
    if ((bits & mask) != 0 && in(at.first, at.second)) out[at] = bits & mask;
  return out;
}

template <uint32_t W, uint32_t H, uint32_t D>
void grid_against_model(uint64_t seed) {
  Rng rng(seed);
  const auto grid = std::make_unique<GridBitset<W, H, D>>();
  Cells model;
  const auto x = [&] { return static_cast<uint32_t>(rng() % W); };
  const auto y = [&] { return static_cast<uint32_t>(rng() % H); };
  for (int i = 0; i < 4000; ++i) {
    const uint32_t cx = x();
    const uint32_t cy = y();
    const auto layer = static_cast<uint32_t>(rng() % D);
    uint64_t &cell = model[{cx, cy}];
    switch (rng() % 8) {
    case 0:
    case 1:
    case 2: grid->set(cx, cy, layer); cell |= uint64_t{1} << layer; break;
    case 3: grid->clear(cx, cy, layer); cell &= ~(uint64_t{1} << layer); break;
    case 4: cell ^= uint64_t{1} << layer; EXPECT_EQ(grid->toggle(cx, cy, layer), (cell >> layer & 1) != 0); break;
    case 5: grid->store_column(cx, cy, ~uint64_t{0} << layer); cell = range(layer, D - 1); break;
    case 6: grid->clear_all(cx, cy); cell = 0; break;
    default: break;
    }
    ASSERT_EQ(grid->snapshot(cx, cy), cell);
    if (i % 8 != 0) continue;

    uint32_t x1 = x(), x2 = x(), y1 = y(), y2 = y(), from = layer, to = static_cast<uint32_t>(rng() % D);
    if (x1 > x2) std::swap(x1, x2);
    if (y1 > y2) std::swap(y1, y2);
    if (from > to) std::swap(from, to);
    const Cells box = select(model, range(from, to), [&](int64_t a, int64_t b) { return a >= x1 && a <= x2 && b >= y1 && b <= y2; });
    EXPECT_EQ(grid->any_in_box(x1, y1, x2, y2, from, to), !box.empty());
    EXPECT_EQ(grid->count_in_box(x1, y1, x2, y2, from, to), box.size());
    Cells seen;
    grid->for_each_set_in_box(x1, y1, x2, y2, from, to, [&](uint32_t a, uint32_t b, uint64_t m) { seen[{a, b}] = m; });
    EXPECT_EQ(seen, box);

    const uint32_t r = i % 64 == 0 ? UINT32_MAX : static_cast<uint32_t>(rng() % 20);
    const Cells circle = select(model, range(from, to), [&](int64_t a, int64_t b) {
      return static_cast<uint64_t>((a - cx) * (a - cx) + (b - cy) * (b - cy)) <= uint64_t{r} * r;
    });
    EXPECT_EQ(grid->any_in_radius(cx, cy, r, from, to), !circle.empty());
    EXPECT_EQ(grid->count_in_radius(cx, cy, r, from, to), circle.size()) << cx << ' ' << cy << ' ' << r;
    seen.clear();
    grid->for_each_set_in_radius(cx, cy, r, from, to, [&](uint32_t a, uint32_t b, uint64_t m) { seen[{a, b}] = m; });
    EXPECT_EQ(seen, circle);
  }
}

TEST(GridBitset, AgainstAModel) {
  grid_against_model<64, 64, 64>(1);
  grid_against_model<37, 5, 7>(2);
  grid_against_model<1, 100, 1>(3);
  grid_against_model<131, 3, 33>(4);
}

TEST(GridBitset, RaysOfAnyDirection) {
  const auto g = std::make_unique<GridBitset<50, 50, 4>>();
  g->set(49, 25, 2);
  const auto hit = g->raycast(0, 25, INT_MAX, 0, 0, 3, 1000);
  ASSERT_TRUE(hit);
  EXPECT_EQ(hit->steps, 49U);
  EXPECT_FALSE(g->raycast(49, 0, INT_MIN, INT_MIN, 0, 3, 1000));
  EXPECT_FALSE(g->raycast(0, 25, INT_MAX, 0, 3, 3, 1000)) << "another layer";
  TiledBitset<16, 16> t;
  t.set(-1000, -1000, 0);
  ASSERT_TRUE(t.raycast(0, 0, INT_MIN, INT_MIN, 0, 0, 5000));
  EXPECT_FALSE(t.raycast(0, 0, INT_MIN, INT_MAX, 0, 0, 5000));
}

template <uint32_t W, uint32_t H>
void flat_against_model(uint64_t seed) {
  Rng rng(seed);
  const auto grid = std::make_unique<GridBitset2D<W, H>>();
  std::set<std::pair<uint32_t, uint32_t>> model;
  for (int i = 0; i < 5000; ++i) {
    const auto x = static_cast<uint32_t>(rng() % W);
    const auto y = static_cast<uint32_t>(rng() % H);
    if (rng() % 3 != 0) {
      grid->set(x, y);
      model.insert({x, y});
    } else {
      EXPECT_EQ(grid->toggle(x, y), !model.contains({x, y}));
      if (!model.erase({x, y})) model.insert({x, y});
    }
    if (i % 5 != 0) continue;
    uint32_t x1 = x, y1 = y;
    auto x2 = static_cast<uint32_t>(rng() % W);
    auto y2 = static_cast<uint32_t>(rng() % H);
    if (x1 > x2) std::swap(x1, x2);
    if (y1 > y2) std::swap(y1, y2);
    std::set<std::pair<uint32_t, uint32_t>> box;
    for (const auto &c : model)
      if (c.first >= x1 && c.first <= x2 && c.second >= y1 && c.second <= y2) box.insert(c);
    EXPECT_EQ(grid->any_in_box(x1, y1, x2, y2), !box.empty());
    EXPECT_EQ(grid->count_in_box(x1, y1, x2, y2), box.size());
    std::set<std::pair<uint32_t, uint32_t>> seen;
    grid->for_each_set_in_box(x1, y1, x2, y2, [&](uint32_t a, uint32_t b) { EXPECT_TRUE(seen.insert({a, b}).second); });
    EXPECT_EQ(seen, box);
    if (i % 50 == 0) {
      grid->clear_box(x1, y1, x2, y2);
      for (const auto &c : box) model.erase(c);
    }
    seen.clear();
    grid->for_each_set([&](uint32_t a, uint32_t b) { seen.insert({a, b}); });
    ASSERT_EQ(seen, model);
    ASSERT_EQ(grid->count_all(), model.size());
  }
}

TEST(GridBitset2D, AgainstAModel) {
  flat_against_model<64, 64>(1);
  flat_against_model<13, 29>(2);
  flat_against_model<1, 9>(3);
}

TEST(TiledBitset, AgainstAModel) {
  Rng rng(5);
  TiledBitset<16, 8, 20> grid;
  Cells model;
  for (const int64_t far : {int64_t{0}, int64_t{-3'000'000'000}}) {
    model.clear();
    grid.reset_all();
    for (int i = 0; i < 4000; ++i) {
      const int64_t x = far + static_cast<int64_t>(rng() % 100) - 50;
      const int64_t y = far + static_cast<int64_t>(rng() % 100) - 50;
      const auto layer = static_cast<uint32_t>(rng() % 20);
      uint64_t &cell = model[{x, y}];
      if (rng() % 3 != 0) {
        grid.set(x, y, layer);
        cell |= uint64_t{1} << layer;
      } else {
        grid.clear_all(x, y);
        cell = 0;
      }
      ASSERT_EQ(grid.snapshot(x, y), cell);
      if (i % 10 != 0) continue;
      if (i % 1000 == 0) grid.evict_empty_tiles();
      const auto w = static_cast<int64_t>(rng() % 60);
      const auto h = static_cast<int64_t>(rng() % 60);
      const uint64_t mask = range(0, layer);
      const Cells box = select(model, mask, [&](int64_t a, int64_t b) { return a >= x && a <= x + w && b >= y && b <= y + h; });
      EXPECT_EQ(grid.any_in_box(x, y, x + w, y + h, 0, layer), !box.empty());
      EXPECT_EQ(grid.count_in_box(x, y, x + w, y + h, 0, layer), box.size());
      const Cells circle = select(model, mask, [&](int64_t a, int64_t b) { return (a - x) * (a - x) + (b - y) * (b - y) <= w * w; });
      EXPECT_EQ(grid.any_in_radius(x, y, static_cast<uint32_t>(w), 0, layer), !circle.empty());
      EXPECT_EQ(grid.count_in_radius(x, y, static_cast<uint32_t>(w), 0, layer), circle.size());
      Cells seen;
      grid.for_each_set_in_radius(x, y, static_cast<uint32_t>(w), 0, layer, [&](int64_t a, int64_t b, uint64_t m) { seen[{a, b}] = m; });
      EXPECT_EQ(seen, circle);
    }
  }
}

TEST(TiledBitset, ManyThreads) {
  TiledBitset<8, 8, 64> grid;
  std::atomic<uint32_t> found{0};
  {
    std::vector<std::jthread> threads;
    for (uint32_t t = 0; t < 4; ++t)
      threads.emplace_back([&, t] {
        Rng rng(t);
        for (int i = 0; i < 20'000; ++i) {
          const auto x = static_cast<int64_t>(rng() % 200);
          const auto y = static_cast<int64_t>(rng() % 200);
          grid.set(x, y, t);
          EXPECT_TRUE(grid.test(x, y, t));
          if (i % 100 == 0) found += grid.count_in_radius(x, y, 20, 0, 63);
        }
      });
  }
  EXPECT_GT(found, 0U);
}

TEST(SpatialGrid, FindsAllWithinTheRadius) {
  Rng rng(6);
  struct Thing {
    uint32_t x, y, layer;
  };
  for (int round = 0; round < 200; ++round) {
    SpatialGrid<Thing, 100, 37, 3, 16> grid;
    std::vector<Thing> things(rng() % 100);
    for (Thing &t : things) {
      t = {static_cast<uint32_t>(rng() % 100), static_cast<uint32_t>(rng() % 37), static_cast<uint32_t>(rng() % 3)};
      grid.insert(t.x, t.y, t.layer, &t);
    }
    const auto x = static_cast<uint32_t>(rng() % 100);
    const auto y = static_cast<uint32_t>(rng() % 37);
    const auto r = round % 10 == 0 ? UINT32_MAX : static_cast<uint32_t>(rng() % 60);
    std::multiset<const Thing *> seen;
    grid.for_each_in_radius(x, y, 1, r, [&](Thing *t) { seen.insert(t); });
    for (const Thing &t : things) {
      const bool near = std::max(t.x > x ? t.x - x : x - t.x, t.y > y ? t.y - y : y - t.y) <= r;
      if (t.layer == 1 && near) { EXPECT_EQ(seen.count(&t), 1U); }
      if (t.layer != 1) { EXPECT_EQ(seen.count(&t), 0U); }
    }
  }
}

struct Node : IntrusiveNode {
  int value = 0;
};

TEST(IntrusiveList, MovesAndCopies) {
  std::vector<Node> n(6);
  for (int i = 0; i < 6; ++i) n[static_cast<size_t>(i)].value = i;
  auto a = std::make_unique<IntrusiveList<Node>>();
  auto b = std::make_unique<IntrusiveList<Node>>();
  for (size_t i = 0; i < 3; ++i) a->push_back(&n[i]);
  for (size_t i = 3; i < 5; ++i) b->push_back(&n[i]);
  *a = std::move(*b);
  for (size_t i = 0; i < 3; ++i) EXPECT_FALSE(n[i].linked()) << "taken out of the list that was replaced";
  EXPECT_TRUE(b->empty()); // NOLINT(bugprone-use-after-move)
  b.reset();
  EXPECT_EQ(a->size(), 2U);
  Node copy = n[3];
  EXPECT_FALSE(copy.linked());
  EXPECT_EQ(copy.value, 3);
  n[4] = n[5];
  EXPECT_TRUE(n[4].linked());
  EXPECT_EQ(a->back()->value, 5);
  a->clear();
  EXPECT_TRUE(a->empty());
  EXPECT_FALSE(n[3].linked());
  a->push_front(&n[3]);
  a->remove(&n[3]);
  EXPECT_TRUE(a->empty());
}

// ── ErasureCoder ─────────────────────────────────────────────────────────────

struct Shards {
  std::vector<std::vector<std::byte>> data;
  Shards(int n, size_t size) : data(static_cast<size_t>(n), std::vector<std::byte>(size)) {}
  std::vector<std::span<std::byte>> spans() { return {data.begin(), data.end()}; }
};

void lose(const ErasureCoder &c, const Shards &all, const std::vector<bool> &lost) {
  Shards s = all;
  const auto present = std::make_unique<bool[]>(lost.size());
  for (size_t i = 0; i < lost.size(); ++i) {
    present[i] = !lost[i];
    if (lost[i]) std::ranges::fill(s.data[i], std::byte{0xEE});
  }
  ASSERT_TRUE(c.reconstruct(s.spans(), std::span<const bool>(present.get(), lost.size())));
  ASSERT_EQ(s.data, all.data);
}

TEST(ErasureCoder, AnyLossOfMIsRestored) {
  Rng rng(7);
  for (const auto &[k, m] : {std::pair{1, 1}, {1, 4}, {4, 2}, {10, 4}, {11, 3}, {5, 5}}) {
    const ErasureCoder c(k, m);
    Shards all(k + m, 37);
    for (int i = 0; i < k; ++i)
      for (std::byte &b : all.data[static_cast<size_t>(i)]) b = static_cast<std::byte>(rng());
    ASSERT_TRUE(c.encode(all.spans()));
    for (uint32_t pattern = 0; pattern < 1U << static_cast<unsigned>(k + m); ++pattern) {
      if (std::popcount(pattern) > m) continue;
      std::vector<bool> lost;
      for (int i = 0; i < k + m; ++i) lost.push_back((pattern >> static_cast<unsigned>(i) & 1U) != 0);
      lose(c, all, lost);
      if (testing::Test::HasFatalFailure()) FAIL() << k << '+' << m << " pattern " << pattern;
    }
  }
}

TEST(ErasureCoder, LargeCodesAndAllSizes) {
  Rng rng(8);
  for (const auto &[k, m] : {std::pair{200, 56}, {1, 255}, {255, 1}, {30, 30}})
    for (const size_t size : {size_t{0}, size_t{1}, size_t{15}, size_t{33}, size_t{4096}, size_t{4097}, size_t{9001}}) {
      const ErasureCoder c(k, m);
      Shards all(k + m, size);
      for (int i = 0; i < k; ++i)
        for (std::byte &b : all.data[static_cast<size_t>(i)]) b = static_cast<std::byte>(rng());
      ASSERT_TRUE(c.encode(all.spans()));
      std::vector<bool> lost(static_cast<size_t>(k + m), false);
      std::fill_n(lost.begin(), m, true);
      std::ranges::shuffle(lost, rng);
      lose(c, all, lost);
    }
}

TEST(ErasureCoder, WhatCannotBeDone) {
  EXPECT_THROW(ErasureCoder(0, 1), std::invalid_argument);
  EXPECT_THROW(ErasureCoder(1, -1), std::invalid_argument);
  EXPECT_THROW(ErasureCoder(200, 57), std::invalid_argument);
  EXPECT_THROW(ErasureCoder(INT_MAX, INT_MAX), std::invalid_argument);
  const ErasureCoder c(3, 2);
  Shards s(5, 10);
  const std::array<bool, 5> two{true, false, true, false, false};
  EXPECT_EQ(c.reconstruct(s.spans(), two).error(), std::errc::io_error);
  EXPECT_EQ(c.reconstruct(s.spans(), std::span(two).first(4)).error(), std::errc::invalid_argument);
  s.data[4].resize(9);
  EXPECT_EQ(c.encode(s.spans()).error(), std::errc::invalid_argument);
  s.data.pop_back();
  EXPECT_EQ(c.encode(s.spans()).error(), std::errc::invalid_argument);
}

TEST(Gf256, IsAField) {
  for (unsigned a = 0; a < 256; ++a)
    for (unsigned b = 0; b < 256; ++b) {
      const auto x = static_cast<uint8_t>(a);
      const auto y = static_cast<uint8_t>(b);
      ASSERT_EQ(gf256::mul(x, y), gf256::fast_mul(x, y));
      ASSERT_EQ(gf256::mul(x, y), gf256::mul(y, x));
      if (a != 0) {
        ASSERT_EQ(gf256::mul(gf256::mul(x, y), gf256::inv(x)), y);
      }
    }
}

// Every length, and a single cell at every place in it and just outside.
TEST(GridModel, RowsOfEveryLength) {
  constexpr uint32_t kMost = 70;
  constexpr uint64_t kBits = uint64_t{1} << 63U | 1U << 5U;
  std::array<std::atomic<uint64_t>, kMost + 2> cells{};
  for (uint32_t len = 0; len <= kMost; ++len) {
    const std::atomic<uint64_t> *row = cells.data() + 1;
    for (uint32_t at = 0; at <= len + 1; ++at) { // 0 is before the row, len + 1 behind it
      for (const uint64_t cell : {uint64_t{1} << 63U, uint64_t{1} << 5U, ~kBits}) {
        cells[at] = cell;
        const bool expected = at != 0 && at != len + 1 && (cell & kBits) != 0;
        ASSERT_EQ(qbuem::detail::scan_row_any(row, len, kBits), expected) << len << ' ' << at;
        ASSERT_EQ(qbuem::detail::scan_row_count(row, len, kBits), expected ? 1U : 0U) << len << ' ' << at;
      }
      cells[at] = 0;
    }
    for (auto &c : cells) c = ~uint64_t{0};
    ASSERT_EQ(qbuem::detail::scan_row_count(row, len, kBits), len);
    for (auto &c : cells) c = 0;
  }
}

} // namespace
