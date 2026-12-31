#pragma once

/**
 * @file qbuem/core/error.hpp
 * @brief Short ways to say that something has failed, for the library itself.
 * @ingroup qbuem_core
 */

#include <cerrno>
#include <expected>
#include <system_error>

namespace qbuem::detail {

/// The error of a `Result` with one of the standard conditions.
[[nodiscard]] inline std::unexpected<std::error_code> failed(std::errc e) noexcept { return std::unexpected(std::make_error_code(e)); }

/// What the last system call says, or the number `e` of it.
[[nodiscard]] inline std::error_code system_error(int e = errno) noexcept { return {e, std::system_category()}; }

/// The same as the error of a `Result`.
[[nodiscard]] inline std::unexpected<std::error_code> system_failure(int e = errno) noexcept { return std::unexpected(system_error(e)); }

} // namespace qbuem::detail
