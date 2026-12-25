#pragma once

/**
 * @file qbuem/version.hpp
 * @brief The version of the library. CMakeLists.txt reads it from here.
 * @defgroup qbuem_version Version
 *
 * Semantic versioning: another major version may need changes in your code. CHANGELOG.md says which.
 * @{
 */

#include <string_view>

#define QBUEM_VERSION_MAJOR 3
#define QBUEM_VERSION_MINOR 0
#define QBUEM_VERSION_PATCH 0
#define QBUEM_VERSION_STRING "3.0.0"

namespace qbuem {

/** @brief The same as constants. */
struct Version {
  /// Changes when programs have to be changed.
  static constexpr int major = QBUEM_VERSION_MAJOR;
  /// Changes with new functions.
  static constexpr int minor = QBUEM_VERSION_MINOR;
  /// Changes with corrections.
  static constexpr int patch = QBUEM_VERSION_PATCH;
  /// Such as "3.0.0".
  static constexpr std::string_view string = QBUEM_VERSION_STRING;
};

} // namespace qbuem

/** @} */
