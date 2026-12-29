/**
 * @file tests/pipeline/pipeline_advanced_test.cpp
 * @brief Unit tests for advanced pipeline features
 */

#include "test.hpp"

#include <qbuem/core/awaiters.hpp>
#include <qbuem/core/dispatcher.hpp>
#include <qbuem/core/task.hpp>
#include <qbuem/pipeline/checkpoint.hpp>
#include <qbuem/pipeline/context.hpp>
#include <qbuem/pipeline/health.hpp>
#include <qbuem/pipeline/idempotency.hpp>
#include <qbuem/pipeline/message_bus.hpp>
#include <qbuem/pipeline/observability.hpp>
#include <qbuem/pipeline/saga.hpp>
#include <qbuem/pipeline/slo.hpp>
#include <qbuem/pipeline/task_group.hpp>

#include <atomic>
#include <chrono>
#include <memory>
#include <string>
#include <thread>
#include <vector>

using namespace qbuem;
using namespace std::chrono_literals;

// ─── RunGuard helper ──────────────────────────────────────────────────────────

struct RunGuard {
    Dispatcher dispatcher;
    std::jthread thread;

    explicit RunGuard(size_t threads = 1) : dispatcher(threads) {
        thread = std::jthread([this] { dispatcher.run(); });
    }
    ~RunGuard() {
        dispatcher.stop();
        thread.join();
    }

    // Named coroutine (not lambda) to prevent GCC HALO placing the frame on
    // run_and_wait's stack and causing stack-use-after-scope under ASan.
    template <typename F>
    static Task<void> run_coro(F f, std::shared_ptr<std::atomic<bool>> done) {
        co_await f();
        done->store(true, std::memory_order_release);
    }

    template <typename F>
    void run_and_wait(F&& f, std::chrono::milliseconds timeout = 5s) {
        auto done = std::make_shared<std::atomic<bool>>(false);
        dispatcher.spawn(run_coro(std::forward<F>(f), done));
        auto deadline = std::chrono::steady_clock::now() + timeout;
        while (!done->load(std::memory_order_acquire) &&
               std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(1ms);
        EXPECT_TRUE(done->load()) << "Timed out waiting for task";
    }
};

// ─── HistogramMetrics ─────────────────────────────────────────────────────────

TEST(HistogramMetricsTest, InitialCountsAreZero) {
    HistogramMetrics hist({1000, 10000, 100000});
    auto counts = hist.bucket_counts();
    EXPECT_EQ(counts.size(), 4u);
    for (auto c : counts) EXPECT_EQ(c, 0u);
}

TEST(HistogramMetricsTest, ObserveBelowFirstBound) {
    HistogramMetrics hist({1000, 10000});
    hist.observe(500);
    auto counts = hist.bucket_counts();
    EXPECT_EQ(counts[0], 1u);
    EXPECT_EQ(counts[1], 0u);
    EXPECT_EQ(counts[2], 0u);
}

TEST(HistogramMetricsTest, ObserveExactBound) {
    HistogramMetrics hist({1000, 10000});
    hist.observe(1000);
    auto counts = hist.bucket_counts();
    EXPECT_EQ(counts[0], 1u);
}

TEST(HistogramMetricsTest, ObserveBeyondAllBounds) {
    HistogramMetrics hist({1000, 10000});
    hist.observe(99999);
    auto counts = hist.bucket_counts();
    EXPECT_EQ(counts[2], 1u);
}

TEST(HistogramMetricsTest, MultipleObservations) {
    HistogramMetrics hist({1000, 10000});
    hist.observe(100);
    hist.observe(500);
    hist.observe(2000);
    hist.observe(50000);
    auto counts = hist.bucket_counts();
    EXPECT_EQ(counts[0], 2u);
    EXPECT_EQ(counts[1], 1u);
    EXPECT_EQ(counts[2], 1u);
}

TEST(HistogramMetricsTest, ResetClearsAllBuckets) {
    HistogramMetrics hist({1000, 10000});
    hist.observe(500);
    hist.observe(5000);
    hist.reset();
    auto counts = hist.bucket_counts();
    for (auto c : counts) EXPECT_EQ(c, 0u);
}

TEST(HistogramMetricsTest, UpperBoundsAccessible) {
    HistogramMetrics hist({100, 500, 1000});
    const auto& bounds = hist.upper_bounds();
    ASSERT_EQ(bounds.size(), 3u);
    EXPECT_EQ(bounds[0], 100u);
    EXPECT_EQ(bounds[1], 500u);
    EXPECT_EQ(bounds[2], 1000u);
}

// ─── PipelineVersion ──────────────────────────────────────────────────────────

TEST(PipelineVersionTest, ToStringFormat) {
    PipelineVersion v{1, 2, 3};
    EXPECT_EQ(v.to_string(), "1.2.3");
}

TEST(PipelineVersionTest, ZeroVersion) {
    PipelineVersion v{};
    EXPECT_EQ(v.to_string(), "0.0.0");
}

TEST(PipelineVersionTest, CompatibleWithSameMajor) {
    PipelineVersion v1{2, 0, 0};
    PipelineVersion v2{2, 5, 1};
    EXPECT_TRUE(v1.compatible_with(v2));
    EXPECT_TRUE(v2.compatible_with(v1));
}

TEST(PipelineVersionTest, IncompatibleDifferentMajor) {
    PipelineVersion v1{1, 9, 9};
    PipelineVersion v2{2, 0, 0};
    EXPECT_FALSE(v1.compatible_with(v2));
}

TEST(PipelineVersionTest, ComparisonOperators) {
    PipelineVersion v1{1, 0, 0};
    PipelineVersion v2{2, 0, 0};
    EXPECT_LT(v1, v2);
    EXPECT_GT(v2, v1);
    EXPECT_EQ(v1, v1);
}

// ─── ActionHealth ─────────────────────────────────────────────────────────────

TEST(ActionHealthTest, DefaultState) {
    ActionHealth ah;
    EXPECT_EQ(ah.circuit_state, "CLOSED");
    EXPECT_DOUBLE_EQ(ah.error_rate_1m, 0.0);
    EXPECT_EQ(ah.p99_us, 0u);
    EXPECT_EQ(ah.queue_depth, 0u);
    EXPECT_EQ(ah.items_processed, 0u);
}

TEST(ActionHealthTest, ToJsonContainsName) {
    ActionHealth ah;
    ah.name = "my_action";
    ah.circuit_state = "OPEN";
    ah.items_processed = 42;
    std::string json = ah.to_json();
    EXPECT_NE(json.find("my_action"), std::string::npos);
    EXPECT_NE(json.find("OPEN"), std::string::npos);
}

// ─── SloConfig ────────────────────────────────────────────────────────────────

TEST(SloConfigTest, CanBeConstructed) {
    SloConfig cfg;
    SUCCEED();
}

// ─── CheckpointData ───────────────────────────────────────────────────────────

TEST(CheckpointDataTest, DefaultValues) {
    CheckpointData cd;
    EXPECT_EQ(cd.offset, 0u);
    EXPECT_TRUE(cd.metadata_json.empty());
}

TEST(CheckpointDataTest, CanSetFields) {
    CheckpointData cd;
    cd.offset = 12345;
    cd.metadata_json = "{\"batch\":42}";
    cd.saved_at = std::chrono::system_clock::now();
    EXPECT_EQ(cd.offset, 12345u);
    EXPECT_EQ(cd.metadata_json, "{\"batch\":42}");
}

// ─── InMemoryCheckpointStore ──────────────────────────────────────────────────

TEST(InMemoryCheckpointStoreTest, SaveAndLoad) {
    RunGuard rg;
    rg.run_and_wait([]() -> Task<void> {
        auto store = std::make_shared<InMemoryCheckpointStore>();
        auto save_result = co_await store->save("pipeline-A", 100, "{\"key\":1}");
        EXPECT_TRUE(save_result.has_value());
        auto load_result = co_await store->load("pipeline-A");
        EXPECT_TRUE(load_result.has_value());
        EXPECT_EQ(load_result->offset, 100u);
        EXPECT_EQ(load_result->metadata_json, "{\"key\":1}");
    });
}

TEST(InMemoryCheckpointStoreTest, LoadNonExistentReturnsError) {
    RunGuard rg;
    rg.run_and_wait([]() -> Task<void> {
        auto store = std::make_shared<InMemoryCheckpointStore>();
        auto result = co_await store->load("nonexistent-pipeline");
        EXPECT_FALSE(result.has_value());
    });
}

// ─── InMemoryIdempotencyStore ─────────────────────────────────────────────────

TEST(InMemoryIdempotencyStoreTest, NewKeyIsInserted) {
    RunGuard rg;
    rg.run_and_wait([]() -> Task<void> {
        auto store = std::make_shared<InMemoryIdempotencyStore>();
        bool is_new = co_await store->set_if_absent("key-1", std::chrono::hours{1});
        EXPECT_TRUE(is_new);
    });
}

TEST(InMemoryIdempotencyStoreTest, DuplicateKeyIsRejected) {
    RunGuard rg;
    rg.run_and_wait([]() -> Task<void> {
        auto store = std::make_shared<InMemoryIdempotencyStore>();
        co_await store->set_if_absent("key-dup", std::chrono::hours{1});
        bool is_new = co_await store->set_if_absent("key-dup", std::chrono::hours{1});
        EXPECT_FALSE(is_new);
    });
}

TEST(InMemoryIdempotencyStoreTest, GetReturnsTrueForExistingKey) {
    RunGuard rg;
    rg.run_and_wait([]() -> Task<void> {
        auto store = std::make_shared<InMemoryIdempotencyStore>();
        co_await store->set_if_absent("key-get", std::chrono::hours{1});
        bool exists = co_await store->get("key-get");
        EXPECT_TRUE(exists);
    });
}

TEST(InMemoryIdempotencyStoreTest, GetReturnsFalseForMissingKey) {
    RunGuard rg;
    rg.run_and_wait([]() -> Task<void> {
        auto store = std::make_shared<InMemoryIdempotencyStore>();
        bool exists = co_await store->get("missing-key");
        EXPECT_FALSE(exists);
    });
}

// ─── SagaOrchestrator ─────────────────────────────────────────────────────────

TEST(SagaOrchestratorTest, AllStepsSucceed) {
    RunGuard rg;
    rg.run_and_wait([]() -> Task<void> {
        SagaOrchestrator<int> saga;
        saga.add_step(SagaStep<int, int>{
            .name    = "double",
            .execute = [](int x) -> Task<Result<int>> { co_return x * 2; },
            .compensate = [](int) -> Task<void> { co_return; },
        });
        saga.add_step(SagaStep<int, int>{
            .name    = "add_one",
            .execute = [](int x) -> Task<Result<int>> { co_return x + 1; },
            .compensate = [](int) -> Task<void> { co_return; },
        });
        auto r = co_await saga.run(5);
        EXPECT_TRUE(r.has_value());
        EXPECT_EQ(*r, 11);  // (5 * 2) + 1 = 11
    });
}

// With nothing to undo the caller gets what the first step has thrown, also if the step does not wait.
TEST(SagaOrchestratorTest, TheFirstStepThrows) {
    RunGuard rg;
    rg.run_and_wait([]() -> Task<void> {
        for (const bool waits : {false, true}) {
            SagaOrchestrator<int> saga;
            const auto undo = [](int) -> Task<void> { ADD_FAILURE(); co_return; };
            if (waits) saga.add_step({.name = "1", .execute = [](int) -> Task<Result<int>> { co_await qbuem::sleep(1); throw std::runtime_error("no"); co_return 1; }, .compensate = undo});
            else saga.add_step({.name = "1", .execute = [](int) -> int { throw std::runtime_error("no"); }, .compensate = undo});
            std::string what;
            try { (void)co_await saga.run(1); } catch (const std::runtime_error& e) { what = e.what(); }
            EXPECT_EQ(what, "no") << waits;
        }
    });
}

TEST(SagaOrchestratorTest, FailureTriggersCompensation) {
    RunGuard rg;
    rg.run_and_wait([]() -> Task<void> {
        // atomic<int> in the coroutine frame (heap) — safe to capture by ref
        // from compensate lambda because saga awaits compensation before returning.
        std::atomic<int> compensated{0};

        SagaOrchestrator<int> saga;
        saga.add_step(SagaStep<int, int>{
            .name    = "step-1",
            .execute = [](int x) -> Task<Result<int>> { co_return x + 1; },
            .compensate = [&compensated](int) -> Task<void> {
                compensated.fetch_add(1, std::memory_order_relaxed);
                co_return;
            },
        });
        saga.add_step(SagaStep<int, int>{
            .name    = "step-2-fail",
            .execute = [](int) -> Task<Result<int>> {
                co_return unexpected(std::make_error_code(std::errc::operation_canceled));
            },
            .compensate = [](int) -> Task<void> { co_return; },
        });

        auto r = co_await saga.run(10);
        EXPECT_FALSE(r.has_value());
        EXPECT_EQ(compensated.load(), 1);
        EXPECT_TRUE(saga.compensation_failures().empty());
    });
}

// `undo` gets what the step gave, `compensate` what it was given; with and without waiting.
TEST(SagaOrchestratorTest, UndoReceivesTheResult) {
    RunGuard rg;
    rg.run_and_wait([]() -> Task<void> {
        for (const bool waits : {false, true}) {
            std::vector<std::string> seen;
            SagaOrchestrator<int> saga;
            for (const int n : {1, 2, 3, 4, 5, 6}) { // more than are kept in place
                SagaStep<int, int> step{.name = std::to_string(n), .execute = [](int x) -> int { return x * 2; }, .compensate = {}};
                if (waits) step.execute = [](int x) -> Task<Result<int>> { co_await qbuem::sleep(1); co_return x * 2; };
                step.compensate = [&seen, n](int x) -> Task<void> { seen.push_back("c" + std::to_string(n) + ":" + std::to_string(x)); co_return; };
                if (n % 2 == 0) step.undo = [&seen, n](int x) -> Task<void> { seen.push_back("u" + std::to_string(n) + ":" + std::to_string(x)); co_return; };
                saga.add_step(std::move(step));
            }
            saga.add_step({.name = "no", .execute = [](int) -> Result<int> { return unexpected(std::make_error_code(std::errc::io_error)); }, .compensate = {}});
            const auto r = co_await saga.run(1);
            EXPECT_FALSE(r.has_value());
            const std::vector<std::string> want{"u6:64", "c5:16", "u4:16", "c3:4", "u2:4", "c1:1"};
            EXPECT_EQ(seen, want) << waits;
        }
    });
}

// ─── MessageBus ───────────────────────────────────────────────────────────────

// Calls that are waiting for their turn when the subscription ends are not made any more.
TEST(MessageBusTest, NoCallAfterCancel) {
    RunGuard rg;
    auto calls = std::make_shared<std::atomic<int>>(0);
    rg.run_and_wait([&rg, calls]() -> Task<void> {
        MessageBus bus;
        bus.start(rg.dispatcher);
        auto sub = bus.subscribe("t", [calls](MessageBus::Msg, Context) -> Task<Result<void>> {
            calls->fetch_add(1);
            co_return Result<void>{};
        });
        for (int i = 0; i < 10; ++i) EXPECT_TRUE(bus.try_publish("t", i));
        sub.cancel(); // on the thread that would call it
        const int before = calls->load();
        co_await qbuem::sleep(20);
        EXPECT_EQ(calls->load(), before);
    });
}

TEST(MessageBusTest, SubscribeAndPublish) {
    RunGuard rg(2);
    // received is shared_ptr because the subscriber lambda is a concurrent coroutine
    // not awaited by the outer coroutine, so its frame is independent.
    auto received = std::make_shared<std::atomic<int>>(0);
    rg.run_and_wait([&rg, received]() -> Task<void> {
        MessageBus bus;
        bus.start(rg.dispatcher);

        auto sub = bus.subscribe("test-topic",
            [received](MessageBus::Msg msg, Context) -> Task<Result<void>> {
                (void)msg;
                received->fetch_add(1, std::memory_order_relaxed);
                co_return {};
            });

        co_await bus.publish("test-topic", std::string{"hello"});
        co_await bus.publish("test-topic", std::string{"world"});
        // publish() co_awaits each handler synchronously — no extra wait needed.
        EXPECT_EQ(received->load(), 2);
    });
}

TEST(MessageBusTest, SubscriberCount) {
    RunGuard rg;
    rg.run_and_wait([&rg]() -> Task<void> {
        MessageBus bus;
        bus.start(rg.dispatcher);

        EXPECT_EQ(bus.subscriber_count("topic-x"), 0u);

        auto sub1 = bus.subscribe("topic-x",
            [](MessageBus::Msg, Context) -> Task<Result<void>> { co_return {}; });
        auto sub2 = bus.subscribe("topic-x",
            [](MessageBus::Msg, Context) -> Task<Result<void>> { co_return {}; });

        EXPECT_EQ(bus.subscriber_count("topic-x"), 2u);

        {
            auto s = std::move(sub1);
        }
        // After sub1 destroyed, count drops; just verify no crash
        co_return;
    });
}

TEST(MessageBusTest, TryPublishNonBlocking) {
    RunGuard rg;
    rg.run_and_wait([&rg]() -> Task<void> {
        MessageBus bus;
        bus.start(rg.dispatcher);

        auto sub = bus.subscribe("fire-forget",
            [](MessageBus::Msg, Context) -> Task<Result<void>> { co_return {}; });

        bool ok = bus.try_publish("fire-forget", 42);
        (void)ok;
        co_return;
    });
}

// RCU correctness: publishing (snapshot reads) concurrently with continuous
// subscribe/unsubscribe (copy-on-write of the subscriber list) must be race-free.
// This is the guarantee the shared_ptr<const vector<Sub>> snapshot provides —
// validated under TSan + ASan. try_publish is synchronous, so no reactor needed.
TEST(MessageBusTest, ConcurrentPublishAndSubscribeIsRaceFree) {
    MessageBus bus;
    std::atomic<bool> stop{false};
    std::atomic<uint64_t> pubs{0};

    std::jthread pub([&] {
        while (!stop.load(std::memory_order_relaxed)) {
            bus.try_publish("hot", 7);
            pubs.fetch_add(1, std::memory_order_relaxed);
        }
    });

    std::vector<std::jthread> mutators;
    for (int t = 0; t < 3; ++t)
        mutators.emplace_back([&] {
            while (!stop.load(std::memory_order_relaxed)) {
                auto sub = bus.subscribe(
                    "hot",
                    [](MessageBus::Msg, Context) -> Task<Result<void>> { co_return {}; });
                // Subscription RAII drops here → unsubscribe (COW remove).
            }
        });

    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    stop.store(true, std::memory_order_relaxed);
    pub.join();
    for (auto& m : mutators) m.join();

    EXPECT_GT(pubs.load(), 0u); // made progress; sanitizers assert no race/crash
}

// ─── TaskGroup ────────────────────────────────────────────────────────────────

// Named (non-lambda) coroutine: GCC HALO does not elide heap allocation for
// named functions, unlike lambdas where HALO can place the frame on C stack.
static Task<Result<void>> task_group_worker(
        std::shared_ptr<std::atomic<int>> total, int i) {
    total->fetch_add(i + 1, std::memory_order_relaxed);
    co_return {};
}

TEST(TaskGroupTest, SpawnAndJoinAll) {
    RunGuard rg(2);
    rg.run_and_wait([]() -> Task<void> {
        auto total = std::make_shared<std::atomic<int>>(0);
        TaskGroup group;

        for (int i = 0; i < 5; ++i) {
            group.spawn(task_group_worker(total, i));
        }

        co_await group.join();
        EXPECT_EQ(total->load(), 1 + 2 + 3 + 4 + 5);
    });
}

// A token that is asked for before or after the end of everything says the same.
TEST(TaskGroupTest, TokensBeforeAndAfter) {
    const auto fails = []() -> Task<Result<void>> { co_return unexpected(std::make_error_code(std::errc::io_error)); };
    TaskGroup early;
    int calls = 0;
    const std::stop_callback on_stop(early.stop_token(), [&] {
        ++calls;
        EXPECT_TRUE(early.stop_token().stop_requested()); // no lock is held here
    });
    EXPECT_FALSE(early.stop_token().stop_requested());
    early.spawn(fails());
    EXPECT_EQ(calls, 1);
    EXPECT_EQ(early.join().await_resume().error(), std::errc::io_error);

    TaskGroup late;
    late.spawn(fails());
    EXPECT_TRUE(late.stop_token().stop_requested());

    TaskGroup cancelled;
    cancelled.cancel();
    cancelled.cancel();
    EXPECT_TRUE(cancelled.stop_token().stop_requested());
    EXPECT_TRUE(cancelled.join().await_resume().has_value()) << "to be cancelled is not an error";
}

TEST(TaskGroupTest, ValuesWithoutWaiting) {
    TaskGroup g;
    for (int i = 0; i < 20; ++i) g.spawn([](int n) -> Task<Result<int>> { co_return n; }(i));
    auto values = g.join_all<int>();
    ASSERT_TRUE(values.await_ready());
    const auto all = values.await_resume();
    ASSERT_TRUE(all.has_value());
    ASSERT_EQ(all->size(), 20u);
    for (int i = 0; i < 20; ++i) EXPECT_EQ((*all)[static_cast<size_t>(i)], i);
    g.spawn([]() -> Task<Result<int>> { co_return 7; }()); // and again
    EXPECT_EQ(g.join_all<int>().await_resume().value(), std::vector{7});
}
