#pragma once

/**
 * @file qbuem/msg/errors.hpp
 * @brief Errors as numbers that mean the same on all systems.
 * @ingroup qbuem_msg
 */

#include <array>
#include <cstddef>
#include <cstdint>
#include <system_error>

namespace qbuem::msg::detail {

// Numbers of errors are not the same on all systems: a place in this list is. Only add at the end.
inline constexpr std::array kErrors{
    std::errc::io_error, std::errc::address_in_use, std::errc::already_connected, std::errc::argument_list_too_long,
    std::errc::argument_out_of_domain, std::errc::bad_address, std::errc::bad_file_descriptor, std::errc::bad_message,
    std::errc::broken_pipe, std::errc::connection_aborted, std::errc::connection_already_in_progress, std::errc::connection_refused,
    std::errc::connection_reset, std::errc::device_or_resource_busy, std::errc::directory_not_empty, std::errc::file_exists,
    std::errc::file_too_large, std::errc::function_not_supported, std::errc::host_unreachable, std::errc::illegal_byte_sequence,
    std::errc::interrupted, std::errc::invalid_argument, std::errc::invalid_seek, std::errc::is_a_directory, std::errc::message_size,
    std::errc::network_down, std::errc::network_unreachable, std::errc::no_buffer_space, std::errc::no_lock_available,
    std::errc::no_space_on_device, std::errc::no_such_device, std::errc::no_such_file_or_directory, std::errc::no_such_process,
    std::errc::not_a_directory, std::errc::not_connected, std::errc::not_enough_memory, std::errc::not_supported,
    std::errc::operation_canceled, std::errc::operation_in_progress, std::errc::operation_not_permitted,
    std::errc::owner_dead, std::errc::permission_denied, std::errc::protocol_error, std::errc::protocol_not_supported,
    std::errc::read_only_file_system, std::errc::resource_deadlock_would_occur, std::errc::resource_unavailable_try_again,
    std::errc::result_out_of_range, std::errc::state_not_recoverable, std::errc::timed_out, std::errc::too_many_files_open,
    std::errc::value_too_large};

/// An error of a category of your own arrives as `io_error`.
inline uint32_t number_of(std::error_code e) noexcept {
  for (size_t i = 0; i < kErrors.size(); ++i)
    if (e == kErrors[i]) return static_cast<uint32_t>(i);
  return 0;
}
inline std::error_code error_with(uint32_t number) noexcept { return std::make_error_code(number < kErrors.size() ? kErrors[number] : kErrors[0]); }

} // namespace qbuem::msg::detail
