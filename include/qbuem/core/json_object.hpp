#pragma once

/**
 * @file qbuem/core/json_object.hpp
 * @brief Reads the members of small JSON objects, such as the parts of a JWT.
 * @ingroup qbuem_core
 *
 * Not a JSON library: use qbuem-json for data of your own. This is for the few places
 * where qbuem-stack has to look into JSON itself, some of them before it knows who
 * sent it. It checks all of the text by RFC 8259 and only then lets anybody act on it,
 * and it knows the members of the object from those of objects inside it.
 */

#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <string_view>

#include <qbuem/core/text.hpp>

namespace qbuem::detail {

class JsonScanner {
public:
  static constexpr int kMaxDepth = 32;

  explicit JsonScanner(std::string_view text) noexcept
      : p_(text.data()), end_(text.data() + text.size()) {}

  void space() noexcept {
    while (p_ != end_ && (*p_ == ' ' || *p_ == '\t' || *p_ == '\n' || *p_ == '\r'))
      ++p_;
  }
  [[nodiscard]] bool take(char c) noexcept {
    if (p_ == end_ || *p_ != c)
      return false;
    ++p_;
    return true;
  }
  [[nodiscard]] bool at_end() const noexcept { return p_ == end_; }
  [[nodiscard]] const char *position() const noexcept { return p_; }

  [[nodiscard]] bool string() noexcept {
    if (!take('"'))
      return false;
    while (p_ != end_) {
      const char c = *p_++;
      if (c == '"')
        return true;
      if (static_cast<unsigned char>(c) < 0x20)
        return false;
      if (c != '\\')
        continue;
      if (p_ == end_)
        return false;
      const char e = *p_++;
      if (e == 'u') {
        for (int i = 0; i < 4; ++i)
          if (p_ == end_ || hex(*p_++) < 0)
            return false;
      } else if (std::string_view("\"\\/bfnrt").find(e) == std::string_view::npos) {
        return false;
      }
    }
    return false;
  }

  [[nodiscard]] bool number() noexcept {
    (void)take('-');
    if (!take('0') && !digits())
      return false;
    if (take('.') && !digits())
      return false;
    if (take('e') || take('E')) {
      if (!take('+'))
        (void)take('-');
      return digits();
    }
    return true;
  }

  [[nodiscard]] bool value(int depth = 0) noexcept {
    if (p_ == end_ || depth > kMaxDepth)
      return false;
    switch (*p_) {
    case '"':
      return string();
    case '{':
      return list('{', '}', depth);
    case '[':
      return list('[', ']', depth);
    case 't':
      return word("true");
    case 'f':
      return word("false");
    case 'n':
      return word("null");
    default:
      return number();
    }
  }

  [[nodiscard]] static int hex(char c) noexcept {
    if (c >= '0' && c <= '9')
      return c - '0';
    if (c >= 'a' && c <= 'f')
      return c - 'a' + 10;
    return c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
  }

private:
  [[nodiscard]] bool digits() noexcept {
    const char *from = p_;
    while (p_ != end_ && *p_ >= '0' && *p_ <= '9')
      ++p_;
    return p_ != from;
  }
  [[nodiscard]] bool word(std::string_view w) noexcept {
    if (!std::string_view(p_, static_cast<size_t>(end_ - p_)).starts_with(w))
      return false;
    p_ += w.size();
    return true;
  }
  [[nodiscard]] bool list(char open, char close, int depth) noexcept {
    (void)take(open);
    space();
    if (take(close))
      return true;
    do {
      space();
      if (open == '{') {
        if (!string())
          return false;
        space();
        if (!take(':'))
          return false;
        space();
      }
      if (!value(depth + 1))
        return false;
      space();
    } while (take(','));
    return take(close);
  }

  const char *p_;
  const char *end_;
};

/** The text of a JSON string that `JsonScanner` has accepted, or nothing if @p raw is no string
 *  or has half of a surrogate pair. */
[[nodiscard]] inline std::optional<std::string> json_string(std::string_view raw) {
  if (raw.size() < 2 || raw.front() != '"')
    return std::nullopt;
  raw = raw.substr(1, raw.size() - 2);
  if (raw.find('\\') == std::string_view::npos)
    return std::string(raw);
  std::string out;
  out.reserve(raw.size());
  const auto unit = [&raw](size_t at) -> uint32_t {
    uint32_t v = 0;
    for (size_t i = 0; i < 4; ++i)
      v = v << 4 | static_cast<uint32_t>(JsonScanner::hex(raw[at + i]));
    return v;
  };
  for (size_t i = 0; i < raw.size(); ++i) {
    if (raw[i] != '\\') {
      out += raw[i];
      continue;
    }
    const char e = raw[++i];
    if (e != 'u') {
      constexpr std::string_view kFrom = "bfnrt";
      const size_t at = kFrom.find(e);
      out += at == std::string_view::npos ? e : "\b\f\n\r\t"[at];
      continue;
    }
    uint32_t c = unit(i + 1);
    i += 4;
    if (c >= 0xDC00 && c < 0xE000)
      return std::nullopt;
    if (c >= 0xD800 && c < 0xDC00) {
      if (raw.size() - i <= 6 || raw[i + 1] != '\\' || raw[i + 2] != 'u')
        return std::nullopt;
      const uint32_t low = unit(i + 3);
      if (low < 0xDC00 || low >= 0xE000)
        return std::nullopt;
      c = 0x10000 + ((c - 0xD800) << 10) + (low - 0xDC00);
      i += 6;
    }
    if (c < 0x80) {
      out += static_cast<char>(c);
    } else if (c < 0x800) {
      out += static_cast<char>(0xC0 | c >> 6);
      out += static_cast<char>(0x80 | (c & 63));
    } else {
      if (c < 0x10000) {
        out += static_cast<char>(0xE0 | c >> 12);
      } else {
        out += static_cast<char>(0xF0 | c >> 18);
        out += static_cast<char>(0x80 | (c >> 12 & 63));
      }
      out += static_cast<char>(0x80 | (c >> 6 & 63));
      out += static_cast<char>(0x80 | (c & 63));
    }
  }
  return out;
}

/** A JSON number that `JsonScanner` has accepted, rounded towards zero. Numbers that do not fit
 *  become the largest or smallest one. Nothing if @p raw is no number. */
[[nodiscard]] inline std::optional<int64_t> json_integer(std::string_view raw) noexcept {
  const bool negative = raw.starts_with('-');
  if (negative)
    raw.remove_prefix(1);
  if (raw.empty() || raw[0] < '0' || raw[0] > '9')
    return std::nullopt;
  constexpr uint64_t kMax = std::numeric_limits<int64_t>::max();
  uint64_t v = 0;     // the first 18 digits
  int64_t scale = 0;  // and how many times 10 they have to be taken
  bool fraction = false;
  size_t i = 0;
  for (; i < raw.size() && raw[i] != 'e' && raw[i] != 'E'; ++i) {
    if (raw[i] == '.') {
      fraction = true;
    } else if (v < 100'000'000'000'000'000ULL) {
      v = v * 10 + static_cast<uint64_t>(raw[i] - '0');
      scale -= fraction ? 1 : 0;
    } else if (!fraction && v <= (kMax - static_cast<uint64_t>(raw[i] - '0')) / 10) {
      v = v * 10 + static_cast<uint64_t>(raw[i] - '0');
    } else {
      scale += fraction ? 0 : 1;
    }
  }
  if (i < raw.size()) {
    const bool down = raw[++i] == '-';
    if (raw[i] == '-' || raw[i] == '+')
      ++i;
    int64_t e = 0;
    for (; i < raw.size(); ++i)
      e = e < 100'000 ? e * 10 + (raw[i] - '0') : e;
    scale += down ? -e : e;
  }
  for (; scale < 0 && v != 0; ++scale)
    v /= 10;
  for (; scale > 0 && v != 0; --scale) {
    if (v >= kMax / 10) {
      v = kMax;
      break;
    }
    v *= 10;
  }
  return negative ? -static_cast<int64_t>(v) : static_cast<int64_t>(v);
}

/**
 * Calls @p f with the name and the raw value of each member of the object @p text.
 * @returns false if @p text is not one well-formed JSON object, or as soon as @p f returns
 *          false. Members may have been reported before that.
 */
template <typename F>
[[nodiscard]] bool json_members(std::string_view text, F &&f) {
  if (!valid_utf8(text))
    return false;
  JsonScanner s(text);
  s.space();
  if (!s.take('{'))
    return false;
  s.space();
  if (!s.take('}')) {
    do {
      s.space();
      const char *from = s.position();
      if (!s.string())
        return false;
      const std::string_view raw_name(from, static_cast<size_t>(s.position() - from));
      s.space();
      if (!s.take(':'))
        return false;
      s.space();
      from = s.position();
      if (!s.value(1))
        return false;
      const std::string_view raw(from, static_cast<size_t>(s.position() - from));
      if (raw_name.find('\\') == std::string_view::npos) {
        if (!f(raw_name.substr(1, raw_name.size() - 2), raw))
          return false;
      } else {
        const auto name = json_string(raw_name);
        if (!name || !f(std::string_view(*name), raw))
          return false;
      }
      s.space();
    } while (s.take(','));
    if (!s.take('}'))
      return false;
  }
  s.space();
  return s.at_end();
}

/** Calls @p f with each raw element of the array @p raw, a value from `json_members()`. */
template <typename F>
[[nodiscard]] bool json_elements(std::string_view raw, F &&f) {
  JsonScanner s(raw);
  if (!s.take('['))
    return false;
  s.space();
  if (s.take(']'))
    return true;
  do {
    s.space();
    const char *from = s.position();
    if (!s.value(1) || !f(std::string_view(from, static_cast<size_t>(s.position() - from))))
      return false;
    s.space();
  } while (s.take(','));
  return s.take(']');
}

/** The raw value of the member @p name of @p text; nothing if there is none, if there are two,
 *  or if @p text is not one well-formed JSON object. */
[[nodiscard]] inline std::optional<std::string_view> json_member(std::string_view text,
                                                                 std::string_view name) {
  std::optional<std::string_view> found;
  const bool ok = json_members(text, [&](std::string_view n, std::string_view raw) {
    if (n != name)
      return true;
    if (found)
      return false;
    found = raw;
    return true;
  });
  return ok ? found : std::nullopt;
}

} // namespace qbuem::detail
