#include <qbuem/core/dispatcher.hpp>
#include <qbuem/core/ticks.hpp>
#include <qbuem/core/thread.hpp>

#include <qbuem/core/platform_reactor.hpp>
#ifdef QBUEM_HAS_IOURING
#include <qbuem/core/io_uring_reactor.hpp>
#endif

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <memory>
#include <mutex>
#include <system_error>
#include <utility>

namespace qbuem {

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
  for (size_t i = 0; i < thread_count; ++i) {
    reactors_.push_back(make_reactor(kind));
    reactors_.back()->detached_ = &kept_->detached;
  }
}

Dispatcher::~Dispatcher() {
  // What is left on one reactor may post to another, so all of them have to be there still.
  const auto run_all = [this] {
    for (int round = 0; round < 64; ++round) {
      size_t n = 0;
      for (auto &r : reactors_) n += r->run_leftovers();
      if (n == 0) break;
    }
  };
  for (bool more = true; more;) { // what runs then may even start others
    std::vector<AtEnd> all;
    {
      const std::lock_guard lock(at_end_mutex_);
      all.swap(at_end_);
    }
    for (const AtEnd &a : all)
      if (const auto what = a.what.lock()) (void)detail::guarded([&] { a.stop(what.get()); });
    run_all();
    const std::lock_guard lock(at_end_mutex_);
    more = !at_end_.empty();
  }
  for (auto &r : reactors_) r->end();
  keep(std::move(kept_));
}

/// Destroys it, or that is done by a later call, when all its coroutines have ended. Needs no memory.
void Dispatcher::keep(std::unique_ptr<Kept> kept) noexcept {
  static constinit std::atomic<Kept *> all{nullptr}; // nothing to destroy at the end: dispatchers may be static, too
  // Whoever has taken the list has it alone. Another that comes meanwhile finds none, and the next one looks again.
  for (Kept *k = all.exchange(nullptr, std::memory_order_acquire); k != nullptr || kept;) {
    std::unique_ptr<Kept> one = kept ? std::move(kept) : std::unique_ptr<Kept>(std::exchange(k, k->next));
    if (one->in_flight.load(std::memory_order_acquire) == 0 && one->detached.load(std::memory_order_acquire) == 0 &&
        std::ranges::all_of(one->reactors, [](const auto &r) { return r->held_.load(std::memory_order_acquire) == 0; }))
      continue;
    Kept *const stays = one.release();
    stays->next = all.load(std::memory_order_relaxed);
    while (!all.compare_exchange_weak(stays->next, stays, std::memory_order_release, std::memory_order_relaxed)) {}
  }
}

void Dispatcher::stop_at_end(std::weak_ptr<void> what, void (*stop)(void *)) {
  const std::lock_guard lock(at_end_mutex_);
  if (at_end_.size() >= look_through_at_) {
    std::erase_if(at_end_, [](const AtEnd &a) { return a.what.expired(); });
    look_through_at_ = std::max<size_t>(16, at_end_.size() * 2);
  }
  at_end_.push_back({std::move(what), stop});
}

void Dispatcher::run() {
  std::vector<qbuem::Thread> threads;
  realtime_error_.store(0, std::memory_order_relaxed);
  threads.reserve(reactors_.size());
  const auto loop = [this](Reactor *reactor) {
      qbuem::Thread::set_current_name("qbuem-reactor"); // visible in top -H and debuggers
      qbuem::Thread::set_current_timer_slack(std::chrono::nanoseconds(1));
      if (realtime_)
        if (const std::error_code e = Thread::set_current_realtime(*realtime_)) realtime_error_.store(e.value(), std::memory_order_release);
      Reactor::set_current(reactor);
      while (!stopped_.load(std::memory_order_acquire)) {
        // What a callback throws has nobody else to go to. It is reported, and the others go on.
        Result<int> n = 0;
        (void)detail::guarded([&] { n = reactor->poll(-1); });
        if (!n) {
          // Nothing a retry could mend. Say so and end, instead of spinning in silence.
          std::fprintf(stderr, "qbuem: the %s reactor failed: %s\n", reactor->name().data(),
                       n.error().message().c_str());
          stop();
        }
      }
      Reactor::set_current(nullptr);
  };
  try {
    for (auto &r : reactors_) threads.emplace_back(loop, r.get());
  } catch (...) { // no thread or no memory for one: nothing runs with only a part of them
    stop();
    threads.clear();
    stopped_.store(false, std::memory_order_release);
    throw;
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
  size_t idx = next_post_idx_.fetch_add(1, std::memory_order_relaxed) %
               reactors_.size();
  reactors_[idx]->post(std::move(fn));
}

void Dispatcher::post_to(size_t reactor_idx, PostCallback fn) {
  if (reactor_idx < reactors_.size())
    reactors_[reactor_idx]->post(std::move(fn));
}

void Dispatcher::spawn_on(size_t reactor_idx, Task<void> task) {
  spawn_at(reactor_idx, std::move(task));
}
void Dispatcher::spawn_on(size_t reactor_idx, Task<Result<void>> task) {
  spawn_at(reactor_idx, std::move(task));
}

template <typename T>
void Dispatcher::spawn_at(size_t reactor_idx, Task<T> task) {
  if (reactor_idx >= reactors_.size() || !task.handle) return;
  std::coroutine_handle<> h = task.release_counted(kept_->in_flight);
  if (!h) { // it is under way: only a coroutine can wait for its end
    Task<void> rest = [](Task<T> t) -> Task<void> { (void)co_await std::move(t); }(std::move(task));
    h = rest.release_counted(kept_->in_flight);
  }
  kept_->in_flight.fetch_add(1, std::memory_order_relaxed);
  try {
    reactors_[reactor_idx]->post([h] { h.resume(); });
  } catch (...) { // it will never begin
    kept_->in_flight.fetch_sub(1, std::memory_order_acq_rel);
    h.destroy();
    throw;
  }
}

size_t Dispatcher::drain(std::chrono::milliseconds timeout) {
  const auto deadline = detail::later(std::chrono::steady_clock::now(), timeout);
  while (kept_->in_flight.load(std::memory_order_acquire) > 0 &&
         std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds{1});
  }
  const size_t remaining = kept_->in_flight.load(std::memory_order_acquire);
  stop();
  return remaining;
}

} // namespace qbuem
