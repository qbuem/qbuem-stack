/**
 * @file msg_wire_test.cpp
 * @brief Structs as bytes: the bytes themselves, two versions of a struct, and bytes that are wrong.
 */

#include "test.hpp"

#include <qbuem/msg/wire.hpp>

#include <array>
#include <cstring>
#include <limits>
#include <optional>
#include <random>
#include <string>
#include <vector>

using namespace qbuem;
using Bytes = std::vector<std::byte>;

namespace shop {
enum class State : uint8_t { New, Paid };
enum Color : int16_t { Red = -1, Blue = 1 };
struct Point {
  float x = 0, y = 0;
  bool operator==(const Point &) const = default;
};
struct Item {
  std::string name;
  int32_t count = 1;
  bool operator==(const Item &) const = default;
};
struct Reserve {
  using Answer = int;
  int64_t order = 0;
  int32_t item = 0;
  int32_t quantity = 1;
};
struct Gaps {
  char c = 0;
  int64_t n = 0;
  bool b = false;
  int16_t s = 0;
  char end = 0;
  bool operator==(const Gaps &) const = default;
};
struct Nothing {
  bool operator==(const Nothing &) const = default;
};
struct Order {
  int64_t id = 0;
  State state{};
  Color color = Red;
  bool fast = false;
  char grade = 'a';
  double price = 0;
  Point at{};
  std::array<Gaps, 2> gaps{};
  std::string who;
  std::vector<Item> items;
  std::vector<Point> path;
  std::vector<Gaps> with_gaps;
  std::optional<double> tip;
  std::optional<Item> gift;
  std::array<std::string, 2> two;
  std::vector<std::vector<std::string>> deep;
  std::vector<Nothing> nothing;
  std::vector<State> states;
  uint8_t last = 0;
  bool operator==(const Order &) const = default;
};
struct Many {
  int m0 = 0, m1 = 1, m2 = 2, m3 = 3, m4 = 4, m5 = 5, m6 = 6, m7 = 7, m8 = 8, m9 = 9, m10 = 10, m11 = 11, m12 = 12, m13 = 13, m14 = 14, m15 = 15;
  int m16 = 16, m17 = 17, m18 = 18, m19 = 19, m20 = 20, m21 = 21, m22 = 22, m23 = 23, m24 = 24, m25 = 25, m26 = 26, m27 = 27, m28 = 28, m29 = 29;
  int m30 = 30, m31 = 31, m32 = 32, m33 = 33, m34 = 34, m35 = 35, m36 = 36, m37 = 37, m38 = 38, m39 = 39, m40 = 40, m41 = 41, m42 = 42, m43 = 43;
  int m44 = 44, m45 = 45, m46 = 46, m47 = 47, m48 = 48, m49 = 49, m50 = 50, m51 = 51, m52 = 52, m53 = 53, m54 = 54, m55 = 55, m56 = 56, m57 = 57;
  int m58 = 58, m59 = 59, m60 = 60, m61 = 61, m62 = 62, m63 = 63;
};
struct Called {
  static constexpr std::string_view kName = "called/otherwise";
  int32_t n = 0;
};
} // namespace shop

static_assert(msg::name_of<shop::Order>() == "shop::Order" && msg::name_of<shop::Called>() == "called/otherwise");
static_assert(msg::detail::member_count<shop::Many> == 64 && msg::detail::member_name<shop::Many, 63> == "m63");
static_assert(msg::detail::member_count<shop::Nothing> == 0 && msg::detail::member_count<shop::Order> == 19);
static_assert(msg::detail::member_name<shop::Order, 17> == "states" && msg::detail::member_name<shop::Item, 0> == "name");
static_assert(!msg::Message<int> && !msg::Message<std::string>);

namespace {

shop::Order order() {
  return {.id = -42, .state = shop::State::Paid, .color = shop::Blue, .fast = true, .grade = 'b', .price = 1.5, .at = {1, 2},
          .gaps = {shop::Gaps{'x', 1, true, 2, 'y'}, shop::Gaps{}}, .who = "somebody with a name that is not short", .items = {{"apple", 3}, {"", 1}},
          .path = {{1, 2}, {3, 4}, {5, 6}}, .with_gaps = {{'a', 1, false, 3, 'b'}}, .tip = 0.5, .gift = shop::Item{"pear", 9}, .two = {"one", ""},
          .deep = {{"a", "b"}, {}, {"c"}}, .nothing = {{}, {}}, .states = {shop::State::Paid, shop::State::New, shop::State::Paid}, .last = 7};
}
std::string hex(std::span<const std::byte> b) {
  std::string s;
  for (const std::byte c : b) {
    s += "0123456789abcdef"[std::to_integer<int>(c) >> 4];
    s += "0123456789abcdef"[std::to_integer<int>(c) & 15];
  }
  return s;
}
/// The schema as another process gets it.
template <typename T>
msg::Schema sent() {
  Bytes b;
  msg::schema_of<T>().write(b);
  std::span<const std::byte> in(b);
  auto s = msg::Schema::read(in);
  EXPECT_TRUE(s && in.empty() && *s == msg::schema_of<T>());
  return s ? *s : msg::Schema{};
}
template <typename To, typename From>
Result<To> change(const From &v) {
  const msg::Reader<To> r(sent<From>());
  EXPECT_TRUE(r.ok()) << r.problem();
  return r.read(msg::to_bytes(v));
}

} // namespace

// ─── The bytes: other versions of this library have to read them ─────────────

TEST(MsgWire, BytesOfNumbers) {
  EXPECT_EQ(hex(msg::to_bytes(shop::Reserve{.order = 42, .item = 7, .quantity = 4})), "2a000000000000000700000004000000");
  shop::Gaps g;
  std::memset(static_cast<void *>(&g), 0xEE, sizeof g); // what was there before must not get out
  g.c = 'A', g.n = 2, g.b = true, g.s = -1, g.end = 'Z';
  EXPECT_EQ(hex(msg::to_bytes(g)), "4100000000000000" "0200000000000000" "0100ffff5a000000");
  EXPECT_EQ(hex(msg::to_bytes(shop::Nothing{})), "00");
}
namespace shop {
struct L {
  char c = 'c';
  std::string s;
  std::vector<int64_t> v;
  std::optional<int16_t> o;
};
} // namespace shop
TEST(MsgWire, BytesOfLists) {
  using shop::L;
  EXPECT_EQ(hex(msg::to_bytes(L{'c', "hey", {5}, 6})), "63000000" "1c00000003000000" "2000000001000000" "2800000001000000" "68657900" "0500000000000000" "0600");
  EXPECT_EQ(hex(msg::to_bytes(L{})), "63000000" "0000000000000000" "0000000000000000" "0000000000000000");
}
TEST(MsgWire, BytesOfTheSchema) {
  Bytes b;
  msg::schema_of<shop::Item>().write(b);
  EXPECT_EQ(hex(b), "0902" "046e616d65" "0702" "01" "05636f756e74" "0404");
}

// ─── The same struct on both sides ───────────────────────────────────────────

TEST(MsgWire, ComesBackAsItWas) {
  const auto o = order();
  const Bytes b = msg::to_bytes(o);
  EXPECT_EQ(b.size(), msg::size_of(o));
  const auto r = change<shop::Order>(o);
  ASSERT_TRUE(r);
  EXPECT_TRUE(*r == o);
  const auto empty = change<shop::Order>(shop::Order{});
  ASSERT_TRUE(empty);
  EXPECT_TRUE(*empty == shop::Order{});
  EXPECT_TRUE(msg::Reader<shop::Order>().differences().empty());
}
TEST(MsgWire, StartsAnywhere) { // the bytes need not lie at a multiple of 8
  const Bytes b = msg::to_bytes(order());
  for (size_t shift = 0; shift < 8; ++shift) {
    Bytes c(shift);
    c.insert(c.end(), b.begin(), b.end());
    const auto r = msg::Reader<shop::Order>().read(std::span(c).subspan(shift));
    EXPECT_TRUE(r && *r == order());
  }
}
TEST(MsgWire, SixtyFourMembers) {
  shop::Many m;
  m.m63 = -1;
  const auto r = change<shop::Many>(m);
  ASSERT_TRUE(r);
  EXPECT_EQ(r->m62, 62);
  EXPECT_EQ(r->m63, -1);
}

// ─── Two versions ────────────────────────────────────────────────────────────

namespace later {
struct Reserve { // one more, at the end
  int64_t order = 0;
  int32_t item = 0, quantity = 1;
  int32_t shelf = 7;
  bool gift = true;
};
struct Moved { // all elsewhere, one gone
  int32_t quantity = 1;
  double weight = 2.5;
  int64_t order = 0;
};
struct Wider {
  int64_t order = 0, item = 0;
  int64_t quantity = 1;
};
struct Item {
  double price = 9.5;
  int64_t count = 1;
  std::string name;
};
struct Order {
  std::vector<std::vector<std::string>> deep;
  std::vector<later::Item> items;
  std::string coupon = "none";
  std::optional<later::Item> gift;
  bool fast = false;
  int64_t id = 0;
  std::vector<shop::Point> path;
  std::array<shop::Gaps, 2> gaps{};
};
struct A {
  int32_t a = 1, b = 2, c = 3;
};
struct B { // where A has b, B has x
  int32_t a = 10, x = 20, c = 30;
};
} // namespace later

TEST(MsgWire, MembersMayComeAndGo) {
  const auto n = change<later::Reserve>(shop::Reserve{5, 6, 7});
  ASSERT_TRUE(n);
  EXPECT_TRUE(n->order == 5 && n->item == 6 && n->quantity == 7 && n->shelf == 7 && n->gift);
  const auto o = change<shop::Reserve>(later::Reserve{5, 6, 7, 8, false});
  EXPECT_TRUE(o && o->order == 5 && o->item == 6 && o->quantity == 7);
  const auto m = change<later::Moved>(shop::Reserve{5, 6, 7});
  EXPECT_TRUE(m && m->order == 5 && m->quantity == 7 && m->weight == 2.5);
  const auto w = change<later::Wider>(shop::Reserve{-5, -6, std::numeric_limits<int32_t>::min()});
  EXPECT_TRUE(w && w->order == -5 && w->item == -6 && w->quantity == std::numeric_limits<int32_t>::min());
}
TEST(MsgWire, AnotherMemberInTheSamePlaceIsNotMine) {
  const auto b = change<later::B>(later::A{1, 2, 3});
  ASSERT_TRUE(b);
  EXPECT_TRUE(b->a == 1 && b->x == 20 && b->c == 3);
}
TEST(MsgWire, ListsOfAnotherVersion) {
  const auto o = change<later::Order>(order());
  ASSERT_TRUE(o);
  EXPECT_EQ(o->id, -42);
  EXPECT_TRUE(o->fast && o->coupon == "none" && o->deep == order().deep && o->path == order().path && o->gaps == order().gaps);
  ASSERT_EQ(o->items.size(), 2U);
  EXPECT_TRUE(o->items[0].name == "apple" && o->items[0].count == 3 && o->items[1].price == 9.5);
  EXPECT_TRUE(o->gift && o->gift->name == "pear" && o->gift->count == 9);
}
TEST(MsgWire, SaysWhatIsDifferent) {
  const msg::Reader<later::Moved> r(sent<shop::Reserve>());
  EXPECT_TRUE(r.ok());
  ASSERT_EQ(r.differences().size(), 2U);
  EXPECT_EQ(r.differences()[0], "later::Moved.weight: the sender does not have it");
  EXPECT_EQ(r.differences()[1], "later::Moved.item: only the sender has it");
  EXPECT_EQ(msg::Reader<later::Wider>(sent<shop::Reserve>()).differences()[0], "later::Wider.item: int32 becomes int64");
}

namespace {
template <typename N>
struct One {
  static constexpr std::string_view kName = "One";
  N n{};
};
template <typename To, typename From>
bool fits() {
  const msg::Reader<One<To>> r(sent<One<From>>());
  EXPECT_EQ(r.ok(), r.problem().empty());
  EXPECT_EQ(r.read(msg::to_bytes(One<From>{})).has_value(), r.ok());
  return r.ok();
}
} // namespace

TEST(MsgWire, OnlyWhatLosesNothing) {
  EXPECT_TRUE((fits<int64_t, int8_t>()));
  EXPECT_TRUE((fits<int16_t, uint8_t>()));
  EXPECT_TRUE((fits<int64_t, uint32_t>()));
  EXPECT_TRUE((fits<uint32_t, uint16_t>()));
  EXPECT_TRUE((fits<double, float>()));
  EXPECT_TRUE((fits<shop::State, uint8_t>()));
  EXPECT_FALSE((fits<int32_t, int64_t>()));
  EXPECT_FALSE((fits<int32_t, uint32_t>()));
  EXPECT_FALSE((fits<uint64_t, int32_t>()));
  EXPECT_FALSE((fits<float, double>()));
  EXPECT_FALSE((fits<double, int32_t>()));
  EXPECT_FALSE((fits<int64_t, float>()));
  EXPECT_FALSE((fits<char, uint8_t>()));
  EXPECT_FALSE((fits<uint8_t, bool>()));
  EXPECT_FALSE((fits<std::string, int32_t>()));
  EXPECT_FALSE((fits<std::string, std::vector<int8_t>>()));
  EXPECT_FALSE((fits<std::optional<int32_t>, std::vector<int32_t>>()));
  EXPECT_FALSE((fits<std::array<int32_t, 3>, std::array<int32_t, 2>>()));
  EXPECT_FALSE((fits<shop::Point, int64_t>()));
  EXPECT_FALSE((fits<int64_t, shop::Point>()));
  EXPECT_TRUE((fits<std::vector<int64_t>, std::vector<int32_t>>()));
  EXPECT_TRUE((fits<std::array<double, 2>, std::array<float, 2>>()));
  EXPECT_EQ(msg::Reader<One<int32_t>>(sent<One<int64_t>>()).problem(), "One.n: int64 does not fit into int32");
}
TEST(MsgWire, WideNumbersKeepTheirValue) {
  for (const int v : {-128, -1, 0, 127}) EXPECT_EQ(change<One<int64_t>>(One<int8_t>{static_cast<int8_t>(v)})->n, v);
  EXPECT_EQ(change<One<int64_t>>(One<int16_t>{-300})->n, -300);
  EXPECT_EQ(change<One<int32_t>>(One<uint8_t>{200})->n, 200);
  EXPECT_EQ(change<One<uint64_t>>(One<uint16_t>{65535})->n, 65535U);
  EXPECT_EQ(change<One<int64_t>>(One<uint32_t>{4294967295U})->n, 4294967295);
  EXPECT_EQ(change<One<double>>(One<float>{0.5F})->n, 0.5);
}

// ─── Wrong bytes ─────────────────────────────────────────────────────────────

TEST(MsgWire, TooShort) {
  const Bytes b = msg::to_bytes(order());
  const msg::Reader<shop::Order> r;
  for (size_t n = 0; n < b.size(); ++n) { // in memory of its own, so that ASan sees a byte too much
    const Bytes c(b.begin(), b.begin() + static_cast<ptrdiff_t>(n));
    EXPECT_FALSE(r.read(c) && n < msg::schema_of<shop::Order>().size);
  }
}
TEST(MsgWire, BoolsAreNoughtOrOne) {
  Bytes b = msg::to_bytes(One<bool>{false});
  b[0] = std::byte{0xF0};
  const auto r = msg::Reader<One<bool>>().read(b);
  ASSERT_TRUE(r);
  EXPECT_TRUE(r->n);
  Bytes g = msg::to_bytes(One<std::vector<shop::Gaps>>{{shop::Gaps{}}});
  g[g.size() - 8] = std::byte{2};
  const auto s = msg::Reader<One<std::vector<shop::Gaps>>>().read(g);
  EXPECT_TRUE(s && s->n[0].b);
}
TEST(MsgWire, ListsOutsideOfTheMessage) {
  using L = One<std::vector<int64_t>>;
  const Bytes good = msg::to_bytes(L{{1, 2, 3}});
  const auto with = [&](uint32_t at, uint32_t n) {
    Bytes b = good;
    std::memcpy(b.data(), &at, 4);
    std::memcpy(b.data() + 4, &n, 4);
    return msg::Reader<L>().read(b);
  };
  EXPECT_TRUE(with(8, 3));
  EXPECT_FALSE(with(8, 4));
  EXPECT_FALSE(with(9, 3));
  EXPECT_FALSE(with(8, 0xFFFFFFFFU));
  EXPECT_FALSE(with(0xFFFFFFF8U, 3));
  EXPECT_FALSE(with(0xFFFFFFFFU, 0xFFFFFFFFU));
  EXPECT_TRUE(with(0xFFFFFFFFU, 0));
}
TEST(MsgWire, OneByteCannotBeUsedTwice) { // or a small message would make a huge value
  using L = One<std::vector<std::string>>;
  Bytes b = msg::to_bytes(L{{std::string(1000, 'x'), std::string(), std::string()}});
  std::memcpy(b.data() + 16, b.data() + 8, 8); // the second one is where the first one is
  EXPECT_FALSE(msg::Reader<L>().read(b));
}
TEST(MsgWire, AnOptionalIsOne) {
  Bytes b = msg::to_bytes(One<std::optional<int8_t>>{int8_t{1}});
  b.resize(b.size() + 8);
  b[4] = std::byte{2};
  EXPECT_FALSE(msg::Reader<One<std::optional<int8_t>>>().read(b));
}
TEST(MsgWire, DamagedMessages) {
  const Bytes good = msg::to_bytes(order());
  const msg::Reader<shop::Order> same;
  const msg::Reader<later::Order> other(sent<shop::Order>());
  std::mt19937 random(7);
  size_t readable = 0;
  for (int i = 0; i < 20000; ++i) {
    Bytes b = good;
    for (auto n = random() % 6 + 1; n > 0; --n) b[random() % b.size()] = static_cast<std::byte>(random() % 3 != 0 ? random() % 64 : random());
    if (random() % 4 == 0) b.resize(random() % b.size());
    if (const auto r = same.read(b)) {
      ++readable;
      EXPECT_LE(r->who.size(), good.size());
      EXPECT_EQ(msg::Reader<shop::Order>().read(msg::to_bytes(*r)).has_value(), true);
    }
    readable += other.read(b).has_value() ? 1U : 0U;
  }
  EXPECT_GT(readable, 100U);
}

// ─── Wrong schemas ───────────────────────────────────────────────────────────

namespace {
bool readable(std::initializer_list<int> bytes) {
  Bytes b;
  for (const int c : bytes) b.push_back(static_cast<std::byte>(c));
  std::span<const std::byte> in(b);
  return msg::Schema::read(in).has_value();
}
} // namespace

TEST(MsgWire, DamagedSchemas) {
  EXPECT_TRUE(readable({9, 0}));
  EXPECT_TRUE(readable({9, 1, 1, 'a', 4, 8}));
  EXPECT_FALSE(readable({}));
  EXPECT_FALSE(readable({0}));
  EXPECT_FALSE(readable({10}));
  EXPECT_FALSE(readable({4}));
  EXPECT_FALSE(readable({4, 3}));
  EXPECT_FALSE(readable({4, 16}));
  EXPECT_FALSE(readable({4, 0}));
  EXPECT_FALSE(readable({1, 2}));
  EXPECT_FALSE(readable({5, 2}));
  EXPECT_FALSE(readable({6, 1, 0}));
  EXPECT_FALSE(readable({6, 0, 0, 0, 0, 4, 1}));
  EXPECT_TRUE(readable({6, 1, 0, 0, 0, 4, 1}));
  EXPECT_FALSE(readable({6, 255, 255, 255, 255, 4, 8}));
  EXPECT_FALSE(readable({6, 0, 0, 0, 16, 6, 0, 0, 0, 16, 6, 0, 0, 0, 16, 4, 8})); // each is small enough, all together are not
  EXPECT_FALSE(readable({7}));
  EXPECT_FALSE(readable({9, 65}));
  EXPECT_FALSE(readable({9, 1}));
  EXPECT_FALSE(readable({9, 1, 0, 4, 1}));
  EXPECT_FALSE(readable({9, 1, 5, 'a'}));
  EXPECT_FALSE(readable({9, 1, 1, 'a'}));
  EXPECT_FALSE(readable({9, 2, 1, 'a', 6, 0, 0, 0, 48, 4, 1, 1, 'b', 6, 0, 0, 0, 48, 4, 1}));
  const Bytes deep(100000, std::byte{7}); // a list of a list of ...
  std::span<const std::byte> in(deep);
  EXPECT_FALSE(msg::Schema::read(in));
}
TEST(MsgWire, WhateverTheSenderIs) { // a schema that is damaged but can be read, with bytes that are damaged as well
  Bytes good;
  msg::schema_of<shop::Order>().write(good);
  std::mt19937 random(11);
  size_t fits_still = 0;
  for (int i = 0; i < 2000; ++i) {
    Bytes b = good;
    b[random() % b.size()] = static_cast<std::byte>(random() % 12);
    std::span<const std::byte> in(b);
    const auto s = msg::Schema::read(in);
    if (!s || s->size > 1000000) continue;
    const msg::Reader<shop::Order> r(*s);
    if (!r.ok()) continue;
    ++fits_still;
    Bytes m(s->size + 64);
    for (auto &c : m) c = static_cast<std::byte>(random() % 20 == 0 ? random() : 0);
    (void)r.read(m);
  }
  EXPECT_GT(fits_still, 20U);
}
