#pragma once

/**
 * @file bench/bench_common.hpp
 * @brief Common benchmark utilities for qbuem-stack.
 *
 * ### Design Principles
 * - No external dependencies (std::chrono + POSIX only)
 * - Compiler optimization prevention: DoNotOptimize()
 * - Statistics: avg, min, max, throughput (ops/s, MB/s)
 * - No goals: a number is good or bad only for a purpose and on a machine
 */

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <format>
#include <qbuem/compat/print.hpp>
#include <string>

namespace bench {

// ─── Compiler optimization prevention ────────────────────────────────────────

template <typename T>
inline void do_not_optimize(T const& value) {
    asm volatile("" : : "r,m"(value) : "memory");
}

template <typename T>
inline void do_not_optimize(T& value) {
#ifdef __clang__
    asm volatile("" : "+r,m"(value) : : "memory");
#else
    asm volatile("" : "+m"(value) : : "memory"); // GCC refuses the other one for some constants
#endif
}

inline void clobber_memory() {
    asm volatile("" : : : "memory");
}

// ─── Timing utilities ─────────────────────────────────────────────────────────

using Clock = std::chrono::steady_clock;
using Nanos = std::chrono::nanoseconds;

inline uint64_t now_ns() {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<Nanos>(Clock::now().time_since_epoch()).count());
}

// ─── Benchmark result ─────────────────────────────────────────────────────────

struct Result {
    std::string name;
    uint64_t    iterations;
    double      total_ns;
    double      min_ns;
    double      max_ns;

    double avg_ns()  const { return total_ns / static_cast<double>(iterations); }
    double ops_per_sec() const {
        return static_cast<double>(iterations) / (total_ns * 1e-9);
    }
    double mb_per_sec(size_t bytes_per_iter) const {
        return (static_cast<double>(iterations) * static_cast<double>(bytes_per_iter))
               / (total_ns * 1e-9) / (1024.0 * 1024.0);
    }

    /// Empty if there is only one sample, as from run_batch().
    std::string range() const {
        return min_ns < max_ns ? std::format("  [min={:6.1f} max={:8.1f}]", min_ns, max_ns) : std::string();
    }

    void print() const {
        std::println("  {:<48}  {:8.1f} ns/op  {:10.0f} ops/s{}", name, avg_ns(), ops_per_sec(), range());
    }

    void print_throughput(size_t bytes_per_iter) const {
        std::println("  {:<48}  {:8.1f} ns/op  {:10.0f} ops/s  {:7.1f} MB/s{}", name, avg_ns(),
                     ops_per_sec(), mb_per_sec(bytes_per_iter), range());
    }
};

// ─── Benchmark runner ─────────────────────────────────────────────────────────

/// How many calls are timed together by run(): reading the clock takes some 20 to 40 ns itself.
inline constexpr uint64_t kCallsPerSample = 100;

/**
 * @brief Time a function.
 *
 * The least and the most are those of the averages of 100 calls, not of single calls.
 *
 * @param warmup_iter  Calls before the measurement
 * @param measure_iter Calls that are measured, rounded up to hundreds
 */
template <typename Fn>
Result run(const std::string& name, uint64_t warmup_iter, uint64_t measure_iter, Fn&& fn) {
    for (uint64_t i = 0; i < warmup_iter; ++i) { fn(); clobber_memory(); }

    const uint64_t samples = (measure_iter + kCallsPerSample - 1) / kCallsPerSample;
    double total = 0, least = 1e300, most = 0;
    for (uint64_t s = 0; s < samples; ++s) {
        const uint64_t t0 = now_ns();
        for (uint64_t i = 0; i < kCallsPerSample; ++i) { fn(); clobber_memory(); }
        const double ns = static_cast<double>(now_ns() - t0);
        total += ns;
        least = std::min(least, ns / kCallsPerSample);
        most  = std::max(most, ns / kCallsPerSample);
    }
    return Result{name, samples * kCallsPerSample, total, least, most};
}

/**
 * @brief Run a batch benchmark — fn() performs N operations per call.
 *
 * @param name          Benchmark name
 * @param batch_size    Number of items processed per fn() call
 * @param warmup_runs   Warmup fn() call count
 * @param measure_runs  Measurement fn() call count
 * @param fn            Batch processing function
 */
template <typename Fn>
Result run_batch(const std::string& name,
                 uint64_t           batch_size,
                 uint64_t           warmup_runs,
                 uint64_t           measure_runs,
                 Fn&&               fn) {
    for (uint64_t i = 0; i < warmup_runs; ++i) { fn(); clobber_memory(); }

    const uint64_t t0 = now_ns();
    for (uint64_t i = 0; i < measure_runs; ++i) { fn(); clobber_memory(); }
    const uint64_t t1 = now_ns();

    const double total_ns   = static_cast<double>(t1 - t0);
    const double total_ops  = static_cast<double>(measure_runs * batch_size);
    const double ns_per_op  = total_ns / total_ops;

    return Result{name, static_cast<uint64_t>(total_ops), total_ns, ns_per_op, ns_per_op};
}

// ─── Section header ───────────────────────────────────────────────────────────

inline void section(const char* title) {
    std::println("\n╔══════════════════════════════════════════════════════════╗");
    std::print("║  {:<57}║\n", title);
    std::println("╚══════════════════════════════════════════════════════════╝");
}

} // namespace bench
