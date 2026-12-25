#pragma once
// Just enough JSON for the examples, so that they need no library. For a program of your own take a real one, such as qbuem-json.
//
//   struct User { std::string name; int age = 0; };
//   JSON_FIELDS(User, name, age)      all members, in their order
//
//   std::string text = to_json(user);
//   User u = from_json<User>(text);   what is missing stays as it is; std::invalid_argument if it is no JSON or of another type

#include <qbuem/core/json_object.hpp>
#include <qbuem/core/text.hpp>

#include <charconv>
#include <cmath>
#include <concepts>
#include <cstdint>
#include <cstdlib>
#include <format>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <vector>

#define JSON_FIELDS(Type, ...)                                                                       \
  inline auto json_fields(Type &object) {                                                            \
    auto &[__VA_ARGS__] = object;                                                                    \
    return std::tie(__VA_ARGS__);                                                                    \
  }                                                                                                  \
  constexpr std::string_view json_names(const Type * /*unused*/) { return #__VA_ARGS__; }

template <typename T>
concept JsonObject = requires(T &v) { json_fields(v); };

/// Calls f(name, member) for each.
template <JsonObject T, typename F>
void each_json_field(T &object, F &&f) {
  std::string_view names = json_names(&object);
  const auto next = [&names] {
    const size_t comma = names.find(',');
    const std::string_view name = names.substr(0, comma);
    names.remove_prefix(comma == std::string_view::npos ? names.size() : names.find_first_not_of(" \n", comma + 1));
    return name;
  };
  std::apply([&](auto &...member) { (f(next(), member), ...); }, json_fields(object));
}

template <typename T>
void append_as_json(std::string &out, const T &v) {
  if constexpr (std::is_same_v<T, bool>) {
    out += v ? "true" : "false";
  } else if constexpr (std::is_enum_v<T>) {
    out += std::to_string(static_cast<int64_t>(v));
  } else if constexpr (std::is_floating_point_v<T>) {
    out += std::isfinite(v) ? std::format("{}", v) : "null";
  } else if constexpr (std::is_integral_v<T>) {
    out += std::to_string(v);
  } else if constexpr (std::is_convertible_v<const T &, std::string_view>) {
    out += '"';
    qbuem::detail::append_json(out, v);
    out += '"';
  } else if constexpr (JsonObject<T>) {
    char before = '{';
    each_json_field(const_cast<T &>(v), [&](std::string_view name, const auto &member) { // only read
      out += before;
      before = ',';
      append_as_json(out, name);
      out += ':';
      append_as_json(out, member);
    });
    out += '}';
  } else {
    out += '[';
    for (bool first = true; const auto &e : v) {
      if (!first) out += ',';
      first = false;
      append_as_json(out, e);
    }
    out += ']';
  }
}

template <typename T>
std::string to_json(const T &v) {
  std::string out;
  append_as_json(out, v);
  return out;
}

/// `raw` is one value that has been checked to be JSON.
template <typename T>
void read_json_value(std::string_view raw, T &v) {
  const auto must = [](bool ok) {
    if (!ok) throw std::invalid_argument("JSON of another type");
  };
  if (raw == "null") return;
  if constexpr (std::is_same_v<T, bool>) {
    must(raw == "true" || raw == "false");
    v = raw == "true";
  } else if constexpr (std::is_enum_v<T>) {
    std::underlying_type_t<T> n{};
    read_json_value(raw, n);
    v = static_cast<T>(n);
  } else if constexpr (std::is_floating_point_v<T>) {
    must(raw[0] == '-' || (raw[0] >= '0' && raw[0] <= '9'));
    v = static_cast<T>(std::strtod(std::string(raw).c_str(), nullptr));
  } else if constexpr (std::is_integral_v<T>) {
    const auto [end, error] = std::from_chars(raw.data(), raw.data() + raw.size(), v);
    must(error == std::errc{} && end == raw.data() + raw.size());
  } else if constexpr (std::is_same_v<T, std::string>) {
    auto text = qbuem::detail::json_string(raw);
    must(text.has_value());
    v = std::move(*text);
  } else if constexpr (JsonObject<T>) {
    must(qbuem::detail::json_members(raw, [&](std::string_view name, std::string_view value) {
      each_json_field(v, [&](std::string_view known, auto &member) {
        if (known == name) read_json_value(value, member);
      });
      return true;
    }));
  } else {
    v.clear();
    must(qbuem::detail::json_elements(raw, [&](std::string_view e) {
      read_json_value(e, v.emplace_back());
      return true;
    }));
  }
}

/// `text` has to be an object, `{...}`.
template <JsonObject T>
T from_json(std::string_view text) {
  T v{};
  read_json_value(text, v);
  return v;
}
