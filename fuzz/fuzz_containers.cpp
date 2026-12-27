// The containers of qbuem/buf give the same answers as those of the standard library, that are simple and slow.
#include <qbuem/buf/concurrent_hash_map.hpp>
#include <qbuem/buf/generation_pool.hpp>
#include <qbuem/buf/intrusive_list.hpp>
#include <qbuem/buf/simd_erasure.hpp>
#include <qbuem/buf/spatial_grid.hpp>
#include <qbuem/buf/tiled_bitset.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <list>
#include <map>
#include <memory>
#include <set>
#include <span>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

using namespace qbuem;

#define CHECK(x) \
  do { \
    if (!(x)) { \
      std::fprintf(stderr, "line %d: %s\n", __LINE__, #x); \
      std::abort(); \
    } \
  } while (false)

namespace {
struct Input {
  const uint8_t *at, *end;
  [[nodiscard]] bool empty() const { return at == end; }
  unsigned next() { return empty() ? 0U : *at++; }
  unsigned below(unsigned n) { return next() % n; }
};

// ── Bits in a plane ──────────────────────────────────────────────────────────

using Cells = std::map<std::pair<int64_t, int64_t>, uint64_t>;
uint64_t range(unsigned from, unsigned to) {
  uint64_t m = 0;
  for (unsigned i = from; i <= to; ++i) m |= uint64_t{1} << i;
  return m;
}
template <typename In>
Cells those(const Cells &all, uint64_t mask, In in) {
  Cells some;
  for (const auto &[at, layers] : all)
    if ((layers & mask) != 0 && in(at.first, at.second)) some[at] = layers & mask;
  return some;
}

/// `x0`, `y0`: the smallest place. Everything asked for lies in `width` times `height`.
template <typename Bits>
void plane(Input &in, Bits &bits, int64_t x0, int64_t y0, unsigned width, unsigned height) {
  using At = std::conditional_t<requires { typename Bits::WorldCoord; }, int64_t, uint32_t>;
  Cells model;
  while (!in.empty()) {
    const unsigned what = in.below(10);
    const auto x = x0 + in.below(width);
    const auto y = y0 + in.below(height);
    const auto px = static_cast<At>(x);
    const auto py = static_cast<At>(y);
    const unsigned layer = in.below(64);
    const unsigned to = layer + in.below(64 - layer);
    const uint64_t mask = range(layer, to);
    switch (what) {
    case 0: bits.set(px, py, layer); model[{x, y}] |= uint64_t{1} << layer; break;
    case 1: bits.clear(px, py, layer); model[{x, y}] &= ~(uint64_t{1} << layer); break;
    case 2: {
      const bool now = bits.toggle(px, py, layer);
      model[{x, y}] ^= uint64_t{1} << layer;
      CHECK(now == ((model[{x, y}] >> layer & 1U) != 0));
      break;
    }
    case 3: bits.set_column(px, py, mask); model[{x, y}] |= mask; break;
    case 4: bits.clear_all(px, py); model[{x, y}] = 0; break;
    case 5: { // a box
      const auto x2 = x + in.below(static_cast<unsigned>(x0 + width - x));
      const auto y2 = y + in.below(static_cast<unsigned>(y0 + height - y));
      const Cells want = those(model, mask, [&](int64_t a, int64_t b) { return a >= x && a <= x2 && b >= y && b <= y2; });
      CHECK(bits.count_in_box(px, py, static_cast<At>(x2), static_cast<At>(y2), layer, to) == want.size());
      CHECK(bits.any_in_box(px, py, static_cast<At>(x2), static_cast<At>(y2), layer, to) == !want.empty());
      Cells got;
      bits.for_each_set_in_box(px, py, static_cast<At>(x2), static_cast<At>(y2), layer, to, [&](auto a, auto b, uint64_t m) { CHECK(got.emplace(std::pair<int64_t, int64_t>{a, b}, m).second); });
      CHECK(got == want);
      break;
    }
    case 6: { // a circle
      const unsigned r = in.below(40);
      const Cells want = those(model, mask, [&](int64_t a, int64_t b) { return (a - x) * (a - x) + (b - y) * (b - y) <= int64_t{r} * r; });
      CHECK(bits.count_in_radius(px, py, r, layer, to) == want.size());
      CHECK(bits.any_in_radius(px, py, r, layer, to) == !want.empty());
      Cells got;
      bits.for_each_set_in_radius(px, py, r, layer, to, [&](auto a, auto b, uint64_t m) { CHECK(got.emplace(std::pair<int64_t, int64_t>{a, b}, m).second); });
      CHECK(got == want);
      break;
    }
    case 7: { // straight on
      static constexpr std::array<std::pair<int, int>, 8> kWays{{{1, 0}, {-1, 0}, {0, 1}, {0, -1}, {1, 1}, {-1, 1}, {1, -1}, {-1, -1}}};
      const auto [dx, dy] = kWays[in.below(8)];
      const unsigned most = in.next();
      int64_t a = x;
      int64_t b = y;
      unsigned steps = 0;
      const auto has = [&] {
        const auto it = model.find({a, b});
        return it == model.end() ? uint64_t{0} : it->second & mask;
      };
      for (; steps < most && has() == 0; ++steps) a += dx, b += dy;
      const auto hit = bits.raycast(static_cast<std::conditional_t<std::is_same_v<At, int64_t>, int64_t, int32_t>>(px),
                                    static_cast<std::conditional_t<std::is_same_v<At, int64_t>, int64_t, int32_t>>(py), dx, dy, layer, to, most);
      CHECK(hit.has_value() == (steps < most));
      if (hit) CHECK(hit->steps == steps && hit->layer_mask == has());
      break;
    }
    case 8:
      if constexpr (requires { bits.evict_empty_tiles(); }) (void)bits.evict_empty_tiles();
      break;
    default: break;
    }
    const uint64_t now = model[{x, y}];
    CHECK(bits.snapshot(px, py) == now);
    CHECK(bits.test(px, py, layer) == ((now >> layer & 1U) != 0));
    CHECK(bits.any_in_range(px, py, layer, to) == ((now & mask) != 0));
  }
}

// ── The others ───────────────────────────────────────────────────────────────

struct BadHash { // so that many meet
  size_t operator()(int k) const noexcept { return static_cast<size_t>(k % 5); }
};
template <typename Hash>
void map(Input &in) {
  ConcurrentHashMap<int, std::array<int, 3>, Hash> map(in.below(40));
  std::unordered_map<int, std::array<int, 3>> model;
  while (!in.empty()) {
    const unsigned what = in.below(6);
    const int k = static_cast<int>(in.next()) - 100;
    const int n = static_cast<int>(in.next());
    const std::array<int, 3> v{n, -n, 2 * n};
    const bool had = model.contains(k);
    switch (what) {
    case 0: case 1: CHECK(map.put(k, v) == !had); model[k] = v; break;
    case 2: CHECK(map.try_put(k, v) == !had); model.try_emplace(k, v); break;
    case 3: CHECK(map.remove(k) == had); model.erase(k); break;
    case 4:
      CHECK(map.update(k, [&](std::array<int, 3> &x) { x[1] += n; }) == had);
      if (had) model[k][1] += n;
      break;
    default: CHECK(map.visit(k, [&](const std::array<int, 3> &x) { CHECK(x == model[k]); }) == had); break;
    }
    const auto now = map.get(k);
    CHECK(now.has_value() == model.contains(k) && (!now || *now == model[k]));
    CHECK(map.size() == model.size());
  }
  for (const auto &[k, v] : model) CHECK(map.get(k) == v);
}

void pool(Input &in) {
  const unsigned capacity = 1 + in.below(12);
  GenerationPool<std::unique_ptr<int>> pool(capacity);
  std::map<int, GenerationHandle> alive;
  std::vector<GenerationHandle> gone;
  int next = 0;
  while (!in.empty()) {
    if (in.below(2) == 0) {
      const auto r = pool.emplace(std::make_unique<int>(next));
      CHECK(r.has_value() == (alive.size() < capacity));
      if (r) alive.emplace(next++, r->handle);
    } else if (!alive.empty()) {
      const auto it = std::next(alive.begin(), in.below(static_cast<unsigned>(alive.size())));
      pool.release(it->second);
      gone.push_back(it->second);
      alive.erase(it);
    }
    if (!gone.empty()) {
      const auto old = gone[in.below(static_cast<unsigned>(gone.size()))];
      CHECK(pool.resolve(old) == nullptr);
      pool.release(old); // does nothing
    }
    for (const auto &[n, h] : alive) CHECK(pool.resolve(h) != nullptr && **pool.resolve(h) == n);
  }
  CHECK(pool.resolve({}) == nullptr);
}

struct Node : IntrusiveNode {
  int n = 0;
};
void list(Input &in) {
  std::array<Node, 12> nodes;
  for (int i = 0; i < 12; ++i) nodes[static_cast<size_t>(i)].n = i;
  IntrusiveList<Node> list;
  std::list<int> model;
  while (!in.empty()) {
    const unsigned what = in.below(5);
    Node &one = nodes[in.below(12)];
    if (what < 2 && !one.linked()) {
      if (what == 0) list.push_back(&one), model.push_back(one.n);
      else list.push_front(&one), model.push_front(one.n);
    } else if (what == 2 && one.linked()) {
      list.remove(&one);
      model.remove(one.n);
    } else if (what == 3 && !model.empty()) {
      CHECK(list.pop_front()->n == model.front());
      model.pop_front();
    } else if (what == 4) {
      IntrusiveList<Node> other(std::move(list));
      CHECK(list.empty() && other.size() == model.size() && std::ranges::equal(other, model, {}, &Node::n));
      list = std::move(other);
    }
    CHECK(list.size() == model.size() && list.empty() == model.empty());
    CHECK(std::ranges::equal(list, model, {}, &Node::n));
  }
  list.clear();
}

void erasure(Input &in) {
  const int k = 1 + static_cast<int>(in.below(12));
  const int m = 1 + static_cast<int>(in.below(6));
  const size_t size = in.next() * 3;
  const ErasureCoder coder(k, m);
  std::vector<std::vector<std::byte>> shards(static_cast<size_t>(k + m), std::vector<std::byte>(size));
  unsigned state = in.next() + 1;
  for (int i = 0; i < k; ++i)
    for (auto &b : shards[static_cast<size_t>(i)]) b = static_cast<std::byte>((state = state * 1103515245U + 12345U) >> 16U);
  std::vector<std::span<std::byte>> views(shards.begin(), shards.end());
  CHECK(coder.encode(views).has_value() || size == 0);
  const auto whole = shards;
  const auto present = std::make_unique<bool[]>(shards.size());
  std::fill_n(present.get(), shards.size(), true);
  int lost = 0;
  for (int i = static_cast<int>(in.below(static_cast<unsigned>(m) + 2)); i > 0; --i) {
    const size_t which = in.below(static_cast<unsigned>(k + m));
    if (!std::exchange(present[which], false)) continue;
    ++lost;
    std::ranges::fill(shards[which], std::byte{0xEE});
  }
  const bool ok = coder.reconstruct(views, {present.get(), shards.size()}).has_value();
  if (size == 0) return;
  CHECK(ok == (lost <= m));
  if (ok) CHECK(shards == whole);
}

void near(Input &in) {
  struct Thing {
    unsigned x, y;
  };
  SpatialGrid<Thing, 50, 30, 2, 7> grid;
  std::array<std::list<Thing>, 2> all;
  while (!in.empty()) {
    const unsigned x = in.below(50);
    const unsigned y = in.below(30);
    const unsigned layer = in.below(2);
    if (in.below(3) != 0) {
      all[layer].push_back({x, y});
      grid.insert(x, y, layer, &all[layer].back());
      continue;
    }
    const unsigned r = in.below(40);
    std::set<const Thing *> got;
    grid.for_each_in_radius(x, y, layer, r, [&](const Thing *t) { CHECK(got.insert(t).second); });
    for (const Thing &t : all[layer])
      if (std::max(t.x > x ? t.x - x : x - t.x, t.y > y ? t.y - y : y - t.y) <= r) CHECK(got.contains(&t));
  }
}
} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
  Input in{data, data + size};
  switch (in.below(9)) {
  case 0: {
    const auto b = std::make_unique<GridBitset<37, 19>>();
    plane(in, *b, 0, 0, 37, 19);
    break;
  }
  case 1: {
    TiledBitset<5, 7> b;
    plane(in, b, -31, -17, 60, 40);
    break;
  }
  case 2: {
    TiledBitset<64, 16> b;
    plane(in, b, int64_t{-100'000'000'000} + 5, 1'000'000'000, 200, 50);
    break;
  }
  case 3: map<std::hash<int>>(in); break;
  case 4: map<BadHash>(in); break;
  case 5: pool(in); break;
  case 6: list(in); break;
  case 7: erasure(in); break;
  default: near(in); break;
  }
  return 0;
}
