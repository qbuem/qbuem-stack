#pragma once

/**
 * @file qbuem/core/platform_reactor.hpp
 * @brief Chooses the reactor.
 * @ingroup qbuem_core
 *
 * kqueue on macOS and the BSDs, epoll on Linux. io_uring is there if the library was built with
 * liburing, and has to be asked for: where it is allowed at all, it is not faster in general.
 */

#include <qbuem/core/reactor.hpp>

#include <memory>

#if defined(__linux__)
#  include <qbuem/core/epoll_reactor.hpp>
#else
#  include <qbuem/core/kqueue_reactor.hpp>
#endif

namespace qbuem {

/** @brief The default reactor of the platform. */
#if defined(__linux__)
using PlatformReactor = EpollReactor;
#else
using PlatformReactor = KqueueReactor;
#endif

/** @brief What a `Dispatcher` waits with. */
enum class ReactorKind : uint8_t {
  Default, ///< `PlatformReactor`
  IoUring  ///< `IOUringReactor`, or the default if the build or the system does not have it
};

/**
 * @brief Create a reactor.
 *
 * io_uring is often switched off: in containers, by a sandbox or by the administrator. The
 * program then runs on the default. `Reactor::name()` tells which one it is.
 */
[[nodiscard]] std::unique_ptr<Reactor> make_reactor(ReactorKind kind = ReactorKind::Default);

} // namespace qbuem
