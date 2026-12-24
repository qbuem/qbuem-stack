#pragma once

/**
 * @file qbuem/core/striped.hpp
 * @brief Counters and a lock for many threads that seldom wait for each other.
 * @ingroup qbuem_core
 *
 * A thread that changes a number has to fetch the memory around it from the one that did so before:
 * four threads that count with one atomic need about 50 ns each time, and one alone 2. Here
 * everything exists several times, and each thread has its own. Reading is slower, as all have to be
 * looked at.
 */

#include <qbuem/core/cpu_hints.hpp>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>

namespace qbuem::detail {

/// With more threads than that, some share one.
inline constexpr size_t kStripes = 8;

/// The threads are dealt out in turns.
inline size_t own_stripe() noexcept {
  static constinit std::atomic<uint32_t> threads{0};
  static constinit thread_local uint32_t mine = 0;
  if (mine == 0) [[unlikely]] mine = threads.fetch_add(1, std::memory_order_relaxed) % kStripes + 1;
  return mine - 1;
}

/// `N` numbers that threads add to.
template <size_t N>
class StripedCounters {
public:
  /// What a thread adds to several of them lies together.
  class Own {
  public:
    void add(size_t which, uint64_t n = 1) const noexcept { (*n_)[which].fetch_add(n, std::memory_order_relaxed); }

  private:
    friend class StripedCounters;
    explicit Own(std::array<std::atomic<uint64_t>, N> &n) noexcept : n_(&n) {}
    std::array<std::atomic<uint64_t>, N> *n_;
  };
  [[nodiscard]] Own own() noexcept { return Own(stripes_[own_stripe()].n); }
  void add(size_t which, uint64_t n = 1) noexcept { own().add(which, n); }

  /// Of what other threads are adding at this moment, some may be missing.
  [[nodiscard]] uint64_t sum(size_t which) const noexcept {
    uint64_t total = 0;
    for (const Stripe &s : stripes_) total += s.n[which].load(std::memory_order_relaxed);
    return total;
  }
  /// While nobody adds anything; else that may be lost or stay.
  void reset() noexcept {
    for (Stripe &s : stripes_)
      for (auto &n : s.n) n.store(0, std::memory_order_relaxed);
  }

private:
  struct alignas(kCacheLineSize) Stripe {
    std::array<std::atomic<uint64_t>, N> n{};
  };
  std::array<Stripe, kStripes> stripes_;
};

/// One of them, to look at like at an atomic.
template <size_t N>
class StripedCounterView {
public:
  StripedCounterView(const StripedCounters<N> &all, size_t which) noexcept : all_(&all), which_(which) {}
  [[nodiscard]] uint64_t load(std::memory_order = std::memory_order_relaxed) const noexcept { return all_->sum(which_); }
  operator uint64_t() const noexcept { return load(); } // NOLINT(google-explicit-constructor)

private:
  const StripedCounters<N> *all_;
  size_t which_;
};

/// Readers take the one of their thread, so that they do not touch the same memory. Writers take all.
class StripedMutex {
public:
  [[nodiscard]] std::mutex &for_reading() noexcept { return stripes_[own_stripe()].mutex; }

  void lock() {
    size_t held = 0;
    try {
      for (; held < kStripes; ++held) stripes_[held].mutex.lock();
    } catch (...) {
      while (held-- > 0) stripes_[held].mutex.unlock();
      throw;
    }
  }
  void unlock() noexcept {
    for (Stripe &s : stripes_) s.mutex.unlock();
  }

private:
  struct alignas(kCacheLineSize) Stripe {
    std::mutex mutex;
  };
  std::array<Stripe, kStripes> stripes_;
};

} // namespace qbuem::detail
