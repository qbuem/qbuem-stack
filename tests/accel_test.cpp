// Every device that is here has to give what a simple computation gives, and a job has to survive whatever its user does.

#include "test.hpp"

#include <qbuem/accel/accel.hpp>
#include <qbuem/core/awaiters.hpp>
#include <qbuem/core/dispatcher.hpp>

#include <atomic>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <random>
#include <thread>

using namespace qbuem;
using namespace std::chrono_literals;

namespace {

accel::Network random_network(std::mt19937 &random, std::vector<size_t> sizes, bool bias, bool relu) {
  accel::Network n{.inputs = sizes[0]};
  for (size_t i = 1; i < sizes.size(); ++i) {
    std::normal_distribution<float> value(0, 1.F / std::sqrt(static_cast<float>(sizes[i - 1])));
    accel::Layer l{.outputs = sizes[i], .relu = relu && i + 1 < sizes.size()};
    for (size_t k = 0; k < sizes[i] * sizes[i - 1]; ++k) l.weights.push_back(value(random));
    for (size_t k = 0; bias && k < sizes[i]; ++k) l.bias.push_back(value(random));
    n.layers.push_back(std::move(l));
  }
  return n;
}

std::vector<float> simple(const accel::Network &n, std::vector<float> x) {
  for (const auto &l : n.layers) {
    std::vector<float> y(l.outputs);
    for (size_t o = 0; o < l.outputs; ++o) {
      double sum = l.bias.empty() ? 0 : l.bias[o];
      for (size_t i = 0; i < x.size(); ++i) sum += static_cast<double>(l.weights[o * x.size() + i]) * x[i];
      y[o] = static_cast<float>(l.relu ? std::max(sum, 0.0) : sum);
    }
    x = std::move(y);
  }
  return x;
}

std::span<std::byte> bytes(std::span<float> f) { return std::as_writable_bytes(f); }

/// The neural engine computes with 16 bits.
float tolerance(const accel::Device &d) { return d.kind() == accel::Kind::Npu ? 0.02F : 0.001F; }

void expect_near(std::span<const float> a, std::span<const float> b, float by) {
  ASSERT_EQ(a.size(), b.size());
  for (size_t i = 0; i < a.size(); ++i) ASSERT_NEAR(a[i], b[i], by) << i;
}

/// A device whose work ends when the test says so.
struct Manual {
  std::mutex mutex;
  std::vector<accel::Done> waiting;
  std::atomic<int> started{0};
  std::atomic<int> alive{0};
  bool at_once = false;

  class ManualWork final : public accel::Work {
  public:
    explicit ManualWork(Manual &m) : m_(m) { ++m_.alive; }
    ~ManualWork() override { --m_.alive; }
    void start(accel::Done done) noexcept override {
      if (m_.at_once) {
        done();
      } else {
        const std::scoped_lock lock(m_.mutex);
        m_.waiting.push_back(std::move(done));
      }
      ++m_.started;
    }

  private:
    Manual &m_;
  };
  accel::Job job() { return {nullptr, std::make_unique<ManualWork>(*this)}; }
  void finish(std::error_code e = {}) {
    std::vector<accel::Done> all;
    {
      const std::scoped_lock lock(mutex);
      all.swap(waiting);
    }
    for (const auto &d : all) d(e);
  }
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

TEST(Accel, ThereIsAlwaysACpu) {
  const auto all = accel::devices();
  ASSERT_FALSE(all.empty());
  EXPECT_EQ(all.back()->kind(), accel::Kind::Cpu);
  for (const auto &d : all) std::printf("%s: %s\n", std::string(accel::name_of(d->kind())).c_str(), std::string(d->name()).c_str());
}

TEST(Accel, EveryDeviceComputesTheSame) {
  std::mt19937 random(1);
  const std::vector<std::vector<size_t>> shapes{{1, 1}, {7, 3}, {33, 17, 5}, {1024, 64, 3}, {100, 150, 50, 10}};
  for (const auto &d : accel::devices()) {
    for (const auto &shape : shapes) {
      for (const bool full : {false, true}) {
        SCOPED_TRACE(std::string(d->name()) + " " + std::to_string(shape[0]) + (full ? " bias, relu" : ""));
        const auto n = random_network(random, shape, full, full);
        const auto model = d->load(n);
        ASSERT_TRUE(model) << model.error().message();
        // At a page, and in the middle of one, where a GPU has to copy.
        const accel::Pages in(n.inputs * 4 + 64);
        const accel::Pages out(n.outputs() * 4 + 64);
        for (const size_t offset : {0U, 5U}) {
          const auto x = in.as<float>().subspan(offset, n.inputs);
          const auto y = out.as<float>().subspan(offset, n.outputs());
          auto job = (*model)->bind(bytes(x), bytes(y));
          ASSERT_TRUE(job) << job.error().message();
          for (int round = 0; round < 3; ++round) {
            for (float &v : x) v = std::uniform_real_distribution<float>(-1, 1)(random);
            const auto r = job->run_blocking();
            ASSERT_TRUE(r) << r.error().message();
            expect_near(y, simple(n, {x.begin(), x.end()}), tolerance(*d));
          }
        }
      }
    }
    const auto model = d->load(random_network(random, {300, 200, 10}, true, true));
    ASSERT_TRUE(model);
    std::printf("%s: %s\n", std::string(d->name()).c_str(), (*model)->placement().c_str());
  }
}

TEST(Accel, ManyJobsAtTheSameTime) {
  constexpr size_t kJobs = 8;
  constexpr int kRounds = 30;
  std::mt19937 random(2);
  const auto n = random_network(random, {256, 128, 8}, true, true);
  for (const auto &d : accel::devices()) {
    const auto model = d->load(n);
    ASSERT_TRUE(model);
    std::atomic<int> right{0};
    Dispatcher disp(2);
    std::atomic<size_t> left{kJobs};
    for (size_t j = 0; j < kJobs; ++j) {
      disp.spawn([](accel::Model &m, const accel::Network &net, float eps, unsigned seed, std::atomic<int> &ok, std::atomic<size_t> &l, Dispatcher &dd) -> Task<void> {
        std::mt19937 rnd(seed);
        const accel::Pages in(net.inputs * 4);
        const accel::Pages out(net.outputs() * 4);
        const auto x = in.as<float>().first(net.inputs);
        const auto y = out.as<float>().first(net.outputs());
        auto job = m.bind(bytes(x), bytes(y));
        for (int i = 0; job && i < kRounds; ++i) {
          for (float &v : x) v = std::uniform_real_distribution<float>(-1, 1)(rnd);
          const auto *const before = Reactor::current();
          if (!co_await job->run()) break;
          if (Reactor::current() != before) break;
          const auto wanted = simple(net, {x.begin(), x.end()});
          bool same = true;
          for (size_t k = 0; k < y.size(); ++k) same = same && std::abs(y[k] - wanted[k]) < eps;
          ok += same ? 1 : 0;
        }
        if (--l == 0) dd.stop();
      }(**model, n, tolerance(*d), static_cast<unsigned>(j), right, left, disp));
    }
    disp.run();
    EXPECT_EQ(right, kJobs * kRounds) << d->name();
  }
}

TEST(Accel, WhatCannotBeRight) {
  std::mt19937 random(3);
  const auto good = random_network(random, {8, 4}, true, false);
  EXPECT_TRUE(good.valid());
  auto weights = good;
  weights.layers[0].weights.pop_back();
  auto bias = good;
  bias.layers[0].bias.pop_back();
  auto none = good;
  none.layers[0].outputs = 0;
  std::array<float, 8> x{};
  std::array<float, 4> y{};
  for (const auto &d : accel::devices()) {
    for (const auto &bad : {weights, bias, none, accel::Network{.inputs = 8}, accel::Network{}}) EXPECT_FALSE(d->load(bad)) << d->name();
    const auto model = d->load(good);
    ASSERT_TRUE(model);
    EXPECT_TRUE((*model)->bind(bytes(x), bytes(y)));
    EXPECT_FALSE((*model)->bind(bytes(y), bytes(x)));
    EXPECT_FALSE((*model)->bind(bytes(x).first(31), bytes(y)));
    EXPECT_FALSE((*model)->bind(std::span<const std::span<std::byte>>{}, {}));
    EXPECT_FALSE(d->load_file("/does/not/exist.mlmodel"));
  }
}

TEST(Accel, AFileThatIsNoModel) {
  const auto path = std::filesystem::temp_directory_path() / ("qbuem-accel-" + std::to_string(::getpid()) + ".mlmodel");
  std::ofstream(path) << "this is no model";
  for (const auto &d : accel::devices()) EXPECT_FALSE(d->load_file(path.string())) << d->name();
  std::filesystem::remove(path);
}

TEST(Accel, AJobOutlivesTheModelsOwner) {
  std::mt19937 random(4);
  const auto n = random_network(random, {8, 4}, true, false);
  std::vector<float> x(8, 0.5F);
  std::vector<float> y(4);
  for (const auto &d : accel::devices()) {
    auto model = *d->load(n);
    auto job = model->bind(bytes(x), bytes(y));
    model.reset();
    ASSERT_TRUE(job->run_blocking());
    expect_near(y, simple(n, x), tolerance(*d));
  }
}

TEST(AccelJob, OneRunAtATime) {
  Manual m;
  in_reactor([&]() -> Task<void> {
    auto job = m.job();
    auto first = job.run();
    EXPECT_TRUE(job.busy());
    EXPECT_EQ((co_await job.run()).error(), std::errc::device_or_resource_busy);
    EXPECT_EQ(job.run_blocking().error(), std::errc::device_or_resource_busy);
    m.finish();
    EXPECT_TRUE(job.busy()); // nobody has asked for the result
    EXPECT_TRUE(co_await first);
    EXPECT_FALSE(job.busy());
    std::jthread later([&] {
      while (m.started < 2) std::this_thread::sleep_for(1ms); // or there is nothing to finish
      std::this_thread::sleep_for(5ms);
      m.finish(std::make_error_code(std::errc::io_error));
    });
    EXPECT_EQ((co_await job.run()).error(), std::errc::io_error);
    m.at_once = true;
    for (int i = 0; i < 3; ++i) {
      auto step = job.run();
      EXPECT_TRUE(step.await_ready());
      EXPECT_TRUE(co_await step);
    }
    EXPECT_EQ(m.started, 5);
  });
  EXPECT_EQ(m.alive, 0);
}

TEST(AccelJob, NobodyWantsTheResult) {
  Manual m;
  auto job = m.job();
  { auto dropped = job.run(); }
  EXPECT_TRUE(job.busy()); // the device is not ready
  m.finish();
  EXPECT_FALSE(job.busy());
}

TEST(AccelJob, TheCoroutineIsDestroyedWhileItWaits) {
  Manual m;
  in_reactor([&]() -> Task<void> {
    auto job = m.job();
    bool went_on = false;
    {
      const auto waits = [](accel::Job &j, bool &on) -> Task<void> {
        (void)co_await j.run();
        on = true;
      }(job, went_on);
      waits.start();
    }
    EXPECT_TRUE(job.busy());
    m.finish();
    for (int i = 0; i < 100 && job.busy(); ++i) co_await sleep(1ms);
    EXPECT_FALSE(job.busy());
    EXPECT_FALSE(went_on);
    m.at_once = true;
    EXPECT_TRUE(co_await job.run());
  });
}

TEST(AccelJob, TheReactorIsGoneWhenItIsDone) {
  Manual m;
  auto job = m.job();
  bool went_on = false;
  {
    const auto waits = [](accel::Job &j, bool &on) -> Task<void> {
      (void)co_await j.run();
      on = true;
    }(job, went_on);
    in_reactor([&]() -> Task<void> {
      waits.start();
      co_return;
    });
    m.finish();
    EXPECT_FALSE(went_on);
    EXPECT_TRUE(job.busy()); // there is still somebody who waits, in vain
  }
  EXPECT_FALSE(job.busy());
}

TEST(AccelJob, WaitsForTheDeviceBeforeItGoes) {
  Manual m;
  std::atomic<bool> finished{false};
  std::jthread later;
  {
    auto job = m.job();
    { auto dropped = job.run(); }
    later = std::jthread([&] {
      std::this_thread::sleep_for(20ms);
      EXPECT_EQ(m.alive, 1);
      finished = true;
      m.finish();
    });
  }
  EXPECT_TRUE(finished);
  EXPECT_EQ(m.alive, 0);
}

/// Nobody wants the result any more, and the reactor will not run again: the device is done all the same.
TEST(AccelJob, IsFreeAlthoughTheReactorHasStopped) {
  Manual m;
  auto job = m.job();
  Dispatcher d(1);
  d.spawn([](accel::Job &j, Dispatcher &loop) -> Task<void> {
    {
      const auto waits = [](accel::Job &one) -> Task<void> { (void)co_await one.run(); }(j);
      waits.start();
    }
    loop.stop();
    co_return;
  }(job, d));
  d.run();
  EXPECT_TRUE(job.busy());
  m.finish();
  EXPECT_FALSE(job.busy());
}

/// The news of the first run is still on its way when the second begins, and must not disturb it.
TEST(AccelJob, LateNewsOfTheRunBefore) {
  Manual m;
  in_reactor([&]() -> Task<void> {
    auto job = m.job();
    int went_on = 0;
    const auto waits = [](accel::Job &one, int &on) -> Task<void> {
      (void)co_await one.run();
      ++on;
    };
    {
      const auto first = waits(job, went_on);
      first.start();
      m.finish(); // it is told in the next round of the reactor
      EXPECT_TRUE(job.busy());
    }
    EXPECT_FALSE(job.busy()) << "nobody waits any more";
    const auto second = waits(job, went_on);
    second.start();
    co_await sleep(2ms);
    EXPECT_EQ(went_on, 0) << "the second run is not over";
    EXPECT_TRUE(job.busy());
    m.finish();
    co_await sleep(2ms);
    EXPECT_EQ(went_on, 1);
    EXPECT_FALSE(job.busy());
  });
}

TEST(AccelJob, DoneRacesWithTheOneWhoWaits) {
  Manual m;
  std::atomic<bool> stop{false};
  std::jthread device([&] {
    while (!stop) m.finish();
  });
  in_reactor([&]() -> Task<void> {
    auto job = m.job();
    for (int i = 0; i < 20000; ++i) {
      if (i % 7 == 0) {
        { auto dropped = job.run(); }
        while (job.busy()) std::this_thread::yield();
      } else if (!co_await job.run()) {
        ADD_FAILURE();
        break;
      }
    }
  });
  stop = true;
}

TEST(AccelJob, WithoutAReactor) {
  Manual m;
  auto job = m.job();
  std::atomic<bool> went_on{false};
  const auto task = [](accel::Job &j, std::atomic<bool> &on) -> Task<void> { on = (co_await j.run()).has_value(); }(job, went_on);
  task.start();
  EXPECT_FALSE(went_on);
  m.finish();
  EXPECT_TRUE(went_on);
}

TEST(Accel, ADeviceOfYourOwn) {
  class Fake final : public accel::Device {
  public:
    [[nodiscard]] accel::Kind kind() const noexcept override { return accel::Kind::Npu; }
    [[nodiscard]] std::string_view name() const noexcept override { return "fake"; }
    Result<std::shared_ptr<accel::Model>> load(const accel::Network & /*n*/) override {
      return std::unexpected(std::make_error_code(std::errc::not_supported));
    }
  };
  static bool on = false; // there is no way to take it away
  static std::once_flag once;
  std::call_once(once, [] { accel::add_backend([] { return on ? std::vector<std::shared_ptr<accel::Device>>{std::make_shared<Fake>()} : std::vector<std::shared_ptr<accel::Device>>{}; }); });
  on = true;
  EXPECT_EQ(accel::find(accel::Kind::Npu)->name(), "fake");
  std::mt19937 random(5);
  const auto n = random_network(random, {64, 8}, false, false);
  const auto all = accel::devices();
  const auto measured = accel::measure(n, all, 1ms, 5);
  on = false;
  EXPECT_EQ(measured.size(), all.size() - 1); // the fake one cannot do it
  for (const auto &x : measured) std::printf("%s: %.1f us\n", std::string(x.device->name()).c_str(), static_cast<double>(x.typical.count()) / 1000);
  EXPECT_TRUE(std::ranges::is_sorted(measured, {}, &accel::Measured::typical));
}

TEST(AccelJob, OneTakesThePlaceOfTheOther) {
  Manual m;
  auto a = m.job();
  auto b = m.job();
  (void)a.run();
  std::jthread device([&] {
    std::this_thread::sleep_for(10ms);
    m.finish();
  });
  a = std::move(b); // waits for the device, as when it is destroyed
  EXPECT_TRUE(m.waiting.empty());
  EXPECT_EQ(m.alive, 1);
  auto &same = a;
  a = std::move(same);
  EXPECT_EQ(m.alive, 1);
  m.at_once = true;
  EXPECT_TRUE(a.run_blocking());
}

/// More at once than there is room for on the device: they are refused at once, and nobody waits.
TEST(Accel, MoreThanADeviceTakes) {
  std::mt19937 random(5);
  const auto n = random_network(random, {4, 4}, false, false);
  for (const auto &d : accel::devices()) {
    if (d->kind() != accel::Kind::Gpu) continue;
    const auto model = *d->load(n);
    std::array<float, 4> in{};
    std::vector<std::array<float, 4>> out(1100);
    std::vector<accel::Job> jobs;
    for (auto &o : out) {
      const std::array<std::span<std::byte>, 1> i{bytes(in)};
      const std::array<std::span<std::byte>, 1> to{bytes(o)};
      jobs.push_back(*model->bind(i, to));
    }
    int refused = 0;
    in_reactor([&]() -> Task<void> {
      std::vector<Step<Result<void>>> steps;
      steps.reserve(jobs.size());
      for (auto &job : jobs) steps.push_back(job.run()); // all of them have begun
      for (auto &step : steps) {
        const auto r = co_await step;
        if (!r) EXPECT_EQ(r.error(), std::errc::resource_unavailable_try_again);
        refused += r ? 0 : 1;
      }
    });
    std::printf("%d refused\n", refused);
  }
}
