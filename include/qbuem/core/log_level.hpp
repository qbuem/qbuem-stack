#pragma once

/**
 * @file qbuem/core/log_level.hpp
 * @brief What all loggers have in common.
 * @ingroup qbuem_core
 */

#include <cstdint>
#include <string_view>

namespace qbuem {

/// How important a message is, from the least to the most.
enum class LogLevel : uint8_t { Trace, Debug, Info, Warn, Error, Fatal };

/** @brief Five characters. */
[[nodiscard]] constexpr std::string_view level_str(LogLevel l) noexcept {
  switch (l) {
  case LogLevel::Trace: return "TRACE";
  case LogLevel::Debug: return "DEBUG";
  case LogLevel::Info: return "INFO ";
  case LogLevel::Warn: return "WARN ";
  case LogLevel::Error: return "ERROR";
  case LogLevel::Fatal: return "FATAL";
  }
  return "?????";
}

/** @brief One line for each record, as text or as a JSON object. */
enum class LogFormat : uint8_t { Text, Json };

} // namespace qbuem
