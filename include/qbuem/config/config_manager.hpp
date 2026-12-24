#pragma once

/**
 * @file qbuem/config/config_manager.hpp
 * @brief Settings from defaults, a file and the environment, and a wrapper for secrets.
 * @defgroup qbuem_config Secure Configuration
 * @ingroup qbuem
 *
 * @code
 * namespace cfg = qbuem::config;
 * cfg::ConfigManager cm;
 * cm.set_default("server.port", 8080);
 * if (auto r = cm.load_file("app.conf"); !r) fail(r.error(), cm.error_line());
 * cm.load_env("APP_");                         // APP_SERVER_PORT=9090 → "server.port"
 *
 * auto port = cm.get<uint16_t>("server.port"); // says why if there is no such number
 * auto key  = cm.get_secret("api.key");
 * @endcode
 *
 * Whatever the order of the calls, `set()` wins over the environment, the environment over
 * files, files over defaults. Of two of the same kind the later one wins, but of two defaults the first.
 *
 * Fill a manager before threads use it. Reading from several threads is fine afterwards. To load
 * settings again, make a new manager and exchange a `shared_ptr` to it.
 * @{
 */

#include <qbuem/common.hpp>
#include <qbuem/crypto/secure_zero.hpp>

#include <cerrno>
#include <charconv>
#include <climits>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <format>
#include <functional>
#include <limits>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <variant>

#include <locale.h> // NOLINT(modernize-deprecated-headers) newlocale
#if defined(__APPLE__)
#  include <crt_externs.h>
#  include <xlocale.h>
#else
#  include <unistd.h>
#endif

namespace qbuem::config {

namespace detail {
/** Overwrite what @p v holds, and what earlier and longer contents left behind in its buffer. */
template <typename T>
void wipe(T &v) noexcept {
  if constexpr (requires { v.capacity(); v.resize(size_t{}); v.clear(); })
    v.resize(v.capacity()); // does not allocate
  if constexpr (requires { v.data(); v.size(); })
    crypto::secure_zero(const_cast<void *>(static_cast<const void *>(v.data())), v.size() * sizeof(*v.data()));
  if constexpr (requires { v.clear(); }) v.clear();
}
} // namespace detail

/**
 * @brief A value that does not get into logs by accident and is overwritten when it goes.
 *
 * It cannot be copied, `std::format` shows `[REDACTED]`, and only `reveal()` gives the value.
 * Copies that others make of the revealed value are theirs to clean up.
 *
 * @tparam T A string or a container of bytes with `data()` and `size()`.
 */
template <typename T>
  requires requires(T t) { t.data(); t.size(); }
class Secret {
public:
  Secret() = default;
  /** @param value Give it with `std::move()`; the original is overwritten then too. */
  explicit Secret(T &&value) noexcept(std::is_nothrow_move_constructible_v<T>) : value_(std::move(value)) {
    detail::wipe(value); // NOLINT(bugprone-use-after-move) short strings stay in the source
  }
  explicit Secret(const T &value) : value_(value) {}

  Secret(const Secret &) = delete;
  Secret &operator=(const Secret &) = delete;
  Secret(Secret &&o) noexcept(std::is_nothrow_move_constructible_v<T>) : value_(std::move(o.value_)) { detail::wipe(o.value_); }
  Secret &operator=(Secret &&o) noexcept(std::is_nothrow_move_assignable_v<T>) {
    if (this != &o) {
      detail::wipe(value_);
      value_ = std::move(o.value_);
      detail::wipe(o.value_);
    }
    return *this;
  }
  ~Secret() { detail::wipe(value_); }

  /** @brief The value itself. */
  [[nodiscard]] const T &reveal() const noexcept { return value_; }
  /** @brief Is there anything in it? */
  [[nodiscard]] bool has_value() const noexcept { return value_.size() != 0; }

private:
  T value_{};
};

/** @brief One setting: a number, a yes or no, or text. Text is overwritten when it goes. */
class ConfigValue {
public:
  enum class Type : uint8_t { Unset, Int, Double, Bool, String };

  ConfigValue() = default;
  /// Settings are written as they are: `set("port", 8080)`, `set("name", "x")`.
  template <std::same_as<bool> B>
  ConfigValue(B v) noexcept : v_(v) {}
  template <std::integral I>
    requires(!std::same_as<I, bool> && (std::is_signed_v<I> || sizeof(I) < sizeof(int64_t)))
  ConfigValue(I v) noexcept : v_(static_cast<int64_t>(v)) {}
  template <std::floating_point F>
  ConfigValue(F v) noexcept : v_(static_cast<double>(v)) {}
  template <typename S>
    requires std::convertible_to<const S &, std::string_view>
  ConfigValue(const S &v) : v_(std::string(std::string_view(v))) {}

  ConfigValue(const ConfigValue &) = default;
  ConfigValue(ConfigValue &&o) noexcept : v_(std::move(o.v_)) { o.wipe(); }
  ConfigValue &operator=(ConfigValue o) noexcept {
    wipe();
    v_ = std::move(o.v_);
    return *this;
  }
  ~ConfigValue() { wipe(); }

  [[nodiscard]] Type type() const noexcept { return static_cast<Type>(v_.index()); }
  [[nodiscard]] bool is_set() const noexcept { return type() != Type::Unset; }

  /** @brief The value if it is of this type, otherwise 0, false or empty. No conversion. */
  [[nodiscard]] int64_t as_int() const noexcept { return held<int64_t>(); }
  [[nodiscard]] double as_double() const noexcept { return held<double>(); }
  [[nodiscard]] bool as_bool() const noexcept { return held<bool>(); }
  [[nodiscard]] std::string_view as_string() const noexcept {
    const auto *s = std::get_if<std::string>(&v_);
    return s != nullptr ? std::string_view(*s) : std::string_view{};
  }

  /**
   * @brief The value as a @p T: an integer, `double`, `bool`, `std::string` or `std::string_view`.
   *
   * Text is read as a number or as true/yes/on/1 and false/no/off/0. All of it has to fit:
   * "80a" and "" are no numbers. Numbers do not turn into text or into yes and no.
   * @returns `result_out_of_range` if a number does not fit into T, `invalid_argument` otherwise.
   */
  template <typename T>
  [[nodiscard]] Result<T> to() const {
    const auto *text = std::get_if<std::string>(&v_);
    if constexpr (std::same_as<T, std::string_view> || std::same_as<T, std::string>) {
      if (text != nullptr) return T(*text);
    } else if constexpr (std::same_as<T, bool>) {
      if (const auto *b = std::get_if<bool>(&v_)) return *b;
      if (text != nullptr) return parse_bool(trim(*text));
    } else if constexpr (std::integral<T>) {
      if (const auto *i = std::get_if<int64_t>(&v_)) {
        if (!std::in_range<T>(*i)) return error(std::errc::result_out_of_range);
        return static_cast<T>(*i);
      }
      if (text != nullptr) return parse_integer<T>(trim(*text));
    } else {
      static_assert(std::floating_point<T>, "integers, floating point, bool, std::string and std::string_view");
      if (const auto *d = std::get_if<double>(&v_)) return static_cast<T>(*d);
      if (const auto *i = std::get_if<int64_t>(&v_)) return static_cast<T>(*i);
      if (text != nullptr) {
        const Result<double> d = parse_double(trim(*text));
        if (!d) return std::unexpected(d.error());
        return static_cast<T>(*d);
      }
    }
    return error(std::errc::invalid_argument);
  }

private:
  static std::unexpected<std::error_code> error(std::errc e) { return std::unexpected(std::make_error_code(e)); }

  template <typename T>
  [[nodiscard]] T held() const noexcept {
    const T *p = std::get_if<T>(&v_);
    return p != nullptr ? *p : T{};
  }
  void wipe() noexcept {
    if (auto *s = std::get_if<std::string>(&v_)) detail::wipe(*s);
  }

  static std::string_view trim(std::string_view s) noexcept {
    const size_t from = s.find_first_not_of(" \t");
    return from == std::string_view::npos ? std::string_view{} : s.substr(from, s.find_last_not_of(" \t") - from + 1);
  }
  static Result<bool> parse_bool(std::string_view s) {
    const auto is = [&](std::string_view word) {
      if (s.size() != word.size()) return false;
      for (size_t i = 0; i < s.size(); ++i)
        if ((s[i] >= 'A' && s[i] <= 'Z' ? static_cast<char>(s[i] | 0x20) : s[i]) != word[i]) return false;
      return true;
    };
    if (is("true") || is("yes") || is("on") || is("1")) return true;
    if (is("false") || is("no") || is("off") || is("0")) return false;
    return error(std::errc::invalid_argument);
  }
  template <typename T>
  static Result<T> parse_integer(std::string_view s) {
    if (s.starts_with('+') && !s.starts_with("+-")) s.remove_prefix(1);
    T v{};
    const auto [end, ec] = std::from_chars(s.data(), s.data() + s.size(), v);
    if (ec == std::errc::result_out_of_range) return error(ec);
    if (ec != std::errc{} || end != s.data() + s.size()) return error(std::errc::invalid_argument);
    return v;
  }
  static Result<double> parse_double(std::string_view s) {
    // from_chars() for double is missing in some libraries, strtod() follows the locale.
    static const locale_t c_locale = ::newlocale(LC_ALL_MASK, "C", nullptr);
    if (s.empty() || s.find_first_not_of("0123456789+-.eE") != std::string_view::npos) return error(std::errc::invalid_argument);
    const std::string text(s);
    char *end = nullptr;
    const double v = ::strtod_l(text.c_str(), &end, c_locale);
    if (end != text.c_str() + text.size()) return error(std::errc::invalid_argument);
    if (v > std::numeric_limits<double>::max() || v < std::numeric_limits<double>::lowest())
      return error(std::errc::result_out_of_range);
    return v;
  }

  std::variant<std::monostate, int64_t, double, bool, std::string> v_;
};

/** @brief All settings of a program. See the top of this file. */
class ConfigManager {
public:
  /** @brief The value to use if nothing else gives one. */
  void set_default(std::string_view key, ConfigValue value) { put(key, std::move(value), Source::Default); }

  /** @brief Set a value, whatever other sources say. */
  void set(std::string_view key, ConfigValue value) { put(key, std::move(value), Source::Program); }

  /**
   * @brief Take over the environment variables whose names start with @p prefix.
   *
   * The rest of the name becomes the key: small letters, `_` becomes `.`, and `__` becomes `_`.
   * With "APP_", `APP_SERVER_MAX__CONNS` sets "server.max_conns". No other thread may change the
   * environment meanwhile.
   */
  void load_env(std::string_view prefix) {
#if defined(__APPLE__)
    char **env = *::_NSGetEnviron(); // `environ` cannot be used from a shared library
#else
    char **env = ::environ;
#endif
    for (; env != nullptr && *env != nullptr; ++env) {
      std::string_view entry(*env);
      const size_t eq = entry.find('=');
      if (!entry.starts_with(prefix) || eq == std::string_view::npos || eq <= prefix.size()) continue;
      std::string key;
      for (size_t i = prefix.size(); i < eq; ++i) {
        if (entry[i] != '_') {
          key += lower(entry[i]);
        } else if (i + 1 < eq && entry[i + 1] == '_') {
          key += '_';
          ++i;
        } else {
          key += '.';
        }
      }
      put(key, ConfigValue(entry.substr(eq + 1)), Source::Environment);
    }
  }

  /**
   * @brief Take over the lines `key = value` of a file.
   *
   * Empty lines and lines that start with `#` are skipped. Keys become small letters. Spaces and
   * tabs around key and value are dropped; quotes, and `#` further on, are part of the value.
   * @returns The error of the system, or `invalid_argument` for a line that is neither: then
   *          nothing was taken over and `error_line()` tells which one it is.
   */
  [[nodiscard]] Result<void> load_file(const std::string &path) {
    error_line_ = 0;
    std::FILE *f = path.find('\0') == std::string::npos ? std::fopen(path.c_str(), "rbe") : nullptr;
    if (f == nullptr) return std::unexpected(std::error_code(errno != 0 ? errno : EINVAL, std::system_category()));
    // Through one buffer that is overwritten: it may contain secrets.
    std::string text(4096, '\0');
    size_t used = 0;
    std::setvbuf(f, nullptr, _IONBF, 0);
    for (;;) {
      const size_t n = std::fread(text.data() + used, 1, text.size() - used, f);
      used += n;
      if (n == 0) break;
      if (used == text.size()) {
        std::string larger(text.size() * 2, '\0');
        text.copy(larger.data(), used);
        detail::wipe(text);
        text = std::move(larger);
      }
    }
    const int failed = std::ferror(f) != 0 ? (errno != 0 ? errno : EIO) : 0;
    std::fclose(f);
    Result<void> r = failed != 0 ? Result<void>(std::unexpected(std::error_code(failed, std::system_category())))
                                 : load_text(std::string_view(text).substr(0, used));
    detail::wipe(text);
    return r;
  }

  /** @brief Take over settings from text, by the rules of `load_file()`. */
  [[nodiscard]] Result<void> load_text(std::string_view text) {
    error_line_ = 0;
    if (text.starts_with("\xEF\xBB\xBF")) text.remove_prefix(3);
    if (!each_line(text, [](std::string_view, std::string_view) {}))
      return std::unexpected(std::make_error_code(std::errc::invalid_argument));
    each_line(text, [&](std::string_view key, std::string_view value) {
      std::string small(key);
      for (char &c : small) c = lower(c);
      put(small, ConfigValue(value), Source::File);
    });
    return {};
  }

  /** @brief The line that `load_file()` or `load_text()` did not understand, from 1. 0 if there was none. */
  [[nodiscard]] size_t error_line() const noexcept { return error_line_; }

  /**
   * @brief The value of @p key as a @p T, see `ConfigValue::to()`.
   * @returns `no_such_file_or_directory` if there is no such key.
   * @note A `std::string_view` is valid until the key is set again or erased.
   */
  template <typename T>
  [[nodiscard]] Result<T> get(std::string_view key) const {
    const auto it = values_.find(key);
    if (it == values_.end()) return std::unexpected(std::make_error_code(std::errc::no_such_file_or_directory));
    return it->second.value.template to<T>();
  }

  /**
   * @brief The value of @p key, or @p otherwise if there is none or it is no @p T.
   *
   * This hides mistakes such as `port = 80a`. Use `get()` where they should be reported.
   */
  template <typename T>
  [[nodiscard]] T get_or(std::string_view key, T otherwise) const {
    Result<T> r = get<T>(key);
    return r ? *std::move(r) : std::move(otherwise);
  }
  [[nodiscard]] std::string_view get_or(std::string_view key, const char *otherwise) const {
    return get_or<std::string_view>(key, otherwise);
  }

  /** @brief A copy of the text of @p key that is overwritten when it goes. */
  [[nodiscard]] Result<Secret<std::string>> get_secret(std::string_view key) const {
    Result<std::string> r = get<std::string>(key);
    if (!r) return std::unexpected(r.error());
    return Secret<std::string>(*std::move(r));
  }

  [[nodiscard]] bool contains(std::string_view key) const { return values_.contains(key); }

  /** @brief Remove the value of @p key, wherever it came from. */
  void erase(std::string_view key) {
    if (const auto it = values_.find(key); it != values_.end()) values_.erase(it);
  }

  [[nodiscard]] size_t size() const noexcept { return values_.size(); }

private:
  enum class Source : uint8_t { Default, File, Environment, Program };
  struct Entry {
    ConfigValue value;
    Source source;
  };
  struct Hash {
    using is_transparent = void;
    size_t operator()(std::string_view s) const noexcept { return std::hash<std::string_view>{}(s); }
  };

  static char lower(char c) noexcept { return c >= 'A' && c <= 'Z' ? static_cast<char>(c | 0x20) : c; }

  void put(std::string_view key, ConfigValue value, Source source) {
    const auto it = values_.find(key);
    if (it == values_.end()) {
      values_.emplace(std::string(key), Entry{std::move(value), source});
    } else if (source > it->second.source || (source == it->second.source && source != Source::Default)) {
      it->second = Entry{std::move(value), source};
    }
  }

  template <typename Fn>
  bool each_line(std::string_view text, Fn &&fn) {
    constexpr std::string_view kSpace = " \t\r";
    const auto trim = [&](std::string_view s) {
      const size_t from = s.find_first_not_of(kSpace);
      return from == std::string_view::npos ? std::string_view{} : s.substr(from, s.find_last_not_of(kSpace) - from + 1);
    };
    for (size_t number = 1; !text.empty(); ++number) {
      const size_t end = text.find('\n');
      const std::string_view line = trim(text.substr(0, end));
      text = end == std::string_view::npos ? std::string_view{} : text.substr(end + 1);
      if (line.empty() || line.starts_with('#')) continue;
      const size_t eq = line.find('=');
      const std::string_view key = eq == std::string_view::npos ? std::string_view{} : trim(line.substr(0, eq));
      if (key.empty()) {
        error_line_ = number;
        return false;
      }
      fn(key, trim(line.substr(eq + 1)));
    }
    return true;
  }

  std::unordered_map<std::string, Entry, Hash, std::equal_to<>> values_;
  size_t error_line_ = 0;
};

} // namespace qbuem::config

template <typename T>
struct std::formatter<qbuem::config::Secret<T>> : std::formatter<std::string_view> {
  template <typename Context>
  auto format(const qbuem::config::Secret<T> &, Context &ctx) const {
    return std::formatter<std::string_view>::format("[REDACTED]", ctx);
  }
};

/** @} */
