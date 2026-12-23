#pragma once

/**
 * @file qbuem/pipeline/saga.hpp
 * @brief Saga pattern — SagaStep, SagaOrchestrator
 * @defgroup qbuem_saga Saga
 * @ingroup qbuem_pipeline
 *
 * The Saga pattern decomposes a distributed transaction into sequential steps,
 * and on intermediate failure compensates already-completed steps in reverse order.
 *
 * ## Behavior overview
 * 1. `SagaOrchestrator::run(input)` executes registered steps in order.
 * 2. If step N fails, compensation functions are called in reverse order: N-1, N-2, ... 0.
 * 3. Compensation failures are recorded in `compensation_failures_` without raising exceptions.
 *
 * ## Usage example
 * @code
 * SagaOrchestrator<Order> saga;
 * saga.add_step(SagaStep<Order, Order>{
 *     .name      = "reserve_inventory",
 *     .execute   = [](Order o) -> Task<Result<Order>> { ... co_return o; },
 *     .compensate = [](Order o) -> Task<void> { ... co_return; },
 * });
 * auto result = co_await saga.run(order, ctx);
 * @endcode
 * @{
 */

#include <qbuem/common.hpp>
#include <qbuem/core/task.hpp>
#include <qbuem/pipeline/concepts.hpp>
#include <qbuem/pipeline/context.hpp>

#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace qbuem {

/**
 * @brief A single execution step in a Saga distributed transaction.
 *
 * Each step consists of an `execute` function and a `compensate` function.
 * If `execute` succeeds, execution proceeds to the next step.
 * If a subsequent step fails, `compensate` is called in reverse order.
 *
 * @tparam In  Step input type.
 * @tparam Out Step output type.
 */
template <typename In, typename Out>
struct SagaStep {
    /** @brief Step name (used in logging and error messages). */
    std::string name;

    /**
     * @brief Step execution function.
     *
     * Anything that can be the function of a pipeline stage: `Task<Result<Out>>(In)`, or
     * `Out(In)` if it does not wait, and it can take an `ActionEnv` as well.
     *
     * @param input Step input value.
     */
    StageFn<In, Out> execute;

    /**
     * @brief Compensation (rollback) function.
     *
     * Called during rollback caused by a failure in a subsequent step.
     * Receives the original input value and undoes the step's side effects.
     *
     * @param input Original input value that the step processed.
     */
    std::function<Task<void>(In)> compensate;
};

/**
 * @brief Orchestrator that executes Saga steps sequentially and performs reverse compensation on failure.
 *
 * ### Execution flow
 * ```
 * step[0].execute → step[1].execute → ... → step[N].execute
 *                                              ↓ failure
 * step[N-1].compensate ← ... ← step[1].compensate ← step[0].compensate
 * ```
 *
 * ### Compensation failure handling
 * Even if a compensation function throws, the orchestrator does not stop;
 * it continues executing the remaining compensation steps.
 * Compensation failures can be queried via `compensation_failures()`.
 *
 * @tparam T Pipeline item type (input/output type for each step).
 */
template <typename T>
class SagaOrchestrator {
public:
    /**
     * @brief Registers steps in order.
     *
     * The registration order determines the execution order.
     * Compensation is performed in reverse order.
     *
     * @param step Saga step to register.
     * @returns `*this` reference for method chaining.
     */
    SagaOrchestrator& add_step(SagaStep<T, T> step) {
        steps_.push_back(std::move(step));
        return *this;
    }

    /**
     * @brief Executes all registered steps sequentially.
     *
     * If step N fails, compensation functions are called in reverse from step N-1 to 0.
     * If all steps succeed, the final step's output value is returned.
     *
     * @param input Initial input value to pass to the first step.
     * @param ctx   Saga execution context (may include a `SagaId` slot).
     * @returns `Task<Result<T>>` with the final output on success, or an error on failure.
     */
    Task<Result<T>> run(T input, Context ctx = {}) {
        std::vector<Done> done;
        done.reserve(steps_.size());
        ActionEnv env{.ctx = std::move(ctx), .stop = {}, .worker_idx = 0, .registry = &global_registry()};
        T current = std::move(input);
        for (size_t i = 0; i < steps_.size(); ++i) {
            const auto& step = steps_[i];
            // Kept only for steps that can be undone, and not for the last: nothing fails after it.
            const bool keep = step.compensate && i + 1 < steps_.size();
            std::optional<T> before;
            if (keep) before.emplace(current);
            std::optional<Result<T>> result;
            std::exception_ptr thrown;
            try {
                result.emplace(co_await step.execute(std::move(current), env));
            } catch (...) {
                thrown = std::current_exception();
            }
            if (thrown || !*result) {
                co_await compensate(done);
                if (thrown) std::rethrow_exception(thrown);
                co_return std::move(*result);
            }
            current = std::move(**result);
            if (keep) done.push_back({i, std::move(*before)});
        }
        co_return current;
    }

    /// Names of the steps whose compensation threw, over all runs: these need to be looked after by hand.
    [[nodiscard]] std::vector<std::string> compensation_failures() const {
        const std::lock_guard lock(failures_->mu);
        return failures_->names;
    }

private:
    struct Done {
        size_t step;
        T input;
    };

    /// The latest first.
    Task<void> compensate(std::vector<Done>& done) {
        for (; !done.empty(); done.pop_back()) {
            const SagaStep<T, T>& step = steps_[done.back().step];
            try {
                co_await step.compensate(std::move(done.back().input));
            } catch (...) {
                const std::lock_guard lock(failures_->mu);
                failures_->names.push_back(step.name);
            }
        }
    }

    std::vector<SagaStep<T, T>> steps_;
    struct Failures {
        std::mutex mu;
        std::vector<std::string> names;
    };
    std::shared_ptr<Failures> failures_ = std::make_shared<Failures>(); // so that this can be moved
};

} // namespace qbuem

/** @} */
