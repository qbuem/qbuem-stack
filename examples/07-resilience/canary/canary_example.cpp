/**
 * @file canary_example.cpp
 * @brief CanaryRouter — gradual canary deployment example.
 *
 * Coverage:
 * - CanaryRouter::set_stable / set_canary / push / canary_percent
 * - set_canary_percent / rollback_to_stable
 * - CanaryMetrics record_success / record_error / error_rate / avg_latency_us
 * - RolloutConfig steps / max_error_delta / max_latency_ratio / on_rollback
 */

#include <qbuem/pipeline/canary.hpp>
#include <qbuem/compat/print.hpp>

#include <cstdlib>
#include <string>
#include <vector>

// Unlike assert() also in a release build.
#define CHECK(what) \
  do { \
    if (!(what)) { \
      std::println("not so: {}", #what); \
      std::exit(1); \
    } \
  } while (false)

using namespace qbuem;

struct Request {
    int  id;
    bool is_canary_eligible;
};

int main() {
    std::println("[CanaryRouter] basic routing demo");

    // ─── 1. Basic routing setup ───────────────────────────────────────────────
    CanaryRouter<Request> router;

    std::vector<Request> stable_received;
    std::vector<Request> canary_received;

    router.set_stable([&](Request r) -> bool {
        stable_received.push_back(r);
        return true;
    });
    router.set_canary([&](Request r) -> bool {
        canary_received.push_back(r);
        return true;
    });

    // Initial: canary_pct=0 → all go to stable
    CHECK(router.canary_percent() == 0u);

    for (int i = 0; i < 10; ++i)
        router.push(Request{i, true});

    CHECK(stable_received.size() == 10u);
    CHECK(canary_received.empty());
    std::println("[CanaryRouter] 0% canary: stable={} canary={}",
                stable_received.size(), canary_received.size());

    // ─── 2. Canary 50% ───────────────────────────────────────────────────────
    router.set_canary_percent(50);
    CHECK(router.canary_percent() == 50u);

    stable_received.clear();
    canary_received.clear();

    // 1000 pushes → roughly 50% canary distribution
    for (int i = 0; i < 1000; ++i)
        router.push(Request{i, true});

    size_t total = stable_received.size() + canary_received.size();
    CHECK(total == 1000u);
    // Allow 50% ± 15% (random)
    CHECK(canary_received.size() > 300u);
    CHECK(canary_received.size() < 700u);
    std::println("[CanaryRouter] 50% canary: stable={} canary={}",
                stable_received.size(), canary_received.size());

    // ─── 3. Manual rollback ──────────────────────────────────────────────────
    router.rollback_to_stable();
    CHECK(router.canary_percent() == 0u);
    stable_received.clear();
    canary_received.clear();
    for (int i = 0; i < 10; ++i)
        router.push(Request{i, true});
    CHECK(stable_received.size() == 10u);
    CHECK(canary_received.empty());
    std::println("[CanaryRouter] rollback_to_stable: OK");

    // ─── 4. CanaryMetrics ────────────────────────────────────────────────────
    CanaryMetrics metrics;
    metrics.record_success(100);
    metrics.record_success(200);
    metrics.record_error();

    double err_rate = metrics.error_rate();
    CHECK(err_rate > 0.0 && err_rate < 1.0);
    uint64_t avg_lat = metrics.avg_latency_us();
    CHECK(avg_lat == 150u);  // (100+200)/2

    std::println("[CanaryMetrics] error_rate={:.3f} avg_latency={} us",
                err_rate, avg_lat);
    std::println("[CanaryMetrics] OK");

    // ─── 5. 100% canary ──────────────────────────────────────────────────────
    router.set_canary_percent(100);
    stable_received.clear();
    canary_received.clear();
    for (int i = 0; i < 10; ++i)
        router.push(Request{i, true});
    CHECK(canary_received.size() == 10u);
    CHECK(stable_received.empty());
    std::println("[CanaryRouter] 100% canary: OK");

    std::println("canary_example: ALL OK");
    return 0;
}
