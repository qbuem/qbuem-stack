#include <qbuem/core/reactor.hpp>

namespace qbuem {

static thread_local Reactor *thread_reactor = nullptr;

Reactor *Reactor::current() { return thread_reactor; }

std::atomic<std::size_t> *detail::detached_here() noexcept { return thread_reactor != nullptr ? thread_reactor->detached_ : nullptr; }

void Reactor::set_current(Reactor *r) { thread_reactor = r; }

} // namespace qbuem
