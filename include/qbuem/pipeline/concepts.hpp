#pragma once

/**
 * @file qbuem/pipeline/concepts.hpp
 * @brief C++20 Concepts for pipeline type safety
 * @defgroup qbuem_pipeline_concepts Concepts
 * @ingroup qbuem_pipeline
 *
 * Validates Action function signatures at compile time.
 * An invalid signature produces a clear compile error.
 *
 * ## Action function signature forms
 * 1. **FullActionFn**: `Task<Result<Out>>(In, ActionEnv)` — includes context + cancellation signal
 * 2. **SimpleActionFn**: `Task<Result<Out>>(In, std::stop_token)` — cancellation signal only
 * 3. **PlainActionFn**: `Task<Result<Out>>(In)` — minimal signature
 * 4. **SyncActionFn**: the same three without `Task`: `Out` or `Result<Out>`. Nothing is allocated for them.
 * 5. **BatchActionFn**: `Task<Result<void>>(std::span<In>, std::span<Out>, ActionEnv)`
 *
 * `ActionFn<Fn,In,Out>` = FullActionFn ∨ SimpleActionFn ∨ PlainActionFn ∨ SyncActionFn
 * @{
 */

#include <qbuem/common.hpp>
#include <qbuem/core/task.hpp>
#include <qbuem/pipeline/action_env.hpp>

#include <concepts>
#include <coroutine>
#include <cstddef>
#include <exception>
#include <new>
#include <system_error>
#include <functional>
#include <optional>
#include <span>
#include <stop_token>
#include <tuple>
#include <type_traits>
#include <utility>
#include <variant>

namespace qbuem {

namespace detail {
class NoResult final : public std::error_category {
public:
  [[nodiscard]] const char *name() const noexcept override { return "qbuem.no_result"; }
  [[nodiscard]] std::string message(int /*value*/) const override { return "nothing to pass on"; }
};
} // namespace detail

/**
 * @brief What a stage gives when it has nothing to pass on for this item: `return no_result();`
 *
 * The item ends here. That is not a failure, so `on_error` does not hear of it. For a function that gives a `Result`, or a
 * `Task` of one, in any kind of pipeline.
 */
[[nodiscard]] inline std::unexpected<std::error_code> no_result() noexcept {
  static const detail::NoResult kind;
  return std::unexpected(std::error_code(1, kind));
}
/// Is it what a stage says that has no result for this item? Not an error.
[[nodiscard]] inline bool is_no_result(const std::error_code &e) noexcept { return e.value() == 1 && e.category() == no_result().error().category(); }

// ---------------------------------------------------------------------------
// StageStep
// ---------------------------------------------------------------------------

/** @brief A `Result<Out>` that is there already, or a `Task` that will give it. */
template <typename Out>
using StageStep = Step<Result<Out>>;

// ---------------------------------------------------------------------------
// Action function concepts
// ---------------------------------------------------------------------------

/**
 * @brief Full Action signature validation: `Task<Result<Out>>(In, ActionEnv)`.
 *
 * Provides access to context (TraceCtx, RequestId, etc.), cancellation signal, and worker index.
 */
template <typename Fn, typename In, typename Out>
concept FullActionFn =
    requires(Fn fn, In in, ActionEnv env) {
      { fn(std::move(in), env) } -> std::same_as<Task<Result<Out>>>;
    };

/**
 * @brief Simple Action signature validation: `Task<Result<Out>>(In, std::stop_token)`.
 *
 * For cases where only the cancellation signal is needed and context is not required.
 */
template <typename Fn, typename In, typename Out>
concept SimpleActionFn =
    requires(Fn fn, In in, std::stop_token stop) {
      { fn(std::move(in), stop) } -> std::same_as<Task<Result<Out>>>;
    };

/**
 * @brief Plain Action signature validation: `Task<Result<Out>>(In)`.
 *
 * A pure transformation function that requires neither cancellation signal nor context.
 */
template <typename Fn, typename In, typename Out>
concept PlainActionFn =
    requires(Fn fn, In in) {
      { fn(std::move(in)) } -> std::same_as<Task<Result<Out>>>;
    };

namespace detail {

template <typename R>
struct StageOut { // what a function gives, without its wrapping
  using type = R;
  static constexpr bool is_task = false;
};
template <typename T>
struct StageOut<Result<T>> {
  using type = T;
  static constexpr bool is_task = false;
};
template <typename T>
struct StageOut<Task<Result<T>>> {
  using type = T;
  static constexpr bool is_task = true;
};
template <typename T>
struct StageOut<Step<Result<T>>> {
  using type = T;
  static constexpr bool is_task = true;
};
template <typename T>
struct StageOut<Task<T>> {}; // a task that cannot tell of an error is a mistake

/// Call a stage's function with as much as it wants to know.
template <typename Fn, typename In>
decltype(auto) call_stage(Fn &fn, In &&in, const ActionEnv &env) {
  if constexpr (std::is_invocable_v<Fn &, In, const ActionEnv &>) return fn(std::forward<In>(in), env);
  else if constexpr (std::is_invocable_v<Fn &, In, std::stop_token>) return fn(std::forward<In>(in), env.stop);
  else return fn(std::forward<In>(in));
}
template <typename Fn, typename In>
concept StageCallable = std::is_invocable_v<Fn &, In, const ActionEnv &> ||
                        std::is_invocable_v<Fn &, In, std::stop_token> || std::is_invocable_v<Fn &, In>;

template <typename Fn, typename In>
  requires StageCallable<Fn, In>
using stage_result_t = std::remove_cvref_t<decltype(call_stage(std::declval<Fn &>(), std::declval<In>(),
                                                              std::declval<const ActionEnv &>()))>;
} // namespace detail

/// What a stage with this function passes on for an `In`.
template <typename Fn, typename In>
using stage_out_t = typename detail::StageOut<detail::stage_result_t<Fn, In>>::type;

/**
 * @brief A function that is no coroutine: it gives `Out` or `Result<Out>` at once.
 *
 * For everything that computes and does not wait.
 */
template <typename Fn, typename In, typename Out>
concept SyncActionFn = detail::StageCallable<Fn, In> && !detail::StageOut<detail::stage_result_t<Fn, In>>::is_task &&
                       (std::same_as<detail::stage_result_t<Fn, In>, Result<Out>> ||
                        std::convertible_to<detail::stage_result_t<Fn, In>, Out>);

/** @brief A function that seldom waits: it gives a `StageStep<Out>`. */
template <typename Fn, typename In, typename Out>
concept SteppedActionFn = detail::StageCallable<Fn, In> && std::same_as<detail::stage_result_t<Fn, In>, StageStep<Out>>;

/** @brief Whatever can be the function of a stage: one of the forms above. */
template <typename Fn, typename In, typename Out>
concept ActionFn = FullActionFn<Fn, In, Out> ||
                   SimpleActionFn<Fn, In, Out> ||
                   PlainActionFn<Fn, In, Out> ||
                   SteppedActionFn<Fn, In, Out> ||
                   SyncActionFn<Fn, In, Out>;

/**
 * @brief Batch Action signature validation.
 *
 * Signature: `Task<Result<void>>(std::span<In>, std::span<Out>, ActionEnv)`
 *
 * The size of `span<Out>` must be equal to or greater than the size of `span<In>`.
 * Used for DB bulk inserts, batch ML inference, etc.
 */
template <typename Fn, typename In, typename Out>
concept BatchActionFn =
    requires(Fn fn, std::span<In> in, std::span<Out> out, ActionEnv env) {
      { fn(in, out, env) } -> std::same_as<Task<Result<void>>>;
    };

// ---------------------------------------------------------------------------
// Pipeline input concept
// ---------------------------------------------------------------------------

/**
 * @brief Pipeline input interface validation.
 *
 * Ensures the type has a `push(In)` method.
 * Used to verify type safety when connecting fan-out pipelines.
 */
template <typename Pipeline, typename In>
concept PipelineInputFor =
    requires(Pipeline &p, In item) {
      { p.push(std::move(item)) } -> std::convertible_to<Task<Result<void>>>;
    };

// ---------------------------------------------------------------------------
// StageFn
// ---------------------------------------------------------------------------

namespace detail {
/// Call a function that needs nothing but its input; whether it is a coroutine or not, `co_await` the step.
template <typename Out, typename Fn, typename... In>
StageStep<Out> step_of(Fn &fn, In &&...in) {
  using R = std::remove_cvref_t<std::invoke_result_t<Fn &, In...>>;
  if constexpr (StageOut<R>::is_task || std::same_as<R, Result<Out>>) return fn(std::forward<In>(in)...);
  else return Result<Out>(std::in_place, fn(std::forward<In>(in)...));
}
} // namespace detail

/**
 * @brief Any function that can be a stage, behind one type.
 *
 * The environment must stay until the step is over.
 */
template <typename In, typename Out>
class StageFn {
public:
  StageFn() = default;
  /// Any function that can be a stage.
  template <typename Fn>
    requires(!std::same_as<std::remove_cvref_t<Fn>, StageFn> && ActionFn<std::remove_cvref_t<Fn>, In, Out>)
  StageFn(Fn &&fn) // NOLINT(google-explicit-constructor,bugprone-forwarding-reference-overload)
      : call_([f = std::forward<Fn>(fn)](In &&in, const ActionEnv &env) mutable -> StageStep<Out> {
          using R = detail::stage_result_t<std::remove_cvref_t<Fn>, In>;
          if constexpr (detail::StageOut<R>::is_task || std::same_as<R, Result<Out>>)
            return detail::call_stage(f, std::move(in), env);
          else return Result<Out>(std::in_place, detail::call_stage(f, std::move(in), env));
        }) {}

  /// Call it.
  StageStep<Out> operator()(In in, const ActionEnv &env) const { return call_(std::move(in), env); }
  /// Is there a function?
  explicit operator bool() const noexcept { return static_cast<bool>(call_); }

private:
  std::function<StageStep<Out>(In &&, const ActionEnv &)> call_;
};

namespace detail {
template <typename In, typename Out>
StageStep<Out> try_stage(const StageFn<In, Out> &fn, In in, const ActionEnv &env) {
  try {
    return fn(std::move(in), env);
  } catch (...) {
    return Result<Out>(unexpected(error_of(std::current_exception())));
  }
}
/// Of a step that is ready.
template <typename Out>
Result<Out> result_of(StageStep<Out> &step) {
  try {
    return step.await_resume();
  } catch (...) {
    return unexpected(error_of(std::current_exception()));
  }
}
/// Awaits a step, and does not throw.
template <typename Out>
struct Settled {
  StageStep<Out> step;
  bool await_ready() { return step.await_ready(); }
  auto await_suspend(std::coroutine_handle<> h) { return step.await_suspend(h); }
  Result<Out> await_resume() { return result_of(step); }
};
template <typename Out>
Settled<Out> settled(Step<Result<Out>> step) {
  return {std::move(step)};
}
} // namespace detail

// ---------------------------------------------------------------------------
// chain()
// ---------------------------------------------------------------------------

/** @brief What `chain()` gives: calls one function after the other, until one fails. */
template <typename... Fns>
class Chain {
  template <size_t I, typename In>
  struct Rest {
    using Fn = std::tuple_element_t<I, std::tuple<Fns...>>;
    using Mid = stage_out_t<Fn, In>;
    static constexpr bool sync_here = !detail::StageOut<detail::stage_result_t<Fn, In>>::is_task;
    static consteval auto next() {
      if constexpr (I + 1 == sizeof...(Fns)) return std::type_identity<Mid>{};
      else return std::type_identity<typename Rest<I + 1, Mid>::Out>{};
    }
    static consteval bool all_sync() {
      if constexpr (I + 1 == sizeof...(Fns)) return sync_here;
      else return sync_here && Rest<I + 1, Mid>::all_sync();
    }
    using Out = typename decltype(next())::type;
  };

public:
  /// One after the other.
  explicit Chain(Fns... fns) : fns_(std::move(fns)...) {}

  /// The item through all of them, until one gives an error.
  template <typename In>
    requires(!std::is_reference_v<In>) && requires { typename Rest<0, In>::Out; }
  auto operator()(In in, const ActionEnv &env) {
    if constexpr (Rest<0, In>::all_sync()) return run_sync<0>(std::move(in), env);
    else return run<0>(std::move(in), env);
  }

private:
  template <size_t I, typename In>
  auto run_sync(In in, const ActionEnv &env) -> Result<typename Rest<I, In>::Out> {
    using Mid = typename Rest<I, In>::Mid;
    Result<Mid> r = detail::call_stage(std::get<I>(fns_), std::move(in), env);
    if constexpr (I + 1 == sizeof...(Fns)) {
      return r;
    } else {
      if (!r) return unexpected(r.error());
      return run_sync<I + 1>(std::move(*r), env);
    }
  }
  /// As far as nothing waits; the rest is in a coroutine. This object and `env` stay until it has ended.
  template <size_t I, typename In>
  auto run(In in, const ActionEnv &env) -> StageStep<typename Rest<I, In>::Out> {
    using Here = Rest<I, In>;
    if constexpr (Here::sync_here) {
      return go_on<I, In>(detail::call_stage(std::get<I>(fns_), std::move(in), env), env);
    } else {
      StageStep<typename Here::Mid> step = detail::call_stage(std::get<I>(fns_), std::move(in), env);
      if (!step.start()) return wait<I, In>(std::move(step), env);
      return go_on<I, In>(step.await_resume(), env);
    }
  }
  /// With what function `I` has given.
  template <size_t I, typename In>
  auto go_on(Result<typename Rest<I, In>::Mid> r, const ActionEnv &env) -> StageStep<typename Rest<I, In>::Out> {
    if constexpr (I + 1 == sizeof...(Fns)) {
      return r;
    } else {
      if (!r) return unexpected(r.error());
      return run<I + 1>(std::move(*r), env);
    }
  }
  template <size_t I, typename In>
  auto wait(StageStep<typename Rest<I, In>::Mid> step, const ActionEnv &env) -> Task<Result<typename Rest<I, In>::Out>> {
    co_return co_await go_on<I, In>(co_await step, env);
  }

  std::tuple<Fns...> fns_;
};

/**
 * @brief Make one function of several: each gets what the one before gives.
 *
 * @code
 * auto pipeline = PipelineBuilder<std::string>{}
 *     .add(chain(parse, validate, price))   // one stage: no channel in between, no change of thread
 *     .add(store, {.min_workers = 4})       // another one, with workers of its own
 *     .build();
 * @endcode
 *
 * Between stages an item goes through a channel and perhaps to another thread. That is worth it
 * if a stage waits or computes for long; short steps are faster in one. The first error ends the
 * chain. All forms of `ActionFn` can be mixed.
 */
template <typename... Fns>
  requires(sizeof...(Fns) > 0)
[[nodiscard]] Chain<Fns...> chain(Fns... fns) {
  return Chain<Fns...>(std::move(fns)...);
}

// ---------------------------------------------------------------------------
// Adapter: wrap ActionFn as FullActionFn
// ---------------------------------------------------------------------------

/**
 * @brief Make a `FullActionFn` of any stage function, for code that needs a `Task`.
 *
 * `StageFn` does without the coroutine where it can.
 */
template <typename Fn, typename In, typename Out>
  requires ActionFn<Fn, In, Out>
auto to_full_action_fn(Fn fn) {
  if constexpr (FullActionFn<Fn, In, Out>) {
    return fn;
  } else if constexpr (SteppedActionFn<Fn, In, Out>) {
    return [fn = std::move(fn)](In in, ActionEnv env) mutable -> Task<Result<Out>> {
      co_return co_await detail::call_stage(fn, std::move(in), env);
    };
  } else if constexpr (SyncActionFn<Fn, In, Out>) {
    return [fn = std::move(fn)](In in, ActionEnv env) mutable -> Task<Result<Out>> {
      co_return detail::call_stage(fn, std::move(in), env);
    };
  } else {
    return [fn = std::move(fn)](In in, const ActionEnv &env) mutable -> Task<Result<Out>> {
      return detail::call_stage(fn, std::move(in), env);
    };
  }
}

} // namespace qbuem

/** @} */
