#include <qbuem/core/thread.hpp>

#include <algorithm>
#include <cstdint>

#include <pthread.h>
#ifdef __APPLE__
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <mach/thread_policy.h>
#else
#include <sched.h>
#endif

namespace qbuem {

std::error_code Thread::set_current_realtime(const RealTime &need) noexcept {
#ifdef __APPLE__
  mach_timebase_info_data_t base{};
  ::mach_timebase_info(&base);
  const auto ticks = [&](std::chrono::nanoseconds t) {
    const auto ns = static_cast<uint64_t>(std::clamp<int64_t>(t.count(), 0, 4'000'000'000));
    return static_cast<uint32_t>(std::min<uint64_t>(ns * base.denom / base.numer, UINT32_MAX));
  };
  thread_time_constraint_policy_data_t p{ticks(need.period), ticks(need.work), ticks(need.within), 1};
  const kern_return_t r = ::thread_policy_set(::pthread_mach_thread_np(::pthread_self()), THREAD_TIME_CONSTRAINT_POLICY,
                                              reinterpret_cast<thread_policy_t>(&p), THREAD_TIME_CONSTRAINT_POLICY_COUNT);
  return r == KERN_SUCCESS ? std::error_code{} : std::make_error_code(std::errc::invalid_argument);
#else
  sched_param p{};
  p.sched_priority = need.priority;
  int policy = SCHED_FIFO;
#ifdef SCHED_RESET_ON_FORK
  policy |= SCHED_RESET_ON_FORK; // threads that it starts are ordinary ones
#endif
  return {::pthread_setschedparam(::pthread_self(), policy, &p), std::system_category()};
#endif
}

} // namespace qbuem
