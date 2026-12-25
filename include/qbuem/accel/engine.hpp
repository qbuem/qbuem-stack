#pragma once

/**
 * @file qbuem/accel/engine.hpp
 * @brief A model in use: memory made in advance, a limit for the time, and other models while it runs.
 * @ingroup qbuem_accel
 *
 * @code
 * auto engine = accel::Engine::make(model, {.contexts = 4, .deadline = 2ms, .budget = budget});
 *
 * Task<void> stage(Frame f) {
 *   auto context = (*engine)->try_acquire();             // never waits. Nothing free: drop the frame, or do without
 *   if (!context) co_return;
 *   fill(context->input<float>());
 *   if (co_await context->run()) use(context->output<float>());
 *   else fall_back();                                  // timed_out: after 2 ms, whatever the device does
 * }
 *
 * (*engine)->inject(better);                             // not in a reactor: it blocks until the old one is gone
 * @endcode
 *
 * What the thread of a pipeline calls takes no lock and never waits for a device or for inject().
 *
 * - **Injection**: inject() prepares the new model and tries it out, and only then gives it to the contexts, one after
 *   the other. Runs that have begun end with the old one. If anything fails the old one stays.
 * - **Competition**: race() asks several engines the same and takes the first answer. compete() lets a new model
 *   answer the questions of the present one, on the side, and says how both did.
 * - **Resources**: a Budget limits the memory of all engines that share it.
 *
 * A deadline limits how long the coroutine waits, not how long the device works. A context whose device is late is not
 * given out again before that has finished.
 */

#include <qbuem/accel/accel.hpp>

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <vector>

namespace qbuem {
class OffloadPool;
}

namespace qbuem::accel {

/// Bytes that several engines may use together, for models and contexts.
class Budget {
public:
  /// So many bytes in total.
  explicit Budget(std::size_t limit) noexcept : limit_(limit) {}
  /// What it was made with.
  [[nodiscard]] std::size_t limit() const noexcept { return limit_; }
  /// What is taken at the moment.
  [[nodiscard]] std::size_t used() const noexcept { return used_.load(std::memory_order_relaxed); }
  /// False if it would be too much.
  bool take(std::size_t bytes) noexcept;
  /// To be called with what take() was given.
  void give_back(std::size_t bytes) noexcept { used_.fetch_sub(bytes, std::memory_order_relaxed); }

private:
  std::size_t limit_;
  std::atomic<std::size_t> used_{0};
};

/// How an Engine works.
struct EngineOptions {
  /// How many runs there can be at the same time, from 1 to 64.
  std::size_t contexts = 4;
  /// How long Context::run() waits at most. 0: as long as it takes.
  std::chrono::nanoseconds deadline{0};
  /// Null: no limit.
  std::shared_ptr<Budget> budget{};
  /// Memory of your own for the only input of each context, for example where a camera writes. It must stay longer than the
  /// engine. Empty: the engine makes it.
  std::vector<std::span<std::byte>> inputs{};
};

/// What an Engine has done since it was made.
struct EngineStats {
  uint64_t runs = 0;      ///< That gave a result in time.
  uint64_t late = 0;      ///< Longer than the deadline.
  uint64_t failed = 0;    ///< The device gave an error.
  uint64_t refused = 0;   ///< No context was free.
  uint64_t injected = 0;  ///< Models after the first.
  std::size_t in_use = 0; ///< Contexts given out, or still busy after a deadline.
  std::size_t bytes = 0;  ///< Of the model and the contexts, as far as it is known.
  /// Of the runs in time, not more than 12.5 % too long.
  std::chrono::nanoseconds p50{};
  /// Only one run in a hundred took longer.
  std::chrono::nanoseconds p99{};
};

/// For Engine::compete().
struct CompeteOptions {
  int runs = 100;                      ///< Questions of the running program to compare.
  float max_difference = 0.01F;        ///< Between two outputs, for `same`.
  std::chrono::nanoseconds patience = std::chrono::seconds(10); ///< Then it ends with those there are.
};
/// How a new model did with the questions of the present one.
struct Verdict {
  /// How many questions both have answered.
  int runs = 0;
  std::chrono::nanoseconds champion{};   ///< Median of the present one.
  std::chrono::nanoseconds challenger{}; ///< Median of the new one.
  float largest_difference = 0; ///< Between two numbers of the outputs.
  bool same = false; ///< At least one run, and none differs by more than max_difference.

  /// The new one gives the same, and faster.
  [[nodiscard]] bool better() const noexcept { return same && challenger < champion; }
};

class Engine;

namespace detail {
struct Slot;
}

/// Memory and a prepared job, for one run after the other. Goes back to the engine when it is destroyed. For one thread at a time.
class [[nodiscard]] Context {
public:
  Context(Context &&other) noexcept = default;
  Context &operator=(Context &&) = delete;
  Context(const Context &) = delete;
  Context &operator=(const Context &) = delete;
  ~Context();

  /// Where the question is written, as numbers of type `T`. `i` counts the inputs of the model.
  template <typename T>
  [[nodiscard]] std::span<T> input(std::size_t i = 0) const noexcept {
    return as<T>(bytes(true, i));
  }
  /// Where the answer is after run(), as numbers of type `T`. `i` counts the outputs of the model.
  template <typename T>
  [[nodiscard]] std::span<T> output(std::size_t i = 0) const noexcept {
    return as<T>(bytes(false, i));
  }
  /// Which one it is, from 0. The same as in EngineOptions::inputs.
  [[nodiscard]] std::size_t index() const noexcept { return index_; }

  /// Compute. `timed_out` after the deadline: then this one is busy for as long as the device needs. Take another one.
  Step<Result<void>> run();
  /// The same for a thread that may wait, however long it takes: the deadline is not looked at. Not in a reactor.
  Result<void> run_blocking();

private:
  friend class Engine;
  Context(std::shared_ptr<Engine> engine, std::size_t index) noexcept : engine_(std::move(engine)), index_(index) {}
  [[nodiscard]] std::span<std::byte> bytes(bool input, std::size_t i) const noexcept;
  template <typename T>
  static std::span<T> as(std::span<std::byte> b) noexcept {
    return {reinterpret_cast<T *>(b.data()), b.size() / sizeof(T)};
  }

  std::shared_ptr<Engine> engine_;
  std::size_t index_;
};

/// See the top of this file. For any number of threads.
class Engine : public std::enable_shared_from_this<Engine> {
public:
  /// Blocks while everything is prepared. `not_enough_memory` if the budget does not allow it.
  static Result<std::shared_ptr<Engine>> make(std::shared_ptr<Model> model, EngineOptions options = {});
  ~Engine();
  Engine(const Engine &) = delete;
  Engine &operator=(const Engine &) = delete;

  /// Any that is free, or nothing. Does not wait and does not allocate.
  [[nodiscard]] std::optional<Context> try_acquire() noexcept;
  /// This one, if it is free.
  [[nodiscard]] std::optional<Context> try_acquire(std::size_t index) noexcept;

  /**
   * @brief Go on with another model with inputs and outputs of the same sizes and types.
   *
   * Blocks until it is ready and the last run of the old one is over: call it from a thread that may wait, for example of
   * an OffloadPool. For this time both models are in memory. On an error nothing has changed. Not while this thread has a
   * context.
   */
  Result<void> inject(std::shared_ptr<Model> model);

  /**
   * @brief Try a new model with what the program computes meanwhile.
   *
   * Inputs and outputs of some of the runs are copied. Here both models compute them again, in turn, so that their times can
   * be compared; the outputs are compared with those that the program got. Blocks as inject() does, and does not
   * change the engine: call inject() if you like the verdict. `device_or_resource_busy` if there is one already.
   */
  Result<Verdict> compete(const std::shared_ptr<Model> &challenger, const CompeteOptions &options = {});

  /// The present one.
  [[nodiscard]] std::shared_ptr<Model> model() const;
  /// How many there are, free or not.
  [[nodiscard]] std::size_t contexts() const noexcept { return slots_.size(); }
  /// A snapshot, from any thread.
  [[nodiscard]] EngineStats stats() const noexcept;

private:
  friend class Context;
  struct Sample;
  static constexpr std::size_t kBuckets = 320;

  Engine(EngineOptions options, std::size_t contexts);
  static std::size_t bucket(uint64_t ns) noexcept;
  static uint64_t upper_end(std::size_t bucket) noexcept;

  bool lease(detail::Slot &slot) noexcept;
  static void release(detail::Slot &slot) noexcept;
  static void reclaim(detail::Slot &slot) noexcept;
  void account(const detail::Slot &slot, const Result<void> &result, std::chrono::nanoseconds took) noexcept;
  void sample(const detail::Slot &slot) noexcept;
  static Task<Result<void>> finish(std::shared_ptr<Engine> self, detail::Slot &slot, Step<Result<void>> step,
                                   std::chrono::steady_clock::time_point begin);
  [[nodiscard]] Result<void> try_out(Model &model) const;
  [[nodiscard]] Result<std::vector<std::unique_ptr<Job>>> jobs_for(Model &model) const;

  EngineOptions options_;
  std::vector<std::unique_ptr<detail::Slot>> slots_;
  std::atomic<std::size_t> next_{0};

  std::mutex changing_; ///< One inject() at a time.
  mutable std::mutex model_mutex_;
  std::shared_ptr<Model> model_;
  std::size_t model_bytes_ = 0;
  std::size_t context_bytes_ = 0;

  std::mutex competing_;
  std::atomic<Sample *> wanted_{nullptr}; ///< To be filled by the next run.
  std::atomic<Sample *> filled_{nullptr};

  std::atomic<uint64_t> late_{0};
  std::atomic<uint64_t> failed_{0};
  std::atomic<uint64_t> refused_{0};
  std::atomic<uint64_t> injected_{0};
  std::array<std::atomic<uint64_t>, kBuckets> times_{};
};

/**
 * @brief Run several contexts of different engines and take the first result. Gives its number.
 *
 * Write the same input to each before. Up to 4. With a `stagger` each begins so much later than the one before, and
 * not at all if there is a result by then: a second device that is only asked when the first one is slow.
 *
 * The others go on on their devices; nobody waits for them. An error only if all have one. Needs a reactor.
 */
[[nodiscard]] Task<Result<std::size_t>> race(std::span<Context> contexts, std::chrono::nanoseconds stagger = {});

} // namespace qbuem::accel
