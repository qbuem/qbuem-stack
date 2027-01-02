#include <qbuem/core/reactor.hpp>
#include <qbuem/core/task.hpp>

namespace qbuem {

static thread_local Reactor *thread_reactor = nullptr;

Reactor *Reactor::current() { return thread_reactor; }

void Reactor::set_current(Reactor *r) {
  thread_reactor = r;
  // A reactor without a dispatcher belongs to somebody else, who has to keep it long enough.
  const bool counts = r != nullptr && r->detached_ != nullptr;
  detail::t_counters = counts ? detail::Counters{.detached = r->detached_, .held = &r->held_} : detail::Counters{};
}

} // namespace qbuem
