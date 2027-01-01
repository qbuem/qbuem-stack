#include <qbuem/core/reactor.hpp>

namespace qbuem {

static thread_local Reactor *thread_reactor = nullptr;

Reactor *Reactor::current() { return thread_reactor; }

std::atomic<std::size_t> *detail::detached_here() noexcept { return thread_reactor != nullptr ? thread_reactor->detached_ : nullptr; }
// A reactor without a dispatcher belongs to somebody else, who has to keep it long enough.
std::atomic<std::size_t> *detail::held_here() noexcept { return thread_reactor != nullptr && thread_reactor->detached_ != nullptr ? &thread_reactor->held_ : nullptr; }

void Reactor::set_current(Reactor *r) { thread_reactor = r; }

} // namespace qbuem
