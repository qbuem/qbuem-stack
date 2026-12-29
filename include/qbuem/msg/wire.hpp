#pragma once

/**
 * @file qbuem/msg/wire.hpp
 * @brief Plain structs as bytes, for other processes and other machines.
 * @defgroup qbuem_msg Messages between modules
 *
 * There is one rule for the bytes: **the members in their order, each at a multiple of its size, little endian**. This
 * is how the compilers of all supported systems lay out a struct, so one without lists is copied as it is.
 *
 * | Member | Bytes | |
 * | :-- | :-- | :-- |
 * | numbers, `bool`, `char`, `enum` | 1, 2, 4, 8 | |
 * | struct, `std::array` | what is in it | |
 * | `std::string`, `std::vector` | 8 | where its items begin, and how many. They follow the struct |
 * | `std::optional` | 8 | a list of none or one |
 * | `Blob` | 8 | like a list of bytes. A `Link` sends large ones apart, see blob.hpp |
 *
 * The two sides may be of different versions. Each tells once, in a `Schema`, what its structs are made of. A `Reader`
 * finds the members by their names: those that the sender lacks keep what the struct says, those that the receiver
 * lacks are skipped, and a number may become wider. All else is refused before the first message.
 *
 * @code
 * struct Pose { int64_t id; double x, y; std::string sensor = "none"; };
 *
 * std::vector<std::byte> bytes = msg::to_bytes(pose);
 *
 * msg::Reader<Pose> reader(schema_of_the_sender);
 * if (!reader.ok()) log(reader.problem()); // "Pose.id: int64 does not fit into int32"
 * Result<Pose> pose = reader.read(bytes);  // whatever the bytes are
 * @endcode
 * @{
 */

#include <qbuem/common.hpp>
#include <qbuem/msg/blob.hpp>
#include <qbuem/msg/members.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>
#include <vector>

namespace qbuem::msg {

static_assert(std::endian::native == std::endian::little && sizeof(void *) == 8);

/// What a member is. The numbers go over the network.
enum class Kind : uint8_t { Bool = 1, Char = 2, Uint = 3, Int = 4, Float = 5, Array = 6, List = 7, Optional = 8, Struct = 9, Blob = 10 };

namespace detail {

template <typename T>
struct Items {
  static constexpr bool is_array = false, is_list = false, is_optional = false;
};
template <typename T, size_t N>
struct Items<std::array<T, N>> {
  using type = T;
  static constexpr bool is_array = true, is_list = false, is_optional = false;
  static constexpr size_t count = N;
};
template <typename T, typename A>
struct Items<std::vector<T, A>> {
  using type = T;
  static constexpr bool is_array = false, is_list = true, is_optional = false;
};
template <>
struct Items<std::string> {
  using type = char;
  static constexpr bool is_array = false, is_list = true, is_optional = false;
};
template <typename T>
struct Items<std::optional<T>> {
  using type = T;
  static constexpr bool is_array = false, is_list = false, is_optional = true;
};
template <typename T>
using Item = typename Items<T>::type;

template <typename T>
consteval Kind kind_of() {
  if constexpr (std::is_enum_v<T>) {
    static_assert(requires { T{0}; }, "an enum in a message needs a type of its own: enum class, or enum E : int");
    return kind_of<std::underlying_type_t<T>>();
  } else if constexpr (std::is_same_v<T, bool>) {
    return Kind::Bool;
  } else if constexpr (std::is_same_v<T, char>) {
    return Kind::Char; // signed on some systems, and on others not: it is a letter and no number
  } else if constexpr (std::is_same_v<T, Blob>) {
    return Kind::Blob;
  } else if constexpr (std::is_arithmetic_v<T>) {
    static_assert(sizeof(T) <= 8 && !std::is_same_v<T, long double> && !std::is_same_v<T, wchar_t>,
                  "long double and wchar_t are not the same on all systems");
    return std::is_floating_point_v<T> ? Kind::Float : std::is_signed_v<T> ? Kind::Int : Kind::Uint;
  } else if constexpr (Items<T>::is_array) {
    static_assert(Items<T>::count > 0, "std::array<T, 0> cannot be in a message");
    return Kind::Array;
  } else if constexpr (Items<T>::is_list) {
    static_assert(!std::is_same_v<T, std::vector<bool>>, "std::vector<bool> cannot be in a message: take std::vector<uint8_t>");
    return Kind::List;
  } else if constexpr (Items<T>::is_optional) {
    return Kind::Optional;
  } else {
    static_assert(!std::is_pointer_v<T> && !std::is_member_pointer_v<T>, "a pointer means nothing to another process");
    static_assert(std::is_class_v<T> && std::is_aggregate_v<T>,
                  "a message can have numbers, enums, std::string, std::vector, std::array, std::optional, and plain structs "
                  "of them: no constructors, no private members");
    static_assert(std::is_default_constructible_v<T>, "whoever receives a struct makes an empty one first");
    return Kind::Struct;
  }
}
template <typename T>
inline constexpr Kind kind = kind_of<T>();
constexpr bool is_number(Kind k) noexcept { return k < Kind::Array; }

struct Room {
  uint64_t size;
  uint64_t align;
};
constexpr uint64_t up(uint64_t n, uint64_t align) noexcept { return (n + align - 1) / align * align; }

template <typename T>
consteval Room room_of() {
  if constexpr (is_number(kind<T>)) {
    return {sizeof(T), sizeof(T)};
  } else if constexpr (kind<T> == Kind::Array) {
    constexpr Room r = room_of<Item<T>>();
    return {r.size * Items<T>::count, r.align};
  } else if constexpr (kind<T> == Kind::Struct) {
    Room r{0, 1};
    for_members<T>([&]<size_t I>() {
      constexpr Room m = room_of<Member<T, I>>();
      r = {up(r.size, m.align) + m.size, std::max(r.align, m.align)};
    });
    return {std::max<uint64_t>(up(r.size, r.align), 1), r.align};
  } else {
    return {8, 4};
  }
}
template <typename T>
inline constexpr Room room = room_of<T>();

/// Where each member begins, in the bytes.
template <typename T>
inline constexpr auto offsets = [] {
  std::array<uint64_t, member_count<T> + 1> at{};
  uint64_t end = 0;
  for_members<T>([&]<size_t I>() {
    at[I] = up(end, room<Member<T, I>>.align);
    end = at[I] + room<Member<T, I>>.size;
  });
  return at;
}();

/// No lists: the bytes are those in memory.
template <typename T>
consteval bool has_no_list() {
  if constexpr (is_number(kind<T>)) {
    return true;
  } else if constexpr (kind<T> == Kind::Array) {
    return has_no_list<Item<T>>();
  } else if constexpr (kind<T> == Kind::Struct) {
    return []<size_t... I>(std::index_sequence<I...>) { return (has_no_list<Member<T, I>>() && ...); }(std::make_index_sequence<member_count<T>>{});
  } else {
    return false;
  }
}
template <typename T>
inline constexpr bool is_flat = has_no_list<T>();

template <typename T>
consteval bool has_blob() {
  if constexpr (kind<T> == Kind::Blob) {
    return true;
  } else if constexpr (is_number(kind<T>)) {
    return false;
  } else if constexpr (kind<T> == Kind::Struct) {
    return []<size_t... I>(std::index_sequence<I...>) { return (has_blob<Member<T, I>>() || ...); }(std::make_index_sequence<member_count<T>>{});
  } else {
    return has_blob<Item<T>>();
  }
}
/// Smaller ones are in the bytes of the message: that takes less than to send them in another way.
inline constexpr size_t kLeastAttached = size_t{16} * 1024;
/// Instead of a place in the bytes: it is attached, and what follows is the number of the attachment.
inline constexpr uint32_t kAttached = ~uint32_t{0};

/// Outside of its lists.
template <typename T>
consteval bool has_bool() {
  if constexpr (kind<T> == Kind::Array) {
    return has_bool<Item<T>>();
  } else if constexpr (kind<T> == Kind::Struct) {
    return []<size_t... I>(std::index_sequence<I...>) { return (has_bool<Member<T, I>>() || ...); }(std::make_index_sequence<member_count<T>>{});
  } else {
    return kind<T> == Kind::Bool;
  }
}
template <typename T>
inline constexpr bool has_no_bool = !has_bool<T>();

/// Bytes that belong to a member. The others are gaps.
template <typename T>
consteval uint64_t bytes_in_use() {
  if constexpr (kind<T> == Kind::Array) {
    return bytes_in_use<Item<T>>() * Items<T>::count;
  } else if constexpr (kind<T> == Kind::Struct) {
    uint64_t n = 0;
    for_members<T>([&]<size_t I>() { n += bytes_in_use<Member<T, I>>(); });
    return n;
  } else {
    return room<T>.size;
  }
}
template <typename T>
inline constexpr bool has_gaps = bytes_in_use<T>() != room<T>.size;

template <typename T, typename... Above>
consteval bool is_not_in_itself() {
  if constexpr ((std::is_same_v<T, Above> || ...)) {
    return false;
  } else if constexpr (is_number(kind<T>) || kind<T> == Kind::Blob) {
    return true;
  } else if constexpr (kind<T> != Kind::Struct) {
    return is_not_in_itself<Item<T>, Above...>();
  } else {
    bool r = true;
    for_members<T>([&]<size_t I>() { r = r && is_not_in_itself<Member<T, I>, T, Above...>(); });
    return r;
  }
}
template <typename T>
consteval bool check() {
  static_assert(is_not_in_itself<T>(), "a message cannot have a list of its own kind in it");
  static_assert(!is_flat<T> || sizeof(T) == room<T>.size, "the compiler lays this struct out in a way of its own: no alignas, no packing");
  return true;
}

} // namespace detail

/// Can be sent: see the table at the top. If not, the compiler says why.
template <typename T>
concept Message = std::is_class_v<T> && std::is_aggregate_v<T> && detail::check<T>();

/** @brief The name of a message: `shop::Order`, or what `static constexpr std::string_view kName` in it says. */
template <typename T>
consteval std::string_view name_of() {
  if constexpr (requires { std::string_view(T::kName); }) {
    return T::kName;
  } else {
    constexpr std::string_view s = detail::type_in_function<T>();
    static_assert(s.find_first_of("<({ ") == std::string_view::npos,
                  "compilers call templates, local types and unnamed namespaces differently: give it static constexpr std::string_view kName");
    return s;
  }
}

// ─── Schema ──────────────────────────────────────────────────────────────────

/** @brief What a struct is made of. Where things lie is not said, because it follows from the rule. */
struct Schema {
  /// What it is.
  Kind kind = Kind::Struct;
  uint32_t count = 0;             ///< Items of an array.
  uint64_t size = 1;              ///< Bytes. Of a list: 8.
  /// It begins at a multiple of this.
  uint64_t align = 1;
  std::vector<std::string> names; ///< Of the members.
  std::vector<Schema> parts;      ///< The members, or what a list or an array has.

  bool operator==(const Schema &) const = default;

  /// Structs and lists in each other.
  static constexpr size_t kMaxDepth = 16;
  static constexpr size_t kMaxParts = 4096;           ///< In all of it.
  static constexpr uint64_t kMaxSize = uint64_t{1} << 30U; ///< Of a struct without what is in its lists.

  /** @brief Add it to `out` as bytes. */
  void write(std::vector<std::byte> &out) const {
    const auto byte = [&out](size_t b) { out.push_back(static_cast<std::byte>(b)); };
    byte(static_cast<size_t>(kind));
    if (detail::is_number(kind)) byte(size);
    if (kind == Kind::Array)
      for (unsigned i = 0; i < 4; ++i) byte(count >> (8 * i) & 0xFFU);
    if (kind == Kind::Struct) byte(parts.size());
    for (size_t i = 0; i < parts.size(); ++i) {
      if (kind == Kind::Struct) {
        byte(names[i].size());
        for (const char c : names[i]) byte(static_cast<unsigned char>(c));
      }
      parts[i].write(out);
    }
  }
  /** @brief Take one from the beginning of `in`. `bad_message` if there is none, or if it is too large. */
  static Result<Schema> read(std::span<const std::byte> &in) {
    size_t parts = 0;
    Schema s;
    if (!read(in, s, 0, parts)) return unexpected(std::make_error_code(std::errc::bad_message));
    return s;
  }

  /// "int32", "list of Struct", ...: for people.
  [[nodiscard]] std::string text() const {
    const auto bits = std::to_string(size * 8);
    switch (kind) {
    case Kind::Bool: return "bool";
    case Kind::Char: return "char";
    case Kind::Uint: return "uint" + bits;
    case Kind::Int: return "int" + bits;
    case Kind::Float: return "float" + bits;
    case Kind::Array: return "array of " + std::to_string(count) + " " + parts[0].text();
    case Kind::List: return "list of " + parts[0].text();
    case Kind::Optional: return "optional " + parts[0].text();
    case Kind::Blob: return "Blob";
    case Kind::Struct: break;
    }
    return "struct";
  }

private:
  static bool read(std::span<const std::byte> &in, Schema &s, size_t depth, size_t &parts) { // NOLINT(misc-no-recursion): kMaxDepth
    const auto byte = [&in](size_t &b) {
      if (in.empty()) return false;
      b = std::to_integer<size_t>(in.front());
      in = in.subspan(1);
      return true;
    };
    size_t n = 0;
    if (++parts > kMaxParts || depth > kMaxDepth || !byte(n) || n < 1 || n > static_cast<size_t>(Kind::Blob)) return false;
    s.kind = static_cast<Kind>(n);
    switch (s.kind) {
    case Kind::Bool:
    case Kind::Char:
    case Kind::Uint:
    case Kind::Int:
    case Kind::Float:
      if (!byte(n) || !std::has_single_bit(n) || n > 8 || (s.kind <= Kind::Char && n != 1) || (s.kind == Kind::Float && n < 4)) return false;
      s.size = s.align = n;
      return true;
    case Kind::Array:
      for (unsigned i = 0; i < 4; ++i) {
        if (!byte(n)) return false;
        s.count |= static_cast<uint32_t>(n) << (8 * i);
      }
      if (s.count == 0 || !read(in, s.parts.emplace_back(), depth + 1, parts)) return false;
      s.size = s.parts[0].size * s.count; // both below 2^32
      s.align = s.parts[0].align;
      return s.size <= kMaxSize;
    case Kind::List:
    case Kind::Optional:
      s.size = 8;
      s.align = 4;
      return read(in, s.parts.emplace_back(), depth + 1, parts);
    case Kind::Blob:
      s.size = 8;
      s.align = 4;
      return true;
    case Kind::Struct: break;
    }
    if (!byte(n) || n > detail::kMaxMembers) return false;
    s.size = 0;
    for (size_t left = n; left > 0; --left) {
      if (!byte(n) || n == 0 || n > in.size()) return false;
      std::string &name = s.names.emplace_back(n, '\0');
      std::memcpy(name.data(), in.data(), n);
      in = in.subspan(n);
      if (!read(in, s.parts.emplace_back(), depth + 1, parts)) return false;
      const Schema &m = s.parts.back();
      s.size = detail::up(s.size, m.align) + m.size;
      s.align = std::max(s.align, m.align);
      if (s.size > kMaxSize) return false;
    }
    s.size = std::max<uint64_t>(detail::up(s.size, s.align), 1);
    return true;
  }
};

namespace detail {

template <typename T>
Schema schema_of() {
  Schema s{.kind = kind<T>, .count = 0, .size = room<T>.size, .align = room<T>.align, .names = {}, .parts = {}};
  if constexpr (kind<T> == Kind::Struct) {
    for_members<T>([&]<size_t I>() {
      static_assert(member_name<T, I>.size() < 256);
      s.names.emplace_back(member_name<T, I>);
      s.parts.push_back(schema_of<Member<T, I>>());
    });
  } else if constexpr (!is_number(kind<T>) && kind<T> != Kind::Blob) {
    if constexpr (kind<T> == Kind::Array) s.count = static_cast<uint32_t>(Items<T>::count);
    s.parts.push_back(schema_of<Item<T>>());
  }
  return s;
}

} // namespace detail

/** @brief What this program's `T` is made of: send it to those who will read it. */
template <Message T>
const Schema &schema_of() {
  static const Schema s = detail::schema_of<T>();
  return s;
}

// ─── Writing ─────────────────────────────────────────────────────────────────

namespace detail {

template <typename T>
size_t item_count(const T &list) noexcept {
  if constexpr (kind<T> == Kind::Optional) return list.has_value() ? 1 : 0;
  else return list.size();
}

struct Output {
  uint64_t end;          ///< Up to here the message has been written.
  bool attach;           ///< Large blobs are not in the bytes, see attachments_of().
  uint32_t attached = 0; ///< So many already.
};

/// `o.end` moves by what the lists of `v` need.
template <typename T>
void measure(const T &v, Output &o) noexcept {
  if constexpr (is_flat<T>) {
    return;
  } else if constexpr (kind<T> == Kind::Blob) {
    if (!v.empty() && !(o.attach && v.size() >= kLeastAttached)) o.end = up(o.end, 8) + v.size();
  } else if constexpr (kind<T> == Kind::Struct) {
    for_members<T>([&]<size_t I>() { measure(std::get<I>(members(v)), o); });
  } else if constexpr (kind<T> == Kind::Array) {
    for (const auto &item : v) measure(item, o);
  } else {
    const size_t n = item_count(v);
    if (n == 0) return;
    o.end = up(o.end, room<Item<T>>.align) + n * room<Item<T>>.size;
    if constexpr (!is_flat<Item<T>>) {
      if constexpr (kind<T> == Kind::Optional) measure(*v, o);
      else
        for (const auto &item : v) measure(item, o);
    }
  }
}

/// Where the member before member `I` ends. For the one after the last: where the last ends.
template <typename T, size_t I>
consteval uint64_t end_before() {
  if constexpr (I == 0) return 0;
  else return offsets<T>[I - 1] + room<Member<T, I - 1>>.size;
}
/// The sizes are constants of the compiler. Some call memset() for nothing if they are not.
template <uint64_t From, uint64_t To>
void clear(std::byte *start) noexcept {
  if constexpr (From < To) std::memset(start + From, 0, To - From);
}
template <typename T>
void clear_gaps(std::byte *to) noexcept {
  if constexpr (!has_gaps<T>) {
    return;
  } else if constexpr (kind<T> == Kind::Array) {
    for (size_t i = 0; i < Items<T>::count; ++i) clear_gaps<Item<T>>(to + i * room<Item<T>>.size);
  } else {
    for_members<T>([&]<size_t I>() {
      clear<end_before<T, I>(), offsets<T>[I]>(to);
      clear_gaps<Member<T, I>>(to + offsets<T>[I]);
    });
    clear<end_before<T, member_count<T>>(), room<T>.size>(to);
  }
}

/// @param to    Where the bytes of `v` belong.
/// @param start Of the whole message.
template <typename T>
void put(const T &v, std::byte *to, std::byte *start, Output &o) noexcept {
  if constexpr (is_flat<T>) {
    std::memcpy(to, &v, sizeof(T));
    clear_gaps<T>(to); // what was in this memory before is nobody's business
  } else if constexpr (kind<T> == Kind::Struct) {
    if constexpr (has_gaps<T>) std::memset(to, 0, room<T>.size);
    for_members<T>([&]<size_t I>() { put(std::get<I>(members(v)), to + offsets<T>[I], start, o); });
  } else if constexpr (kind<T> == Kind::Blob) {
    std::array<uint32_t, 2> where{0, static_cast<uint32_t>(v.size())};
    if (o.attach && v.size() >= kLeastAttached) {
      where = {kAttached, o.attached++};
    } else if (!v.empty()) {
      const uint64_t at = up(o.end, 8);
      std::memset(start + o.end, 0, at - o.end);
      std::memcpy(start + at, v.bytes().data(), v.size());
      o.end = at + v.size();
      where[0] = static_cast<uint32_t>(at);
    }
    std::memcpy(to, where.data(), 8);
  } else if constexpr (kind<T> == Kind::Array) {
    for (const auto &item : v) {
      put(item, to, start, o);
      to += room<Item<T>>.size;
    }
  } else {
    using I = Item<T>;
    const size_t n = item_count(v);
    std::array<uint32_t, 2> where{0, static_cast<uint32_t>(n)};
    if (n > 0) {
      const uint64_t at = up(o.end, room<I>.align);
      std::memset(start + o.end, 0, at - o.end);
      o.end = at + n * room<I>.size;
      where[0] = static_cast<uint32_t>(at);
      std::byte *items = start + at;
      if constexpr (kind<T> == Kind::Optional) {
        put(*v, items, start, o);
      } else if constexpr (is_flat<I> && !has_gaps<I>) {
        std::memcpy(items, v.data(), n * sizeof(I));
      } else {
        for (const auto &item : v) {
          put(item, items, start, o);
          items += room<I>.size;
        }
      }
    }
    std::memcpy(to, where.data(), 8);
  }
}

/// In the order of put().
template <typename T>
void collect(const T &v, std::vector<Blob> &to) {
  if constexpr (!has_blob<T>()) {
    return;
  } else if constexpr (kind<T> == Kind::Blob) {
    if (v.size() >= kLeastAttached) to.push_back(v);
  } else if constexpr (kind<T> == Kind::Struct) {
    for_members<T>([&]<size_t I>() { collect(std::get<I>(members(v)), to); });
  } else if constexpr (kind<T> == Kind::Optional) {
    if (v) collect(*v, to);
  } else {
    for (const auto &item : v) collect(item, to);
  }
}

} // namespace detail

/** @brief The large blobs in `v`: what `write(v, out, true)` leaves out, and `Reader::read()` wants to have. */
template <Message T>
[[nodiscard]] std::vector<Blob> attachments_of(const T &v) {
  std::vector<Blob> r;
  detail::collect(v, r);
  return r;
}
/** @brief So many bytes will `write()` need. */
template <Message T>
[[nodiscard]] uint64_t size_of(const T &v, bool attach = false) noexcept {
  detail::Output o{.end = detail::room<T>.size, .attach = attach};
  detail::measure(v, o);
  return o.end;
}
/** @brief Write `size_of(v, attach)` bytes to `out`. At most 4 GB. */
template <Message T>
void write(const T &v, std::byte *out, bool attach = false) noexcept {
  detail::Output o{.end = detail::room<T>.size, .attach = attach};
  detail::put(v, out, out, o);
}
/** @brief The bytes of `v`, also those of its blobs. */
template <Message T>
[[nodiscard]] std::vector<std::byte> to_bytes(const T &v) {
  std::vector<std::byte> out(size_of(v));
  write(v, out.data());
  return out;
}

// ─── Reading ─────────────────────────────────────────────────────────────────

namespace detail {

/// How to get a `T` out of the bytes of a sender. Made once for a connection.
struct Plan {
  struct Run { ///< Bytes that are the same on both sides.
    uint32_t from, to, size;
  };
  struct Part {
    uint32_t member;
    uint32_t from;
  };
  Kind kind = Kind::Struct; ///< At the sender.
  bool same = false;        ///< Nothing has to be changed.
  uint64_t size = 0;        ///< At the sender.
  std::vector<Run> runs;
  std::vector<Part> parts;  ///< The other members, whose plans are in `inner`.
  std::vector<Plan> inner;
};

struct Notes {
  std::string problem;
  std::vector<std::string> differences;
};

template <typename T>
Plan plan_for(const Schema &s, const std::string &path, Notes &notes) {
  Plan p{.kind = s.kind, .same = false, .size = s.size, .runs = {}, .parts = {}, .inner = {}};
  const auto refuse = [&] {
    if (notes.problem.empty()) notes.problem = path + ": " + s.text() + " does not fit into " + detail::schema_of<T>().text();
    return p;
  };
  constexpr Kind k = kind<T>;
  if constexpr (is_number(k)) {
    p.same = s.kind == k && s.size == sizeof(T);
    const bool wider = s.size < sizeof(T) && ((s.kind == k && (k == Kind::Int || k == Kind::Uint || k == Kind::Float)) ||
                                              (s.kind == Kind::Uint && k == Kind::Int));
    if (!p.same && !wider) return refuse();
    if (!p.same) notes.differences.push_back(path + ": " + s.text() + " becomes " + detail::schema_of<T>().text());
  } else if constexpr (k == Kind::Blob) {
    if (s.kind != k) return refuse();
    p.same = true;
  } else if constexpr (k != Kind::Struct) {
    if (s.kind != k) return refuse();
    if constexpr (k == Kind::Array)
      if (s.count != Items<T>::count) return refuse();
    p.inner.push_back(plan_for<Item<T>>(s.parts[0], path, notes));
    p.same = p.inner[0].same;
  } else {
    if (s.kind != k) return refuse();
    p.same = s.parts.size() == member_count<T>;
    std::vector<bool> used(s.parts.size());
    size_t in_run = kMaxMembers; // the last member that a run ends with
    for_members<T>([&]<size_t I>() {
      using M = Member<T, I>;
      constexpr std::string_view name = member_name<T, I>;
      const std::string where = path + "." + std::string(name);
      uint64_t at = 0;
      size_t i = 0;
      for (uint64_t end = 0; i < s.parts.size(); ++i) {
        at = up(end, s.parts[i].align);
        end = at + s.parts[i].size;
        if (s.names[i] == name) break;
      }
      if (i == s.parts.size()) {
        p.same = false;
        notes.differences.push_back(where + ": the sender does not have it");
        return;
      }
      used[i] = true;
      Plan m = plan_for<M>(s.parts[i], where, notes);
      const auto from = static_cast<uint32_t>(at);
      p.same = p.same && m.same && at == offsets<T>[I];
      if constexpr (is_flat<T>) { // then its members lie in memory as they do in the bytes
        if (m.same) {
          constexpr auto to = static_cast<uint32_t>(offsets<T>[I]);
          constexpr auto size = static_cast<uint32_t>(room<M>.size);
          // One run with the member before it, and with the gap between them. No other member can be in that gap.
          if (in_run + 1 == I && from > p.runs.back().from && from - p.runs.back().from == to - p.runs.back().to)
            p.runs.back().size = to + size - p.runs.back().to;
          else p.runs.push_back({.from = from, .to = to, .size = size});
          in_run = I;
          return;
        }
      }
      p.parts.push_back({.member = static_cast<uint32_t>(I), .from = from});
      p.inner.push_back(std::move(m));
    });
    for (size_t i = 0; i < used.size(); ++i)
      if (!used[i]) notes.differences.push_back(path + "." + s.names[i] + ": only the sender has it");
  }
  return p;
}

/// A byte that is neither 0 nor 1 is no bool, and to read it as one is undefined.
template <typename T>
void make_bools_right(std::byte *at) noexcept {
  if constexpr (has_no_bool<T>) return;
  else if constexpr (kind<T> == Kind::Bool) *at = std::byte{*at != std::byte{0}};
  else if constexpr (kind<T> == Kind::Array)
    for (size_t i = 0; i < Items<T>::count; ++i) make_bools_right<Item<T>>(at + i * room<Item<T>>.size);
  else for_members<T>([&]<size_t I>() { make_bools_right<Member<T, I>>(at + offsets<T>[I]); });
}

struct Input {
  std::span<const std::byte> bytes;
  /// Lists may still have so many bytes. Together they cannot have more than there are, so nobody can point at the same
  /// ones again and again to make a small message huge.
  uint64_t left;
  std::span<const Blob> attached;
};

template <typename N, typename T>
void widen(const std::byte *from, T &to) noexcept {
  N n;
  std::memcpy(&n, from, sizeof(N));
  to = static_cast<T>(n);
}

/// `at` + `p.size` is within the bytes.
template <typename T>
bool take(Input &in, uint64_t at, const Plan &p, T &v) {
  const std::byte *from = in.bytes.data() + at;
  if constexpr (is_flat<T>) {
    if (p.same) {
      if constexpr (has_no_bool<T>) {
        std::memcpy(static_cast<void *>(&v), from, sizeof(T));
      } else {
        std::array<std::byte, sizeof(T)> copy;
        std::memcpy(copy.data(), from, sizeof(T));
        make_bools_right<T>(copy.data());
        std::memcpy(static_cast<void *>(&v), copy.data(), sizeof(T));
      }
      return true;
    }
  }
  if constexpr (is_number(kind<T>)) {
    if (p.kind == Kind::Float) widen<float>(from, v);
    else if (p.kind == Kind::Int) p.size == 1 ? widen<int8_t>(from, v) : p.size == 2 ? widen<int16_t>(from, v) : widen<int32_t>(from, v);
    else p.size == 1 ? widen<uint8_t>(from, v) : p.size == 2 ? widen<uint16_t>(from, v) : widen<uint32_t>(from, v);
    return true;
  } else if constexpr (kind<T> == Kind::Blob) {
    std::array<uint32_t, 2> where; // NOLINT(cppcoreguidelines-pro-type-member-init): written by the next line
    std::memcpy(where.data(), from, 8);
    const auto [first, n] = where;
    if (first == kAttached) {
      if (n >= in.attached.size()) return false;
      v = in.attached[n];
      return true;
    }
    if (n > in.left || uint64_t{first} + n > in.bytes.size()) return false;
    in.left -= n;
    v = Blob::copy_of(in.bytes.subspan(first, n));
    return true;
  } else if constexpr (kind<T> == Kind::Struct) {
    if constexpr (is_flat<T>) {
      auto *const to = reinterpret_cast<std::byte *>(&v);
      for (const Plan::Run &r : p.runs) std::memcpy(to + r.to, from + r.from, r.size);
      if constexpr (!has_no_bool<T>) make_bools_right<T>(to);
    }
    if (p.parts.empty()) return true;
    size_t next = 0;
    bool ok = true;
    for_members<T>([&]<size_t I>() {
      if (!ok || next == p.parts.size() || p.parts[next].member != I) return;
      ok = take(in, at + p.parts[next].from, p.inner[next], std::get<I>(members(v)));
      ++next;
    });
    return ok;
  } else if constexpr (kind<T> == Kind::Array) {
    for (auto &item : v) {
      if (!take(in, at, p.inner[0], item)) return false;
      at += p.inner[0].size;
    }
    return true;
  } else {
    using I = Item<T>;
    std::array<uint32_t, 2> where; // NOLINT(cppcoreguidelines-pro-type-member-init): written by the next line
    std::memcpy(where.data(), from, 8);
    const auto [first, n] = where;
    const Plan &item = p.inner[0];
    if constexpr (kind<T> == Kind::Optional) v.reset();
    else v.clear();
    if (n == 0) return true;
    const uint64_t need = n * item.size; // below 2^62
    if (need > in.left || first + need > in.bytes.size()) return false;
    in.left -= need;
    if constexpr (kind<T> == Kind::Optional) {
      return n == 1 && take(in, first, item, v.emplace());
    } else {
      if constexpr (std::is_same_v<T, std::string>) {
        v.assign(reinterpret_cast<const char *>(in.bytes.data() + first), n);
        return true;
      } else {
        if constexpr (is_flat<I> && has_no_bool<I>) {
          if (item.same) {
            const std::byte *items = in.bytes.data() + first;
            if (reinterpret_cast<uintptr_t>(items) % alignof(I) == 0) { // without filling the list with zeros first
              const auto *i = reinterpret_cast<const I *>(items);
              v.assign(i, i + n);
            } else {
              v.resize(n);
              std::memcpy(static_cast<void *>(v.data()), items, need);
            }
            return true;
          }
        }
        v.resize(n);
        uint64_t at_item = first;
        for (auto &i : v) {
          if (!take(in, at_item, item, i)) return false;
          at_item += item.size;
        }
        return true;
      }
    }
  }
}

} // namespace detail

/** @brief Reads the `T` of a sender, which may be another version of it. */
template <Message T>
class Reader {
public:
  /// For a sender that has the same `T`.
  Reader() : Reader(schema_of<T>()) {}
  /// For a sender whose `T` is made of this. See `ok()`.
  explicit Reader(const Schema &sender) : plan_(detail::plan_for<T>(sender, std::string(name_of<T>()), notes_)) {}

  /// False: this sender must not be listened to.
  [[nodiscard]] bool ok() const noexcept { return notes_.problem.empty(); }
  /// Why not: "shop::Order.id: int64 does not fit into int32".
  [[nodiscard]] const std::string &problem() const noexcept { return notes_.problem; }
  /// What is not the same, but does no harm. For a log.
  [[nodiscard]] const std::vector<std::string> &differences() const noexcept { return notes_.differences; }

  /**
   * @brief `bad_message` if the bytes are none of this sender's `T`.
   *
   * Nothing in the bytes is trusted. Its lists cannot take more than the bytes there are, times how much larger an item
   * is in memory.
   *
   * @param attached What `attachments_of()` has given, if it was written without them.
   */
  [[nodiscard]] Result<T> read(std::span<const std::byte> bytes, std::span<const Blob> attached = {}) const {
    Result<T> r(std::in_place);
    if (!ok() || bytes.size() < plan_.size) return unexpected(std::make_error_code(std::errc::bad_message));
    detail::Input in{.bytes = bytes, .left = bytes.size() - plan_.size, .attached = attached};
    if (!detail::take(in, 0, plan_, *r)) return unexpected(std::make_error_code(std::errc::bad_message));
    return r;
  }

private:
  detail::Notes notes_;
  detail::Plan plan_;
};

} // namespace qbuem::msg

/** @} */
