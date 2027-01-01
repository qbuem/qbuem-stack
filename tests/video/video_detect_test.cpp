// A network that is no network: it writes what the test wants, so that the right answer is known.

#include "test.hpp"

#include <qbuem/core/awaiters.hpp>
#include <qbuem/core/cancel.hpp>
#include <qbuem/core/dispatcher.hpp>
#include <qbuem/video/detect.hpp>
#include <qbuem/video/testing.hpp>

#include <algorithm>
#include <atomic>
#include <functional>
#include <mutex>
#include <thread>

using namespace qbuem;
using namespace std::chrono_literals;
using accel::Tensor;
using accel::Type;
using video::Answers;
using video::Detector;
using video::Frame;

namespace {

using Spans = std::span<const std::span<std::byte>>;

class Fake final : public accel::Model {
public:
  using Compute = std::function<void(Spans in, Spans out)>;
  Fake(std::vector<Tensor> in, std::vector<Tensor> out, Compute compute, std::vector<std::string> labels = {}, std::chrono::microseconds slow = 0us) : compute_(std::move(compute)), slow_(slow) {
    inputs_ = std::move(in);
    outputs_ = std::move(out);
    labels_ = std::move(labels);
  }
  [[nodiscard]] std::string placement() const override { return "test"; }

private:
  class FakeWork final : public accel::Work {
  public:
    FakeWork(const Fake &m, Spans in, Spans out) : m_(m), in_(in.begin(), in.end()), out_(out.begin(), out.end()) {}
    void start(accel::Done done) noexcept override {
      if (m_.slow_.count() == 0) {
        m_.compute_(in_, out_);
        return done();
      }
      thread_ = std::jthread([this, done] {
        std::this_thread::sleep_for(m_.slow_);
        m_.compute_(in_, out_);
        done();
      });
    }

  private:
    const Fake &m_;
    std::vector<std::span<std::byte>> in_;
    std::vector<std::span<std::byte>> out_;
    std::jthread thread_;
  };
  Result<std::unique_ptr<accel::Work>> make_work(Spans in, Spans out) override { return std::make_unique<FakeWork>(*this, in, out); }
  Compute compute_;
  std::chrono::microseconds slow_;
};

Tensor tensor(std::string name, std::vector<std::size_t> shape, Type type = Type::Float32) { return {.name = std::move(name), .shape = std::move(shape), .type = type}; }
float *floats(std::span<std::byte> s) { return reinterpret_cast<float *>(s.data()); }

Result<Detector> detector_of(std::shared_ptr<Fake> model, OffloadPool &threads, video::DetectorOptions options = {}, accel::EngineOptions engine = {.contexts = 2}) {
  auto e = accel::Engine::make(std::move(model), std::move(engine));
  if (!e) return std::unexpected(e.error());
  return Detector::make(*e, threads, std::move(options));
}
Frame white(uint32_t w, uint32_t h) {
  Frame f = video::picture({.width = w, .height = h, .pixels = video::Pixels::Rgb}, 0);
  for (uint32_t y = 0; y < h; ++y) std::fill_n(f.edit().row(y), 3 * w, uint8_t{255});
  return f;
}

/// 64 x 64: the cells of 8, 16 and 32 pixels are 64 + 16 + 4.
constexpr std::size_t kCells = 84;

} // namespace

TEST(VideoDetect, GuessesWhatTheOutputsAre) {
  OffloadPool threads(1);
  const auto guess = [&](std::vector<Tensor> out, Answers wanted = Answers::Guess) {
    const auto d = detector_of(std::make_shared<Fake>(std::vector{tensor("in", {1, 3, 64, 64})}, std::move(out), [](Spans, Spans) {}), threads, {.answers = wanted});
    return d ? d->answers() : Answers::Guess;
  };
  EXPECT_EQ(guess({tensor("o", {1, 3 * kCells, 7})}), Answers::Rows);
  EXPECT_EQ(guess({tensor("o", {1, kCells, 7})}), Answers::Grid);
  EXPECT_EQ(guess({tensor("o", {1, kCells, 7})}, Answers::Rows), Answers::Rows);
  EXPECT_EQ(guess({tensor("o", {1, 6, kCells})}), Answers::Columns);
  EXPECT_EQ(guess({tensor("o", {1, 38, kCells}), tensor("masks", {1, 32, 16, 16})}), Answers::Columns);
  EXPECT_EQ(guess({tensor("o", {1, 1000})}), Answers::Classes);
  EXPECT_EQ(guess({tensor("o", {1000})}), Answers::Classes);
  EXPECT_EQ(guess({tensor("confidence", {10, 80}), tensor("coordinates", {10, 4})}), Answers::Pairs);
  EXPECT_EQ(guess({tensor("detection_boxes", {1, 10, 4}), tensor("detection_classes", {1, 10}), tensor("detection_scores", {1, 10})}), Answers::Ssd);
  // What cannot be.
  EXPECT_EQ(guess({tensor("o", {1, 3, 20, 20})}), Answers::Guess);
  EXPECT_EQ(guess({tensor("o", {1, 1000}, Type::Int32)}), Answers::Guess);
  EXPECT_EQ(guess({tensor("o", {1, 1000})}, Answers::Rows), Answers::Guess);
  EXPECT_EQ(guess({tensor("detection_boxes", {1, 9, 4}), tensor("detection_classes", {1, 10}), tensor("detection_scores", {1, 10})}), Answers::Guess);
  const auto input = [&](std::vector<Tensor> in) { return detector_of(std::make_shared<Fake>(std::move(in), std::vector{tensor("o", {10})}, [](Spans, Spans) {}), threads).has_value(); };
  EXPECT_TRUE(input({tensor("in", {1, 64, 64, 3}, Type::Uint8)}));
  EXPECT_TRUE(input({tensor("in", {1, 1, 64, 64})}));
  EXPECT_FALSE(input({tensor("in", {1, 5, 64, 64})}));
  EXPECT_FALSE(input({tensor("in", {64, 64})}));
  EXPECT_FALSE(input({tensor("in", {1, 3, 64, 64}, Type::Int32)}));
  EXPECT_FALSE(input({tensor("in", {1, 3, 64, 64}), tensor("more", {1})}));
  EXPECT_FALSE(Detector::make(nullptr, threads));
}

TEST(VideoDetect, FromThePictureToTheBoxes) {
  OffloadPool threads(1);
  // The picture is 128 x 64, so in the 64 x 64 of the network it has the rows from 16 to 47.
  for (const Type type : {Type::Float32, Type::Float16}) {
    const auto model = std::make_shared<Fake>(
        std::vector{tensor("in", {1, 3, 64, 64}, type)}, std::vector{tensor("o", {1, 6, kCells}, type)},
        [type](Spans in, Spans out) {
          std::vector<float> x(in[0].size() / accel::size_of(type));
          if (type == Type::Float32) std::copy_n(floats(in[0]), x.size(), x.begin());
          else accel::widen({reinterpret_cast<const uint16_t *>(in[0].data()), x.size()}, x);
          std::vector<float> y(6 * kCells);
          const bool good = std::abs(x[0] - 114 / 255.F) < 0.01F && std::abs(x[20 * 64 + 5] - 1) < 0.01F && std::abs(x[60 * 64] - 114 / 255.F) < 0.01F;
          const auto put = [&](std::size_t cell, std::array<float, 6> v) {
            for (std::size_t i = 0; i < 6; ++i) y[i * kCells + cell] = v[i];
          };
          if (good) {
            put(3, {32, 32, 16, 8, 0.1F, 0.9F});
            put(4, {33, 32, 16, 8, 0.1F, 0.8F});  // the same thing once more
            put(70, {8, 20, 16, 8, 0.6F, 0.1F});
            put(71, {8, 4, 4, 4, 0.9F, 0.1F}); // in the gray above the picture
          }
          if (type == Type::Float32) std::ranges::copy(y, floats(out[0]));
          else accel::narrow(y, {reinterpret_cast<uint16_t *>(out[0].data()), y.size()});
        },
        std::vector<std::string>{"cat", "dog"});
    const auto d = detector_of(model, threads);
    ASSERT_TRUE(d);
    const auto things = d->look(white(128, 64));
    ASSERT_TRUE(things);
    ASSERT_EQ(things->size(), 2U);
    EXPECT_EQ((*things)[0].name, "dog");
    EXPECT_NEAR((*things)[0].score, 0.9, 0.001);
    EXPECT_EQ((*things)[0].where, (video::Rect{48, 24, 32, 16}));
    EXPECT_EQ((*things)[1].name, "cat");
    EXPECT_EQ((*things)[1].where, (video::Rect{0, 0, 32, 16}));

    Frame f = white(128, 64);
    f.standby = true;
    EXPECT_TRUE(d->look(f) && d->look(f)->empty()) << "not from the camera";
    const auto runs = [&]() -> Task<void> {
      auto one = (*d)(f);
      const auto none = co_await one;
      EXPECT_TRUE(none && none->empty());
    };
    auto t = runs();
    EXPECT_TRUE(t.start()) << "nobody has been asked";
    f.standby = false;
    EXPECT_TRUE(video::draw_things(f, *things));
    EXPECT_NE(f.plane().row(24)[3 * 60 + 2], 255);
    const Frame second = f; // NOLINT(performance-unnecessary-copy-initialization)
    EXPECT_FALSE(video::draw_things(f, *things));
  }
}

TEST(VideoDetect, ClassesOfAllOfIt) {
  OffloadPool threads(1);
  for (const bool shares : {true, false}) {
    const auto model = std::make_shared<Fake>(std::vector{tensor("in", {1, 32, 32, 3}, Type::Uint8)}, std::vector{tensor("o", {1, 3})}, [shares](Spans in, Spans out) {
      const bool good = in[0][0] == std::byte{255};
      const std::array<float, 3> likely = shares ? std::array{0.1F, 0.2F, 0.7F} : std::array{-3.F, 2.F, 5.F};
      std::ranges::copy(good ? likely : std::array<float, 3>{}, floats(out[0]));
    });
    const auto d = detector_of(model, threads, {.least = 0.5F, .labels = {"a", "b"}, .keep_shape = false});
    ASSERT_TRUE(d);
    const auto things = d->look(white(50, 20));
    ASSERT_TRUE(things && things->size() == 1);
    EXPECT_EQ((*things)[0].label, 2U);
    EXPECT_NEAR((*things)[0].score, shares ? 0.7 : 0.952, 0.001);
    EXPECT_TRUE((*things)[0].name.empty());
    EXPECT_EQ((*things)[0].where, (video::Rect{0, 0, 50, 20}));
  }
}

TEST(VideoDetect, EachBoxWithItsClass) {
  OffloadPool threads(1);
  const auto model = std::make_shared<Fake>(
      std::vector{tensor("in", {1, 32, 32, 3}, Type::Uint8)}, std::vector{tensor("detection_boxes", {1, 3, 4}), tensor("detection_classes", {1, 3}), tensor("detection_scores", {1, 3})},
      [](Spans, Spans out) {
        // All have the same score, and the first is broken.
        std::ranges::copy(std::array<float, 12>{0.5F, 0.5F, 0.1F, 0.1F, 0, 0, 0.5F, 0.5F, 0.5F, 0.5F, 1, 1}, floats(out[0]));
        std::ranges::copy(std::array<float, 3>{1, 2, 3}, floats(out[1]));
        std::ranges::copy(std::array<float, 3>{0.5F, 0.5F, 0.5F}, floats(out[2]));
      });
  const auto things = detector_of(model, threads)->look(white(100, 100));
  ASSERT_TRUE(things && things->size() == 2);
  EXPECT_EQ((*things)[0].label, 2U);
  EXPECT_EQ((*things)[0].where, (video::Rect{0, 0, 50, 50}));
  EXPECT_EQ((*things)[1].label, 3U);
}

TEST(VideoDetect, BoxesAndClassesInTwoOutputs) {
  OffloadPool threads(1);
  const auto model = std::make_shared<Fake>(std::vector{tensor("in", {1, 32, 32, 3}, Type::Uint8)}, std::vector{tensor("confidence", {2, 3}), tensor("coordinates", {2, 4})}, [](Spans, Spans out) {
    std::ranges::copy(std::array<float, 6>{0, 0.9F, 0, 0.1F, 0, 0}, floats(out[0]));
    std::ranges::copy(std::array<float, 8>{0.5F, 0.5F, 0.5F, 0.5F, 0.1F, 0.1F, 0.1F, 0.1F}, floats(out[1])); // middle and size
  });
  const auto things = detector_of(model, threads)->look(white(100, 100));
  ASSERT_TRUE(things && things->size() == 1);
  EXPECT_EQ((*things)[0].label, 1U);
  EXPECT_EQ((*things)[0].where, (video::Rect{25, 25, 50, 50}));
}

TEST(VideoDetect, ManyAtOnceAndSomeGivenUp) {
  OffloadPool threads(3);
  const auto model = std::make_shared<Fake>(
      std::vector{tensor("in", {1, 3, 64, 64})}, std::vector{tensor("o", {1, 2})},
      [](Spans in, Spans out) {
        floats(out[0])[0] = floats(in[0])[0];
        floats(out[0])[1] = 1 - floats(in[0])[0];
      },
      std::vector<std::string>{}, 300us);
  auto d = detector_of(model, threads, {.least = 0, .keep_shape = false}, {.contexts = 4});
  ASSERT_TRUE(d);
  std::atomic<int> good{0};
  std::atomic<int> wrong{0};
  std::atomic<int> busy{0};
  std::atomic<int> left{6};
  Dispatcher dispatcher(2);
  for (int t = 0; t < 6; ++t)
    dispatcher.spawn([](const Detector &det, int number, std::atomic<int> &g, std::atomic<int> &w, std::atomic<int> &b, std::atomic<int> &l, Dispatcher &loop) -> Task<void> {
      const auto value = static_cast<uint8_t>(40 * number);
      Frame f = video::picture({.width = 80, .height = 60, .pixels = video::Pixels::Rgb}, 0);
      for (uint32_t y = 0; y < 60; ++y) std::fill_n(f.edit().row(y), 240, value);
      for (int i = 0; i < 60; ++i) {
        if (i % 7 == 6) { // nobody waits for this one
          auto timeout = co_await with_timeout(det(f), 100us);
          if (timeout) ++g;
          continue;
        }
        const auto r = co_await det(f);
        if (!r) {
          ++(r.error() == std::errc::device_or_resource_busy ? b : w);
          co_await sleep(200us);
          continue;
        }
        const auto it = std::ranges::find(*r, 0U, &video::Thing::label);
        if (it != r->end() && std::abs(it->score - value / 255.F) < 0.01F) ++g;
        else ++w;
      }
      if (--l == 0) loop.stop();
    }(*d, t, good, wrong, busy, left, dispatcher));
  dispatcher.run();
  EXPECT_EQ(wrong, 0);
  EXPECT_GT(good, 50);
  // All come back, also those that nobody waited for.
  const auto end = std::chrono::steady_clock::now() + 5s;
  while (d->engine()->stats().in_use != 0 && std::chrono::steady_clock::now() < end) std::this_thread::sleep_for(1ms);
  EXPECT_EQ(d->engine()->stats().in_use, 0U);
}
