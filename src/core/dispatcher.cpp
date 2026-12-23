#include <qbuem/core/dispatcher.hpp>
#include <qbuem/core/thread.hpp>

#include <qbuem/core/platform_reactor.hpp>
#ifdef QBUEM_HAS_IOURING
#include <qbuem/core/io_uring_reactor.hpp>
#endif

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <system_error>

namespace qbuem {

namespace {
// Wrap a spawned task so the in-flight counter drops when it completes. NO
// captures: the task is owned by the coroutine frame as a parameter, so this is
// not the use-after-scope-prone capturing-IIFE pattern (and passes
// tool/check_coro_spawn.sh, which only flags `[capture]` spawn lambdas).
Task<void> tracked_spawn(Task<void> task, std::atomic<size_t> *counter) {
  co_await std::move(task);
  counter->fetch_sub(1, std::memory_order_acq_rel);
}
} // namespace

std::unique_ptr<Reactor> make_reactor([[maybe_unused]] ReactorKind kind) {
#ifdef QBUEM_HAS_IOURING
  if (kind == ReactorKind::IoUring) {
    try {
      return std::make_unique<IOUringReactor>();
    } catch (const std::system_error &) { // NOLINT(bugprone-empty-catch): use the default
    }
  }
#endif
  return std::make_unique<PlatformReactor>();
}

Dispatcher::Dispatcher(size_t thread_count, ReactorKind kind) {
  thread_count = std::max<size_t>(thread_count, 1); // hardware_concurrency() may be 0
  reactors_.reserve(thread_count);
  for (size_t i = 0; i < thread_count; ++i) reactors_.push_back(make_reactor(kind));
}

Dispatcher::~Dispatcher() {
  // What is left on one reactor may post to another, so all of them have to be there still.
  for (int round = 0; round < 64; ++round) {
    size_t n = 0;
    for (auto &r : reactors_) n += r->run_leftovers();
    if (n == 0) break;
  }
}

void Dispatcher::run() {
  std::vector<qbuem::Thread> threads;
  threads.reserve(reactors_.size());
  for (auto &r : reactors_) {
    threads.emplace_back([this, reactor = r.get()] {
      qbuem::Thread::set_current_name("qbuem-reactor"); // visible in top -H and debuggers
      qbuem::Thread::set_current_timer_slack(std::chrono::nanoseconds(1));
      Reactor::set_current(reactor);
      while (!stopped_.load(std::memory_order_acquire)) {
        if (const auto n = reactor->poll(-1); !n) {
          // Nothing a retry could mend. Say so and end, instead of spinning in silence.
          std::fprintf(stderr, "qbuem: the %s reactor failed: %s\n", reactor->name().data(),
                       n.error().message().c_str());
          stop();
        }
      }
      Reactor::set_current(nullptr);
    });
  }
  threads.clear(); // joins
  stopped_.store(false, std::memory_order_release); // may run again
}

void Dispatcher::stop() {
  stopped_.store(true, std::memory_order_release);
  for (auto &r : reactors_) r->stop();
}

Result<void> Dispatcher::register_listener(int fd,
                                           EventCallback callback) {
  if (reactors_.empty()) {
    return std::unexpected(std::make_error_code(std::errc::no_such_device));
  }
  return reactors_[0]->register_event(fd, EventType::Read, std::move(callback));
}

Result<void> Dispatcher::register_listener_at(int fd, size_t reactor_idx,
                                               EventCallback callback) {
  if (reactor_idx >= reactors_.size()) {
    return std::unexpected(std::make_error_code(std::errc::invalid_argument));
  }
  return reactors_[reactor_idx]->register_event(fd, EventType::Read,
                                                 std::move(callback));
}

Reactor *Dispatcher::get_worker_reactor(int fd) {
  return reactors_[fd % reactors_.size()].get();
}

void Dispatcher::post(PostCallback fn) {
  if (reactors_.empty())
    return;
  size_t idx = next_post_idx_.fetch_add(1, std::memory_order_relaxed) %
               reactors_.size();
  reactors_[idx]->post(std::move(fn));
}

void Dispatcher::post_to(size_t reactor_idx, PostCallback fn) {
  if (reactor_idx < reactors_.size())
    reactors_[reactor_idx]->post(std::move(fn));
}

void Dispatcher::spawn(Task<void> task) {
  if (reactors_.empty())
    return;
  in_flight_.fetch_add(1, std::memory_order_relaxed);
  Task<void> wrapped = tracked_spawn(std::move(task), &in_flight_);
  auto h = wrapped.handle;
  wrapped.detach();
  size_t idx = next_post_idx_.fetch_add(1, std::memory_order_relaxed) %
               reactors_.size();
  reactors_[idx]->post([h]() mutable { h.resume(); });
}

void Dispatcher::spawn_on(size_t reactor_idx, Task<void> task) {
  if (reactor_idx >= reactors_.size())
    return;
  in_flight_.fetch_add(1, std::memory_order_relaxed);
  Task<void> wrapped = tracked_spawn(std::move(task), &in_flight_);
  auto h = wrapped.handle;
  wrapped.detach();
  reactors_[reactor_idx]->post([h]() mutable { h.resume(); });
}

size_t Dispatcher::drain(std::chrono::milliseconds timeout) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (in_flight_.load(std::memory_order_acquire) > 0 &&
         std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds{1});
  }
  const size_t remaining = in_flight_.load(std::memory_order_acquire);
  stop();
  return remaining;
}

} // namespace qbuem
