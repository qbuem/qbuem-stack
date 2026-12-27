/**
 * @file ordered_action_test.cpp
 * @brief Several workers that keep the order of the items.
 */

#include "test.hpp"

#include <qbuem/core/awaiters.hpp>
#include <qbuem/core/dispatcher.hpp>
#include <qbuem/pipeline/action.hpp>
#include <qbuem/pipeline/static_pipeline.hpp>

#include <atomic>
#include <chrono>
#include <future>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

using namespace qbuem;
using namespace std::chrono_literals;

namespace {

struct Threads {
  Threads() : t([this] { d.run(); }) {}
  ~Threads() {
    EXPECT_EQ(d.drain(20s), 0U);
    d.stop();
    t.join();
  }
  template <typename F>
  void run(F f) {
    const auto done = std::make_shared<std::promise<void>>();
    d.spawn([](F &g, std::shared_ptr<std::promise<void>> p) -> Task<void> {
      co_await g();
      p->set_value();
    }(f, done));
    ASSERT_TRUE(done->get_future().wait_for(30s) == std::future_status::ready);
  }
  Dispatcher d{4};
  std::thread t;
};

/// Takes a different time for each.
struct Work {
  Task<Result<int>> operator()(int i) const {
    most->store(std::max(most->load(), ++*inside));
    co_await sleep(std::chrono::milliseconds((i * 7) % 4));
    if (i % 5 == 0) {
      const auto end = std::chrono::steady_clock::now() + 200us;
      while (std::chrono::steady_clock::now() < end) {}
    }
    --*inside;
    if (i % 10 == 3) co_return std::unexpected(std::error_code(i, std::generic_category()));
    co_return i;
  }
  std::shared_ptr<std::atomic<int>> inside = std::make_shared<std::atomic<int>>(0), most = std::make_shared<std::atomic<int>>(0);
};

void all_in_order(ActionConfig cfg, int n, int at_least_together) {
  Threads w;
  const Work work;
  std::vector<int> errors, results; // each only by one at a time, in turn
  cfg.keep_order = true;
  cfg.on_error = [&](std::error_code e, const Context &) { errors.push_back(e.value()); };
  Action<int, int> a(work, cfg);
  const auto out = std::make_shared<AsyncChannel<ContextualItem<int>>>(8);
  a.start(w.d, out);
  a.scale_to(cfg.min_workers + 100, w.d); // not more than there may be
  EXPECT_LE(a.worker_count(), std::max(cfg.min_workers, cfg.max_workers));
  a.scale_to(cfg.min_workers, w.d);
  std::promise<void> read;
  w.d.spawn([](auto from, std::vector<int> &to, std::promise<void> &p) -> Task<void> {
    while (auto i = co_await from->recv()) to.push_back(i->value);
    p.set_value();
  }(out, results, read));
  w.run([&]() -> Task<void> {
    for (int i = 0; i < n; ++i) (void)co_await a.push(i);
    co_await a.drain();
  });
  out->close();
  read.get_future().wait();
  EXPECT_EQ(static_cast<int>(results.size() + errors.size()), n);
  EXPECT_TRUE(std::ranges::is_sorted(results));
  EXPECT_TRUE(std::ranges::is_sorted(errors));
  EXPECT_GE(work.most->load(), at_least_together);
}

} // namespace

TEST(OrderedActionTest, ManyWorkers) { all_in_order({.min_workers = 6, .max_workers = 6}, 600, 4); }
TEST(OrderedActionTest, OneWorker) { all_in_order({.min_workers = 1, .max_workers = 1}, 60, 1); }
TEST(OrderedActionTest, MoreWhenNeeded) { all_in_order({.min_workers = 1, .max_workers = 5, .channel_cap = 16, .auto_scale = true}, 400, 2); }

TEST(OrderedActionTest, FasterThanOne) {
  const auto time = [](size_t workers) {
    Threads w;
    Action<int, int> a([](int i) -> Task<Result<int>> {
      co_await sleep(2ms);
      co_return i;
    }, {.min_workers = workers, .max_workers = workers, .keep_order = true});
    const auto begun = std::chrono::steady_clock::now();
    a.start(w.d);
    w.run([&]() -> Task<void> {
      for (int i = 0; i < 100; ++i) (void)co_await a.push(i);
      co_await a.drain();
    });
    return std::chrono::steady_clock::now() - begun;
  };
  // One pause of a busy machine is longer than all the work of eight: then once more. If they were not faster, they never would be.
  bool is_faster = false;
  for (int i = 0; i < 5 && !is_faster; ++i) is_faster = time(8) * 3 < time(1);
  EXPECT_TRUE(is_faster);
}

TEST(OrderedActionTest, StoppedInTheMiddle) {
  for (int round = 0; round < 30; ++round) {
    Threads w;
    Action<int, int> a(Work{}, {.min_workers = 4, .keep_order = true});
    const auto out = std::make_shared<AsyncChannel<ContextualItem<int>>>(1024);
    a.start(w.d, out);
    w.run([&]() -> Task<void> {
      for (int i = 0; i < 40; ++i) (void)co_await a.push(i);
      co_await sleep(std::chrono::microseconds(round * 200));
      a.stop();
      co_await a.drain(); // nobody waits for a turn that never comes
    });
    int last = -1;
    while (auto i = out->try_recv()) {
      EXPECT_GT(i->value, last);
      last = i->value;
    }
  }
}

TEST(OrderedActionTest, InAPipeline) {
  Threads w;
  std::vector<int> got;
  struct Sink {
    std::vector<int> *to;
    static Result<void> init() { return {}; }
    Task<Result<void>> sink(int &i) {
      to->push_back(i);
      co_return Result<void>{};
    }
  };
  auto p = PipelineBuilder<int>().add<int>(Work{}, {.min_workers = 4, .keep_order = true}).with_sink(Sink{&got}).build();
  ASSERT_TRUE(p.start(w.d));
  w.run([&]() -> Task<void> {
    for (int i = 0; i < 200; ++i) (void)co_await p.push(i);
    co_await p.drain();
  });
  EXPECT_EQ(got.size(), 180U);
  EXPECT_TRUE(std::ranges::is_sorted(got));
}

TEST(OrderedActionTest, OneThatTakesLongHoldsUpOnlySoMany) {
  Threads w;
  std::atomic<bool> go{false};
  std::atomic<int> begun{0};
  Action<int, int> a([&](int i) -> Task<Result<int>> {
    ++begun;
    while (i == 0 && !go) co_await sleep(1ms);
    co_return i;
  }, {.min_workers = 3, .max_workers = 3, .keep_order = true});
  const auto out = std::make_shared<AsyncChannel<ContextualItem<int>>>(256);
  a.start(w.d, out);
  w.run([&]() -> Task<void> {
    for (int i = 0; i < 100; ++i) (void)co_await a.push(i);
    co_await sleep(50ms);
    EXPECT_EQ(begun, 6); // twice the workers
    EXPECT_EQ(out->size_approx(), 0U);
    go = true;
    co_await a.drain();
  });
  for (int i = 0; i < 100; ++i) {
    const auto r = out->try_recv();
    ASSERT_TRUE(r);
    EXPECT_EQ(r->value, i);
  }
}

TEST(OrderedActionTest, WorkersThatWaitAreAllWoken) {
  Threads w;
  std::atomic<int> inside{0};
  std::atomic<bool> all{false};
  Action<int, int> a([&](int i) -> Task<Result<int>> {
    if (++inside == 4) all = true;
    for (int n = 0; n < 2000 && !all; ++n) co_await sleep(1ms);
    --inside;
    co_return i;
  }, {.min_workers = 4, .keep_order = true});
  a.start(w.d);
  std::this_thread::sleep_for(20ms); // one waits for an item, and three for that one
  w.run([&]() -> Task<void> {
    for (int i = 0; i < 4; ++i) (void)co_await a.push(i);
    co_await a.drain();
  });
  EXPECT_TRUE(all);
}

TEST(OrderedActionTest, EndsWithoutAnyItem) {
  Threads w;
  Action<int, int> a([](int i) { return i; }, {.min_workers = 4, .keep_order = true});
  a.start(w.d);
  std::this_thread::sleep_for(20ms);
  w.run([&]() -> Task<void> { co_await a.drain(); });
  EXPECT_EQ(a.worker_count(), 0U);
}
