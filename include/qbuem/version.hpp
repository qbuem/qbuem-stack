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
  static constexpr int major = QBUEM_VERSION_MAJOR;
  static constexpr int minor = QBUEM_VERSION_MINOR;
  static constexpr int patch = QBUEM_VERSION_PATCH;
  static constexpr std::string_view string = QBUEM_VERSION_STRING;
};

} // namespace qbuem

/** @} */
