#pragma once
// What the server reads from paths and header fields, which anyone may have written. Not installed.

#include <qbuem/http/request.hpp>
#include <qbuem/url.hpp>

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <string_view>
#include <system_error>

namespace qbuem::http_fields {

// `Range: bytes=...` with one range (RFC 9110 §14). Several, or nonsense, mean the whole body.
struct ByteRange {
  enum class Kind : uint8_t { None, Part, Unsatisfiable } kind = Kind::None;
  uint64_t first = 0;
  uint64_t size = 0;
};

inline ByteRange parse_range(std::string_view header, uint64_t total) noexcept {
  if (header.size() < 6 || !ascii_iequals(header.substr(0, 6), "bytes=")) return {};
  const std::string_view spec = trim_ows(header.substr(6));
  const size_t dash = spec.find('-');
  if (dash == std::string_view::npos) return {};
  const auto number = [](std::string_view s) -> std::optional<uint64_t> {
    uint64_t n = 0;
    const auto [end, ec] = std::from_chars(s.data(), s.data() + s.size(), n);
    if (s.empty() || end != s.data() + s.size() || ec != std::errc{}) return std::nullopt;
    return n;
  };
  const std::string_view from = spec.substr(0, dash);
  const std::string_view to = spec.substr(dash + 1);
  if (from.empty()) { // the last n bytes
    const auto n = number(to);
    if (!n) return {};
    if (*n == 0 || total == 0) return {.kind = ByteRange::Kind::Unsatisfiable};
    const uint64_t size = std::min(*n, total);
    return {.kind = ByteRange::Kind::Part, .first = total - size, .size = size};
  }
  const auto first = number(from);
  const auto last = to.empty() ? std::optional<uint64_t>(std::numeric_limits<uint64_t>::max()) : number(to);
  if (!first || !last || *last < *first) return {};
  if (*first >= total) return {.kind = ByteRange::Kind::Unsatisfiable};
  return {.kind = ByteRange::Kind::Part, .first = *first, .size = std::min(*last, total - 1) - *first + 1};
}

// If-None-Match (RFC 9110 §13.1.2): a list, compared without regard to weakness.
inline bool etag_matches(std::string_view list, std::string_view etag) noexcept {
  const auto strip = [](std::string_view s) { return s.starts_with("W/") ? s.substr(2) : s; };
  etag = strip(etag);
  while (!list.empty()) {
    const size_t comma = std::min(list.find(','), list.size());
    const std::string_view one = trim_ows(list.substr(0, comma));
    if (one == "*" || strip(one) == etag) return true;
    list.remove_prefix(std::min(comma + 1, list.size()));
  }
  return false;
}

/// The characters of a path as a file system takes them: decoded, without "//" and "/./", and small.
class PlainPath {
public:
  explicit PlainPath(std::string_view s) noexcept : rest_(s) {}
  /// -1 at the end.
  int next() noexcept {
    while (!rest_.empty()) {
      const int c = take(rest_);
      if (last_ == '/' && c == '/') continue;
      if (last_ == '/' && c == '.') {
        std::string_view after = rest_;
        if (after.empty() || take(after) == '/') continue;
      }
      last_ = c;
      return c >= 'A' && c <= 'Z' ? c + 32 : c;
    }
    return -1;
  }

private:
  static int take(std::string_view &s) noexcept {
    int c = static_cast<unsigned char>(s.front());
    size_t used = 1;
    if (c == '%' && s.size() > 2) {
      const int high = detail::hex_digit(s[1]);
      const int low = detail::hex_digit(s[2]);
      if (high >= 0 && low >= 0) {
        c = high * 16 + low;
        used = 3;
      }
    }
    s.remove_prefix(used);
    return c;
  }
  std::string_view rest_;
  int last_ = 0;
};

/// Whether the path is `prefix` or below it, however somebody writes it: "/a", "/a/b", "//a/b", "/%61/b" and "/A" are
/// below "/a", "/ab" is not. ".." has been refused before.
inline bool is_under(std::string_view path, std::string_view prefix) noexcept {
  while (prefix.ends_with('/')) prefix.remove_suffix(1);
  PlainPath p(path);
  PlainPath q(prefix);
  while (true) {
    const int want = q.next();
    const int c = p.next();
    if (want < 0) return prefix.empty() || c < 0 || c == '/';
    if (c != want) return false;
  }
}

/// Whether a part of the path is "..", also for those who decode it first: "%2e." and "..%2f" are the same.
inline bool climbs_out(std::string_view path) noexcept {
  const size_t percent = path.find('%');
  if (percent == std::string_view::npos && path.find("..") == std::string_view::npos) return false;
  size_t dots = 0;    // of this part
  bool others = false;
  for (size_t i = 0; i < path.size(); ++i) {
    char c = path[i];
    if (c == '%' && i + 2 < path.size()) {
      const int high = detail::hex_digit(path[i + 1]);
      const int low = detail::hex_digit(path[i + 2]);
      if (high >= 0 && low >= 0) {
        c = static_cast<char>(high * 16 + low);
        i += 2;
      }
    }
    if (c == '/') {
      if (dots == 2 && !others) return true;
      dots = 0;
      others = false;
    } else if (c == '.') {
      ++dots;
    } else {
      others = true;
    }
  }
  return dots == 2 && !others;
}

} // namespace qbuem::http_fields
