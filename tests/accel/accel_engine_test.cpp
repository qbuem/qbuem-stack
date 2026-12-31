// Contexts, deadlines, models that change while everything runs, and competition, with devices that behave badly on purpose.

#include "test.hpp"

#include <qbuem/accel/engine.hpp>
#include <qbuem/core/awaiters.hpp>
#include <qbuem/core/dispatcher.hpp>

#include <atomic>
#include <mutex>
#include <random>
#include <thread>

using namespace qbuem;
using namespace std::chrono_literals;
using accel::Engine;
using Clock = std::chrono::steady_clock;

namespace {

/// Every output is the input times `factor`. How long it takes, and whether it works, can be changed any time.
class Fake final : public accel::Model {
public:
  struct Behaviour {
    std::atomic<bool> hold{false}; ///< Not finished before finish().
    std::atomic<bool> fail{false};
    std::atomic<int> delay_us{0}; ///< 0: finished within start().
    std::atomic<int> started{0};
    std::atomic<bool> lazy{false}; ///< Finished without having computed anything.
  };
  explicit Fake(float factor, std::size_t memory = 1000, std::size_t size = 256) : factor_(factor) {
    inputs_ = {{.name = "in", .shape = {size}}};
    outputs_ = {{.name = "out", .shape = {size}}};
    memory_ = memory;
    ++alive;
  }
  ~Fake() override {
    finish();
    threads_.clear();
    --alive;
  }
  [[nodiscard]] std::string placement() const override { return "nowhere"; }

  void finish() {
    std::vector<accel::Done> all;
    {
      const std::scoped_lock lock(mutex_);
      all.swap(held_);
    }
    for (const auto &d : all) d();
  }
  Behaviour b;
  static inline std::atomic<int> alive{0};

private:
  class FakeWork final : public accel::Work {
  public:
    FakeWork(Fake &m, std::span<std::byte> in, std::span<std::byte> out) : m_(m), in_(in), out_(out) {}
    void start(accel::Done done) noexcept override {
      ++m_.b.started;
      const auto compute = [this] {
        if (m_.b.lazy) return;
        const auto *x = reinterpret_cast<const float *>(in_.data());
        auto *y = reinterpret_cast<float *>(out_.data());
        for (std::size_t i = 0; i < in_.size() / 4; ++i) y[i] = x[i] * m_.factor_;
      };
      if (m_.b.hold) {
        const std::scoped_lock lock(m_.mutex_);
        m_.held_.push_back(std::move(done));
        return;
      }
      if (const int us = m_.b.delay_us; us > 0) {
        const std::scoped_lock lock(m_.mutex_);
        m_.threads_.emplace_back([=, this] {
          std::this_thread::sleep_for(std::chrono::microseconds(us));
          compute();
          done(m_.b.fail ? std::make_error_code(std::errc::io_error) : std::error_code{});
        });
        return;
      }
      compute();
      done(m_.b.fail ? std::make_error_code(std::errc::io_error) : std::error_code{});
    }

  private:
    Fake &m_;
    std::span<std::byte> in_;
    std::span<std::byte> out_;
  };
  Result<std::unique_ptr<accel::Work>> make_work(std::span<const std::span<std::byte>> in, std::span<const std::span<std::byte>> out) override {
    return std::make_unique<FakeWork>(*this, in[0], out[0]);
  }
  float factor_;
  std::mutex mutex_;
  std::vector<accel::Done> held_;
  std::vector<std::jthread> threads_;
};

template <typename F>
void in_reactor(F test) {
  Dispatcher d(1);
  bool finished = false;
  d.spawn([](F &f, Dispatcher &disp, bool &fin) -> Task<void> {
    co_await f();
    fin = true;
    disp.stop();
  }(test, d, finished));
  d.run();
  EXPECT_TRUE(finished);
}

} // namespace

TEST(AccelEngine, GivesOutEachContextOnce) {
  auto e = *Engine::make(std::make_shared<Fake>(2.F), {.contexts = 3});
  std::vector<accel::Context> all;
  for (int i = 0; i < 3; ++i) all.push_back(std::move(*e->try_acquire()));
  EXPECT_NE(all[0].index(), all[1].index());
  EXPECT_NE(all[1].index(), all[2].index());
  EXPECT_FALSE(e->try_acquire());
  EXPECT_FALSE(e->try_acquire(1));
  EXPECT_FALSE(e->try_acquire(3));
  EXPECT_EQ(e->stats().in_use, 3U);
  EXPECT_EQ(e->stats().refused, 3U);
  const auto index = all.back().index();
  all.pop_back();
  EXPECT_EQ(e->try_acquire()->index(), index);
  all.clear();
  EXPECT_EQ(e->stats().in_use, 0U);
}

TEST(AccelEngine, ComputesAndCounts) {
  auto model = std::make_shared<Fake>(2.F);
  auto e = *Engine::make(model);
  in_reactor([&]() -> Task<void> {
    for (int i = 0; i < 100; ++i) {
      auto c = e->try_acquire();
      std::ranges::fill(c->input<float>(), static_cast<float>(i));
      model->b.delay_us = i % 10 == 0 ? 200 : 0;
      model->b.fail = i % 20 == 1;
      const auto r = co_await c->run();
      EXPECT_EQ(r.has_value(), i % 20 != 1);
      EXPECT_EQ(c->output<float>()[255], static_cast<float>(2 * i));
    }
  });
  const auto s = e->stats();
  EXPECT_EQ(s.runs, 95U);
  EXPECT_EQ(s.failed, 5U);
  EXPECT_EQ(s.late, 0U);
  EXPECT_LT(s.p50, 100us);
  EXPECT_GE(s.p99, 200us);
}

TEST(AccelEngine, NobodyWaitsLongerThanTheDeadline) {
  auto model = std::make_shared<Fake>(2.F);
  auto e = *Engine::make(model, {.contexts = 2, .deadline = 3ms});
  model->b.hold = true;
  in_reactor([&]() -> Task<void> {
    for (int i = 0; i < 2; ++i) {
      auto c = e->try_acquire();
      const auto begin = Clock::now();
      const auto r = co_await c->run();
      EXPECT_EQ(r.error(), std::errc::timed_out);
      EXPECT_GE(Clock::now() - begin, 3ms);
      EXPECT_LT(Clock::now() - begin, 200ms); // the machine may be busy
    }
    // The device may still write there.
    EXPECT_FALSE(e->try_acquire());
    EXPECT_EQ(e->stats().in_use, 2U);
    model->b.hold = false;
    model->finish();
    co_await sleep(1ms); // the news comes through the reactor
    for (int i = 0; i < 6; ++i) {
      auto c = e->try_acquire();
      if (!c) {
        ADD_FAILURE() << "not given back";
        co_return;
      }
      std::ranges::fill(c->input<float>(), 5.F);
      EXPECT_TRUE(co_await c->run());
      EXPECT_EQ(c->output<float>()[0], 10.F);
    }
  });
  EXPECT_EQ(e->stats().late, 2U);
}

TEST(AccelEngine, WithMemoryOfYourOwn) {
  const accel::Pages camera(2 * accel::page_size());
  const auto size = accel::page_size();
  auto e = *Engine::make(std::make_shared<Fake>(3.F), {.contexts = 2, .inputs = {camera.bytes().subspan(0, 1024), camera.bytes().subspan(size, 1024)}});
  camera.as<float>()[size / 4] = 7;
  in_reactor([&]() -> Task<void> {
    auto c = e->try_acquire(1);
    EXPECT_EQ(c->input<float>().data(), camera.as<float>().data() + size / 4);
    EXPECT_TRUE(co_await c->run());
    EXPECT_EQ(c->output<float>()[0], 21.F);
  });
  EXPECT_FALSE(Engine::make(std::make_shared<Fake>(3.F), {.contexts = 2, .inputs = {camera.bytes().first(1024)}}));
  EXPECT_FALSE(Engine::make(std::make_shared<Fake>(3.F), {.contexts = 1, .inputs = {camera.bytes().first(1020)}}));
}

TEST(AccelEngine, TheBudgetIsKept) {
  const auto page = accel::page_size();
  const auto budget = std::make_shared<accel::Budget>(4 * page + 2500);
  EXPECT_EQ(Engine::make(std::make_shared<Fake>(1.F), {.contexts = 3, .budget = budget}).error(), std::errc::not_enough_memory);
  EXPECT_EQ(budget->used(), 0U);
  {
    auto e = *Engine::make(std::make_shared<Fake>(1.F, 1000), {.contexts = 2, .budget = budget});
    EXPECT_EQ(budget->used(), 4 * page + 1000);
    EXPECT_EQ(e->stats().bytes, budget->used());
    EXPECT_EQ(e->inject(std::make_shared<Fake>(1.F, 1501)).error(), std::errc::not_enough_memory); // both have to fit
    EXPECT_TRUE(e->inject(std::make_shared<Fake>(1.F, 1500)));
    EXPECT_EQ(budget->used(), 4 * page + 1500);
    EXPECT_EQ(e->compete(std::make_shared<Fake>(1.F)).error(), std::errc::not_enough_memory);
    auto broken = std::make_shared<Fake>(1.F, 100);
    broken->b.fail = true;
    EXPECT_FALSE(e->inject(broken));
    EXPECT_EQ(budget->used(), 4 * page + 1500);
  }
  EXPECT_EQ(budget->used(), 0U);
  EXPECT_FALSE(budget->take(SIZE_MAX));
}

TEST(AccelEngine, AWrongModelChangesNothing) {
  auto first = std::make_shared<Fake>(2.F);
  auto e = *Engine::make(first);
  auto broken = std::make_shared<Fake>(3.F);
  broken->b.fail = true;
  EXPECT_FALSE(e->inject(broken));
  EXPECT_FALSE(e->inject(nullptr));
  EXPECT_FALSE(e->inject(std::make_shared<Fake>(3.F, 1000, 255)));
  EXPECT_EQ(e->model(), first);
  EXPECT_EQ(e->stats().injected, 0U);
  EXPECT_FALSE(Engine::make(broken));
  EXPECT_FALSE(Engine::make(nullptr));
  EXPECT_FALSE(Engine::make(first, {.contexts = 0}));
  EXPECT_FALSE(Engine::make(first, {.contexts = 65}));
}

TEST(AccelEngine, ModelsChangeWhileItRuns) {
  constexpr int kThreads = 4;
  constexpr std::size_t kContexts = 6; // more than threads: there must always be one
  const int before = Fake::alive;
  {
    auto e = *Engine::make(std::make_shared<Fake>(1.F), {.contexts = kContexts});
    std::atomic<bool> stop{false};
    std::atomic<int> wrong{0};
    std::atomic<int> runs{0};
    std::vector<std::jthread> threads;
    for (int t = 0; t < kThreads; ++t)
      threads.emplace_back([&, t] {
        std::mt19937 random(static_cast<unsigned>(t));
        while (!stop) {
          auto c = random() % 2 == 0 ? e->try_acquire() : e->try_acquire(random() % kContexts);
          if (!c) continue;
          const auto x = static_cast<float>(random() % 1000 + 1);
          std::ranges::fill(c->input<float>(), x);
          auto step = c->run();
          if (!step.await_ready() || !step.await_resume()) ++wrong;
          // All of it by the same model.
          const float factor = c->output<float>()[0] / x;
          if (factor != std::round(factor) || factor < 1) ++wrong;
          for (const float y : c->output<float>()) wrong += y == x * factor ? 0 : 1;
          ++runs;
        }
      });
    while (runs < kThreads) std::this_thread::yield(); // or all may be over before a thread begins
    std::weak_ptr<accel::Model> old = e->model();
    for (int i = 0; i < 200; ++i) {
      ASSERT_TRUE(e->inject(std::make_shared<Fake>(static_cast<float>(i % 7 + 1))));
      EXPECT_TRUE(old.expired()) << "the old model is still in memory";
      old = e->model();
    }
    stop = true;
    threads.clear();
    EXPECT_EQ(wrong, 0);
    EXPECT_EQ(e->stats().injected, 200U);
    EXPECT_EQ(e->stats().in_use, 0U);
  }
  EXPECT_EQ(Fake::alive, before);
}

TEST(AccelEngine, InjectWaitsForALateDeviceButTheOthersGoOn) {
  auto slow = std::make_shared<Fake>(2.F);
  auto e = *Engine::make(slow, {.contexts = 2, .deadline = 1ms});
  std::jthread injector;
  std::atomic<bool> injected{false};
  in_reactor([&]() -> Task<void> {
    slow->b.hold = true;
    {
      auto c = e->try_acquire(0);
      EXPECT_FALSE(co_await c->run());
    }
    injector = std::jthread([&] {
      EXPECT_TRUE(e->inject(std::make_shared<Fake>(5.F)));
      injected = true;
    });
    while (e->stats().injected == 0) co_await sleep(1ms);
    // Context 0 is still in the hands of the device; the other one has the new model already.
    EXPECT_FALSE(e->try_acquire(0));
    auto c = e->try_acquire(1);
    std::ranges::fill(c->input<float>(), 1.F);
    EXPECT_TRUE(co_await c->run());
    EXPECT_EQ(c->output<float>()[0], 5.F);
    co_await sleep(5ms);
    EXPECT_FALSE(injected);
    slow->finish();
    while (!injected) co_await sleep(1ms);
    EXPECT_TRUE(e->try_acquire(0));
  });
}

TEST(AccelEngine, CompetitionWithRealQuestions) {
  auto champion = std::make_shared<Fake>(2.F);
  auto e = *Engine::make(champion);
  std::atomic<bool> stop{false};
  std::jthread program([&] {
    float x = 0;
    while (!stop) {
      auto c = e->try_acquire();
      std::ranges::fill(c->input<float>(), x = x > 100 ? 0 : x + 1);
      EXPECT_TRUE(c->run().await_resume());
    }
  });
  const auto same = e->compete(std::make_shared<Fake>(2.F), {.runs = 50});
  ASSERT_TRUE(same);
  EXPECT_EQ(same->runs, 50);
  EXPECT_TRUE(same->same);
  EXPECT_EQ(same->largest_difference, 0);
  auto slow = std::make_shared<Fake>(2.F);
  slow->b.delay_us = 2000;
  const auto slower = e->compete(slow, {.runs = 10});
  EXPECT_TRUE(slower->same);
  EXPECT_FALSE(slower->better());
  const auto other = e->compete(std::make_shared<Fake>(2.1F), {.runs = 50});
  EXPECT_FALSE(other->same);
  EXPECT_FALSE(other->better());
  auto broken = std::make_shared<Fake>(2.F);
  broken->b.fail = true;
  EXPECT_FALSE(e->compete(broken));
  stop = true;
  program.join();
  // Nobody asks any more.
  const auto nothing = e->compete(std::make_shared<Fake>(2.F), {.patience = 5ms});
  EXPECT_EQ(nothing->runs, 0);
  EXPECT_FALSE(nothing->same);
  EXPECT_EQ(e->model(), champion);
}

/// The time is up while the program is just giving its input: that has to be waited for, because it writes to our memory.
TEST(AccelEngine, ACompetitionEndsWhileItGetsItsQuestion) {
  constexpr std::size_t kLarge = 8U << 20U;
  auto model = std::make_shared<Fake>(2.F, 1000, kLarge);
  auto e = *Engine::make(model, {.contexts = 1});
  model->b.lazy = true; // so the program does nothing else than to give its input, which takes milliseconds
  std::atomic<bool> stop{false};
  std::jthread program([&] {
    while (!stop) {
      auto c = e->try_acquire();
      EXPECT_TRUE(c->run().await_resume());
    }
  });
  for (int i = 0; i < 10; ++i) {
    const auto v = e->compete(std::make_shared<Fake>(2.F, 1000, kLarge), {.runs = 1, .patience = 200us * i});
    EXPECT_TRUE(v);
  }
  stop = true;
}

TEST(AccelEngine, TheFirstAnswerWins) {
  auto fast = std::make_shared<Fake>(2.F);
  auto slow = std::make_shared<Fake>(3.F);
  auto a = *Engine::make(slow);
  auto b = *Engine::make(fast);
  in_reactor([&]() -> Task<void> {
    const auto ask = [&](std::chrono::nanoseconds stagger) -> Task<Result<std::size_t>> {
      std::array<accel::Context, 2> both{std::move(*a->try_acquire()), std::move(*b->try_acquire())};
      co_return co_await accel::race(both, stagger);
    };
    slow->b.delay_us = 400'000; // a busy machine may let either of them wait for long
    fast->b.delay_us = 500;
    EXPECT_EQ(*co_await ask(0ns), 1U);
    // The second one is not even asked if the first one is quick.
    slow->b.delay_us = 500;
    const int asked = fast->b.started;
    EXPECT_EQ(*co_await ask(10s), 0U);
    EXPECT_EQ(fast->b.started, asked);
    // But it is if the first one is not.
    slow->b.delay_us = 400'000;
    EXPECT_EQ(*co_await ask(1ms), 1U);
    // An error is no answer.
    slow->b.delay_us = 100;
    slow->b.fail = true;
    EXPECT_EQ(*co_await ask(0ns), 1U);
    fast->b.fail = true;
    EXPECT_EQ((co_await ask(0ns)).error(), std::errc::io_error);
    slow->b.fail = false;
    slow->b.delay_us = 0; // at once
    EXPECT_EQ(*co_await ask(0ns), 0U);
    EXPECT_FALSE(co_await accel::race({}));
  });
}

TEST(AccelEngine, RacesThatAreGivenUp) {
  auto model = std::make_shared<Fake>(2.F);
  auto e = *Engine::make(model, {.contexts = 8, .deadline = 300us});
  in_reactor([&]() -> Task<void> {
    std::mt19937 random(1);
    for (int i = 0; i < 300; ++i) {
      model->b.delay_us = static_cast<int>(random() % 600);
      auto x = e->try_acquire();
      auto y = e->try_acquire();
      if (!x || !y) {
        co_await sleep(1ms);
        continue;
      }
      std::array<accel::Context, 2> both{std::move(*x), std::move(*y)};
      (void)co_await accel::race(both, std::chrono::microseconds(random() % 200));
    }
  });
  const auto s = e->stats();
  EXPECT_GT(s.runs, 0U);
  EXPECT_GT(s.late, 0U);
}

TEST(AccelEngine, OnEveryRealDevice) {
  accel::Network n{.inputs = 64, .layers = {{.outputs = 8, .weights = std::vector<float>(512, 0.25F)}}};
  accel::Network twice = n;
  for (float &w : twice.layers[0].weights) w *= 2;
  for (const auto &d : accel::devices()) {
    auto e = *Engine::make(*d->load(n), {.contexts = 2});
    in_reactor([&]() -> Task<void> {
      for (const float wanted : {16.F, 32.F}) {
        for (int i = 0; i < 20; ++i) {
          auto c = e->try_acquire();
          std::ranges::fill(c->input<float>(), 1.F);
          EXPECT_TRUE(co_await c->run());
          for (const float y : c->output<float>()) EXPECT_NEAR(y, wanted, 0.05F) << d->name();
        }
        std::jthread([&] { EXPECT_TRUE(e->inject(*d->load(twice))); }).join();
      }
    });
  }
}
