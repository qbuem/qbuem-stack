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

#include <algorithm>
#include <array>
#include <bit>
#include <coroutine>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <system_error>
#include <utility>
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

    /**
     * @brief The same, but receives what the step gave. If it is set, `compensate` is not used.
     *
     * For what is only known afterwards, such as the number under which a payment was made.
     */
    std::function<Task<void>(Out)> undo = {};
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
        const std::lock_guard lock(failures_->mu);
        failures_->of_step.reserve(steps_.size() + 1);
        steps_.push_back(std::move(step));
        failures_->of_step.push_back(0);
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
        const ActionEnv env{.ctx = std::move(ctx), .stop = {}, .worker_idx = 0, .registry = &global_registry()};
        co_return co_await run(std::move(input), env);
    }

    /**
     * @brief The same with an environment of yours, e.g. to use a saga as a stage of a pipeline.
     *
     * Allocates nothing if no step has to wait and at most four can be undone.
     * @param env Must stay until the saga has ended, like the saga itself.
     */
    StageStep<T> run(T input, const ActionEnv& env) const {
        Progress p(std::move(input));
        for (; p.at < steps_.size(); ++p.at) {
            StageStep<T> step = begin(p, env);
            if (!step.await_ready()) {
                try {
                    return go_on(Handover(p), std::move(step), env);
                } catch (...) { // no memory: the step is given up
                    p.thrown = std::current_exception();
                }
            }
            if (p.thrown || !take(p, step)) {
                try {
                    if (!p.done.empty()) return undo(Handover(p));
                } catch (...) {
                    cannot_undo(p);
                }
                if (p.thrown) std::rethrow_exception(p.thrown);
                return Result<T>(unexpected(p.error));
            }
        }
        return Result<T>(std::move(*p.current));
    }

    /// Names of the steps whose compensation threw or could not even be started, over all runs, each as often as that has
    /// happened: these need to be looked after by hand. In the order of the steps.
    [[nodiscard]] std::vector<std::string> compensation_failures() const {
        std::vector<std::string> names;
        const std::lock_guard lock(failures_->mu);
        for (size_t i = 0; i < steps_.size(); ++i) names.insert(names.end(), failures_->of_step[i], steps_[i].name);
        return names;
    }

private:
    struct Done {
        size_t step;
        T value; // the input of the step, or its result for `undo`
    };
    /// What can be undone, the latest last. The first few need no memory of their own.
    class DoneList {
    public:
        [[nodiscard]] bool empty() const noexcept { return n_ == 0; }
        /// So that the next push() needs no memory.
        void reserve_one() {
            if (n_ >= first_.size()) more_.reserve(std::max(more_.capacity(), std::bit_ceil(n_ + 1 - first_.size())));
        }
        void push(size_t step, T value) {
            if (n_ < first_.size()) first_[n_].emplace(step, std::move(value));
            else more_.emplace_back(step, std::move(value));
            ++n_;
        }
        Done pop() {
            --n_;
            if (n_ < first_.size()) {
                Done d = std::move(*first_[n_]);
                first_[n_].reset();
                return d;
            }
            Done d = std::move(more_.back());
            more_.pop_back();
            return d;
        }

    private:
        std::array<std::optional<Done>, 4> first_;
        std::vector<Done> more_;
        size_t n_ = 0;
    };
    struct Progress {
        explicit Progress(T input) : current(std::move(input)) {}
        size_t at = 0;
        std::optional<T> current;
        std::optional<T> before; ///< Input of the current step, if that can be undone.
        DoneList done;
        std::error_code error;
        std::exception_ptr thrown;
    };

    /**
     * Gives a coroutine its progress: taken when the parameters are moved into the coroutine, which is when there is memory
     * for it. Without that the caller still has everything, above all what has to be undone.
     */
    struct Handover {
        explicit Handover(Progress& p) noexcept : from(&p) {}
        Handover(Handover&& o) : p(std::move(*o.from)) {}
        Handover(const Handover&) = delete;
        Handover& operator=(const Handover&) = delete;
        Handover& operator=(Handover&&) = delete;
        ~Handover() = default;
        Progress* from = nullptr;
        std::optional<Progress> p;
    };

    /// Before a step does anything everything is there that is needed to undo it.
    StageStep<T> begin(Progress& p, const ActionEnv& env) const {
        const auto& step = steps_[p.at];
        // Kept only for steps that can be undone, and not for the last: nothing fails after it.
        try {
            if ((step.compensate || step.undo) && p.at + 1 < steps_.size()) p.done.reserve_one();
            if (step.compensate && !step.undo && p.at + 1 < steps_.size()) p.before.emplace(*p.current);
            return step.execute(std::move(*p.current), env);
        } catch (...) {
            p.thrown = std::current_exception();
        }
        return Result<T>(unexpected(std::error_code{}));
    }
    /// The result of a step that has ended. False if it has failed.
    bool take(Progress& p, StageStep<T>& step) const {
        if (p.thrown) return false;
        try {
            Result<T> r = step.await_resume();
            if (!r) {
                p.error = r.error();
                return false;
            }
            p.current.emplace(std::move(*r));
        } catch (...) {
            p.thrown = std::current_exception();
            return false;
        }
        if (p.before) {
            p.done.push(p.at, std::move(*p.before));
        } else if (steps_[p.at].undo && p.at + 1 < steps_.size()) {
            try {
                p.done.push(p.at, *p.current);
            } catch (...) { // the result cannot be copied: the saga fails, and this step is undone too
                p.thrown = std::current_exception();
                p.done.push(p.at, std::move(*p.current));
                return false;
            }
        }
        p.before.reset();
        return true;
    }
    /// From a step on that has to wait.
    Task<Result<T>> go_on(Handover handed, StageStep<T> step, const ActionEnv& env) const {
        Progress& p = *handed.p;
        for (;;) {
            co_await Ended{step};
            if (!take(p, step)) {
                std::optional<Task<Result<T>>> undoing;
                try {
                    undoing.emplace(undo(Handover(p)));
                } catch (...) {
                    cannot_undo(p);
                }
                if (undoing) co_return co_await std::move(*undoing);
                if (p.thrown) std::rethrow_exception(p.thrown);
                co_return unexpected(p.error);
            }
            if (++p.at == steps_.size()) co_return std::move(*p.current);
            step = begin(p, env);
        }
    }
    /// Waits for a step, and leaves the result in it.
    struct Ended {
        StageStep<T>& step;
        [[nodiscard]] bool await_ready() const noexcept { return step.await_ready(); }
        auto await_suspend(std::coroutine_handle<> h) const noexcept { return step.await_suspend(h); }
        void await_resume() const noexcept {}
    };

    /// The latest first. Then gives what has failed.
    Task<Result<T>> undo(Handover handed) const {
        Progress& p = *handed.p;
        while (!p.done.empty()) {
            Done d = p.done.pop();
            const SagaStep<T, T>& step = steps_[d.step];
            try {
                co_await (step.undo ? step.undo : step.compensate)(std::move(d.value));
            } catch (...) {
                failed_to_undo(d.step);
            }
        }
        if (p.thrown) std::rethrow_exception(p.thrown);
        co_return unexpected(p.error);
    }

    void failed_to_undo(size_t step) const noexcept {
        const std::lock_guard lock(failures_->mu);
        ++failures_->of_step[step];
    }
    /// Not even memory for the coroutine that would do it.
    void cannot_undo(Progress& p) const noexcept {
        while (!p.done.empty()) failed_to_undo(p.done.pop().step);
    }

    std::vector<SagaStep<T, T>> steps_;
    struct Failures {
        std::mutex mu;
        std::vector<size_t> of_step; ///< Numbers, because they need no memory when it happens.
    };
    std::shared_ptr<Failures> failures_ = std::make_shared<Failures>(); // so that this can be moved
};

} // namespace qbuem

/** @} */
