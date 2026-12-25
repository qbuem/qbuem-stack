#pragma once

/// @file qbuem/core/number.hpp
/// @brief Floating-point numbers from text, the same everywhere. Used inside the library.

#include <qbuem/common.hpp>

#include <cstdlib>
#include <limits>
#include <string>
#include <string_view>
#include <system_error>

#include <locale.h> // NOLINT(modernize-deprecated-headers) newlocale
#ifdef __APPLE__
#  include <xlocale.h>
#endif

namespace qbuem::detail {

/// All of `s` as a decimal number. `invalid_argument` if it is none, `result_out_of_range` if it is too large.
[[nodiscard]] inline Result<double> parse_double(std::string_view s) {
  // from_chars() for double is there from macOS 26 on only, strtod() follows the locale.
  static const locale_t c_locale = ::newlocale(LC_ALL_MASK, "C", nullptr);
  const auto error = [](std::errc e) { return std::unexpected(std::make_error_code(e)); };
  if (s.empty() || s.find_first_not_of("0123456789+-.eE") != std::string_view::npos) return error(std::errc::invalid_argument);
  const std::string text(s);
  char *end = nullptr;
  const double v = ::strtod_l(text.c_str(), &end, c_locale);
  if (end != text.c_str() + text.size()) return error(std::errc::invalid_argument);
  if (v > std::numeric_limits<double>::max() || v < std::numeric_limits<double>::lowest()) return error(std::errc::result_out_of_range);
  return v;
}

} // namespace qbuem::detail
