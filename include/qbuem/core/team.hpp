#pragma once

/**
 * @file qbuem/core/team.hpp
 * @brief One computation on several CPUs at once: `Team`.
 * @defgroup qbuem_team Computing on several CPUs
 * @ingroup qbuem_core
 *
 * A pipeline does different things at the same time, and an `OffloadPool` one thing somewhere else. A `Team` takes one piece of work
 * apart: the lines of a picture, the points of a cloud, the columns of a matrix.
 *
 * @code
 * Team team;                                             // as many threads as there are fast CPUs
 * team.for_each(rows, [&](size_t y) { blur_row(y); });    // returns when all is done
 * double sum = team.reduce(n, 0.0, [&](size_t from, size_t to) { return sum_of(from, to); }, std::plus<>{});
 *
 * // In a coroutine: the thread of the reactor goes on with other things
 * auto picture = co_await team.run([&] { team.for_each(rows, blur_row); return result; });
 * @endcode
 *
 * **Who does what** is decided while it runs: whoever is ready takes the next part. The parts are large in the beginning and get
 * smaller, so that a slow CPU, or one that is taken away for a while, does not hold up the others at the end.
 *
 * **When it is worth it.** The threads have to be told. While they are awake that takes about half a microsecond, and after
 * `busy_poll` without work, when they sleep, about 7 (M1 Pro). So below some 10 µs of work do it alone.
 *
 * Memory is what all CPUs share: work that only copies it, or reads much more than fits into the caches, gets faster by less than the
 * number of CPUs.
 * @{
 */

#include <qbuem/common.hpp>
#include <qbuem/core/cpu_hints.hpp>
#include <qbuem/core/cpus.hpp>
#include <qbuem/core/offload_pool.hpp>
#include <qbuem/core/thread.hpp>
#include <qbuem/core/ticks.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <memory>
#include <optional>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

namespace qbuem {

/** @brief See `Team`. */
struct TeamOptions {
  /// That compute at the same time, with the one that asks. 0: as many as there are CPUs of `cpus`.
  size_t threads = 0;
  /// Where they run, see `prefer_cpus()`.
  CpuKind cpus = CpuKind::Fast;
  /// So long the threads look for more work before they sleep. Each takes a CPU meanwhile. 0: they sleep at once.
  std::chrono::nanoseconds busy_poll = std::chrono::microseconds(50);
};

/**
 * @brief Threads that do one thing together. See the top of this file.
 *
 * All functions may be called from several threads at once, which then share the threads of the team, and from inside of each other.
 * It must not be destroyed while one of them runs.
 */
class Team {
public:
  /// Starts the threads.
  explicit Team(const TeamOptions &options = {})
      : threads_(options.threads != 0 ? options.threads : std::max<size_t>(cpu_count(options.cpus), 1)), kind_(options.cpus),
        busy_(std::clamp<int64_t>(options.busy_poll.count(), 0, kLongestLook)) {
    alone_.set_busy_poll(std::chrono::nanoseconds(busy_));
    helpers_.reserve(threads_ - 1);
    try {
      for (size_t i = 1; i < threads_; ++i) helpers_.emplace_back([this, i] { help(i); });
    } catch (...) {
      stop();
      throw;
    }
  }
  ~Team() {
    alone_.shutdown(); // may still need the others
    stop();
  }
  Team(const Team &) = delete;
  Team &operator=(const Team &) = delete;

  /// That compute at the same time, with the one that asks.
  [[nodiscard]] size_t threads() const noexcept { return threads_; }

  /**
   * @brief `f(from, to)` for parts of 0 to `n`, which together are all of it. Returns when all is done.
   *
   * The calling thread works as well. If `f` throws, no new parts are begun, and the first exception comes out here.
   *
   * @param grain No part is smaller, but for the last one. Choose it so that one takes some microseconds.
   */
  template <typename F>
    requires std::invocable<F &, size_t, size_t>
  void for_ranges(size_t n, F &&f, size_t grain = 1) {
    grain = std::max<size_t>(grain, 1);
    if (n == 0) return;
    Place *const place = n > grain && !helpers_.empty() ? free_place() : nullptr;
    if (place == nullptr) return (void)f(size_t{0}, n); // it is not worth it, or enough others have work for all
    using Fn = std::remove_reference_t<F>;
    Job job{.run = [](void *what, size_t from, size_t to) { (void)(*static_cast<Fn *>(what))(from, to); },
            .what = const_cast<void *>(static_cast<const void *>(std::addressof(f))),
            .n = n,
            .grain = grain,
            .share = 2 * threads_};
    place->job.store(&job, std::memory_order_seq_cst);
    wake((n - 1) / grain);
    job.work();
    // From here on nobody new finds it, and those that have found it are counted.
    place->job.store(nullptr, std::memory_order_seq_cst);
    for (unsigned round = 0; place->users.load(std::memory_order_seq_cst) != 0; ++round) {
      if (round < 1024) cpu_pause();
      else std::this_thread::yield();
    }
    place->taken.store(false, std::memory_order_release);
    if (job.error) std::rethrow_exception(job.error);
  }

  /// `f(i)` for each number below `n`, in no order. See for_ranges().
  template <typename F>
    requires std::invocable<F &, size_t>
  void for_each(size_t n, F &&f, size_t grain = 1) {
    for_ranges(n, [&f](size_t from, size_t to) {
      for (size_t i = from; i < to; ++i) (void)f(i);
    }, grain);
  }

  /**
   * @brief Join the results of parts: `join(join(first, map(0, a)), map(a, b))...`, always in this order.
   *
   * The parts depend on `n` and `grain` only. So the result is the same with any number of threads and in every run, also with
   * floating point numbers, where the order matters.
   *
   * @param grain Numbers in a part. 0: so that there are at most 256 parts.
   */
  template <typename T, typename Map, typename Join>
  [[nodiscard]] T reduce(size_t n, T first, Map &&map, Join &&join, size_t grain = 0) {
    if (grain == 0) grain = n / 256 + (n % 256 != 0 ? 1 : 0);
    grain = std::max<size_t>(grain, 1);
    const size_t parts = n / grain + (n % grain != 0 ? 1 : 0);
    struct alignas(kCacheLineAlign) Part {
      std::optional<T> value;
    };
    std::vector<Part> results(parts);
    for_each(parts, [&](size_t i) {
      const size_t from = i * grain;
      results[i].value.emplace(map(from, from + std::min(grain, n - from)));
    });
    for (Part &r : results) first = join(std::move(first), std::move(*r.value));
    return first;
  }

  /// All of these functions at the same time. Returns when all are done.
  template <typename... Fs>
    requires(std::invocable<Fs &> && ...)
  void invoke(Fs &&...fs) {
    for_each(sizeof...(Fs), [&](size_t i) {
      size_t k = 0;
      ((k++ == i ? (void)fs() : void()), ...);
    });
  }

  /**
   * @brief For coroutines: `co_await team.run(f)` calls `f` on a thread of its own, where it uses the team.
   *
   * Gives back what `f` returns or throws, on the thread of the reactor. Several at once are done one after the other, each by the whole
   * team. Like `OffloadPool::run()`: a coroutine that is destroyed meanwhile does not stop `f`.
   */
  template <typename F>
  [[nodiscard]] auto run(F f) {
    return alone_.run([this, f = std::move(f)]() mutable {
      if (!std::exchange(is_set_up_, true)) (void)prefer_cpus(kind_);
      return f();
    });
  }

private:
  static constexpr size_t kPlaces = 8;
  static constexpr int64_t kLongestLook = 3'600'000'000'000; ///< An hour: then sleep, and be woken.

  struct Job {
    void (*run)(void *, size_t, size_t);
    void *what;
    size_t n;
    size_t grain;
    size_t share;
    alignas(kCacheLineSize) std::atomic<size_t> next{0};
    std::atomic<bool> failed{false};
    std::exception_ptr error{};

    void work() noexcept {
      size_t at = next.load(std::memory_order_relaxed);
      while (at < n) {
        const size_t left = n - at;
        const size_t part = std::min(left, std::max(grain, left / share));
        if (!next.compare_exchange_weak(at, at + part, std::memory_order_relaxed)) continue;
        try {
          run(what, at, at + part);
        } catch (...) {
          if (!failed.exchange(true)) error = std::current_exception(); // read when nobody is here any more
          next.store(n, std::memory_order_relaxed);
        }
        at = next.load(std::memory_order_relaxed);
      }
    }
  };

  /// Where threads find a job. A job is on the stack of its owner, who waits until `users` is 0.
  struct alignas(kCacheLineSize) Place {
    std::atomic<Job *> job{nullptr};
    std::atomic<uint32_t> users{0};
    std::atomic<bool> taken{false};
  };

  Place *free_place() noexcept {
    for (Place &p : places_)
      if (!p.taken.load(std::memory_order_relaxed) && !p.taken.exchange(true, std::memory_order_acquire)) return &p;
    return nullptr;
  }

  void wake(size_t wanted) noexcept {
    calls_.fetch_add(1, std::memory_order_seq_cst);
    const size_t asleep = asleep_.load(std::memory_order_seq_cst);
    if (asleep == 0) return;
    if (wanted >= asleep) return calls_.notify_all();
    for (size_t i = 0; i < wanted; ++i) calls_.notify_one();
  }

  /// Whether there was anything.
  bool look(size_t me) noexcept {
    bool found = false;
    for (size_t i = 0; i < kPlaces; ++i) {
      Place &p = places_[(me + i) % kPlaces];
      if (p.job.load(std::memory_order_relaxed) == nullptr) continue;
      p.users.fetch_add(1, std::memory_order_seq_cst); // first, and then look again: now it cannot go
      if (Job *const job = p.job.load(std::memory_order_seq_cst); job != nullptr && job->next.load(std::memory_order_relaxed) < job->n) {
        job->work();
        found = true;
      }
      p.users.fetch_sub(1, std::memory_order_seq_cst);
    }
    return found;
  }

  void help(size_t me) {
    Thread::set_current_name("qbuem-team");
    (void)prefer_cpus(kind_);
    for (;;) {
      const uint32_t seen = calls_.load(std::memory_order_seq_cst); // first: whoever stops it calls after saying so
      if (stopping_.load(std::memory_order_acquire)) return;
      if (look(me)) continue;
      if (wait_awake(seen)) continue;
      asleep_.fetch_add(1, std::memory_order_seq_cst);
      calls_.wait(seen, std::memory_order_seq_cst);
      asleep_.fetch_sub(1, std::memory_order_relaxed);
    }
  }
  /// True if there was a call.
  bool wait_awake(uint32_t seen) const noexcept {
    if (busy_ == 0) return false;
    const uint64_t begun = detail::Ticks::now();
    do
      for (int i = 0; i < 32; ++i) {
        if (calls_.load(std::memory_order_relaxed) != seen) return true;
        cpu_pause();
      }
    while (detail::Ticks::rough_ns(detail::Ticks::now() - begun) < static_cast<uint64_t>(busy_));
    return false;
  }

  void stop() noexcept {
    stopping_.store(true, std::memory_order_release);
    calls_.fetch_add(1, std::memory_order_seq_cst);
    calls_.notify_all();
    helpers_.clear(); // joins
  }

  size_t threads_;
  CpuKind kind_;
  int64_t busy_;
  static inline thread_local bool is_set_up_ = false;
  std::array<Place, kPlaces> places_{};
  alignas(kCacheLineSize) std::atomic<uint32_t> calls_{0};
  std::atomic<size_t> asleep_{0};
  std::atomic<bool> stopping_{false};
  OffloadPool alone_{1};
  std::vector<Thread> helpers_;
};

} // namespace qbuem

/** @} */
