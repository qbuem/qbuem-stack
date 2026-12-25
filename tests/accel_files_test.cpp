// Models from files: what each system reads by itself, and loaders of the program.
// With QBUEM_TEST_MODELS=DIRECTORY also those real models that are there.

#include "protobuf.hpp"

#include <qbuem/accel/accel.hpp>
#include <qbuem/accel/engine.hpp>
#include <qbuem/accel/results.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <numeric>
#include <unistd.h>

using namespace qbuem;
namespace fs = std::filesystem;

namespace {

/// A directory of the test, gone after it.
struct Place {
  fs::path path = fs::temp_directory_path() / ("qbuem_files_" + std::to_string(::getpid()) + "_" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
  Place() { fs::create_directories(path); }
  ~Place() { fs::remove_all(path); }
  Place(const Place &) = delete;
  Place &operator=(const Place &) = delete;
  std::string write(const std::string &name, std::string_view content) const {
    std::ofstream(path / name, std::ios::binary) << content;
    return (path / name).string();
  }
  [[nodiscard]] std::size_t count(const std::string &sub) const {
    std::error_code e;
    return static_cast<std::size_t>(std::distance(fs::directory_iterator(path / sub, e), fs::directory_iterator{}));
  }
};

class FakeModel final : public accel::Model {
public:
  explicit FakeModel(std::string where) : where_(std::move(where)) {}
  [[nodiscard]] std::string placement() const override { return where_; }

private:
  Result<std::unique_ptr<accel::Work>> make_work(std::span<const std::span<std::byte>> /*in*/, std::span<const std::span<std::byte>> /*out*/) override {
    return std::unexpected(std::make_error_code(std::errc::not_supported));
  }
  std::string where_;
};

} // namespace

TEST(AccelFiles, ALoaderOfYourOwn) {
  accel::add_loader(".mine", [](accel::Kind kind, const std::string &path, const accel::FileOptions &o) -> Result<std::shared_ptr<accel::Model>> {
    if (path.starts_with("bad")) {
      if (o.why != nullptr) *o.why = "bad";
      return std::unexpected(std::make_error_code(std::errc::invalid_argument));
    }
    return std::make_shared<FakeModel>(std::string(accel::name_of(kind)) + " " + path);
  });
  const auto cpu = accel::find(accel::Kind::Cpu);
  const auto m = cpu->load_file("a.mine");
  ASSERT_TRUE(m);
  EXPECT_EQ((*m)->placement(), "CPU a.mine");
  std::string why;
  EXPECT_FALSE(cpu->load_file("bad.mine", {.why = &why}));
  EXPECT_EQ(why, "bad");
}

TEST(AccelFiles, SizesOfTypes) {
  using accel::Tensor;
  using accel::Type;
  EXPECT_EQ((Tensor{.shape = {2, 3}, .type = Type::Uint8}).bytes(), 6U);
  EXPECT_EQ((Tensor{.shape = {2, 3}, .type = Type::Float16}).bytes(), 12U);
  EXPECT_EQ((Tensor{.shape = {2, 3}, .type = Type::Int32}).bytes(), 24U);
  EXPECT_EQ((Tensor{.shape = {2, 3}, .type = Type::Int64}).bytes(), 48U);
}

#ifdef __APPLE__

namespace {

using accel::detail::Message;

/// Pictures of 2 x 2 pixels with three classes: how much blue there is, how much green, how much red.
std::string classifier() {
  const auto feature = [](std::string_view name, const Message &type) { return Message().bytes(1, name).message(3, type); };
  Message about;
  about.message(1, feature("picture", Message().message(4, Message().number(1, 2).number(2, 2).number(3, 30))));
  about.message(10, feature("likely", Message().message(6, Message().message(2, Message()))));
  about.message(10, feature("name", Message().message(3, Message())));
  about.bytes(11, "name").bytes(12, "likely");
  std::vector<float> weights(static_cast<std::size_t>(3 * 12));
  for (std::size_t c = 0; c < 3; ++c)
    for (std::size_t i = 0; i < 4; ++i) weights[c * 12 + c * 4 + i] = 1 / 255.F;
  Message network;
  network.message(1, Message().bytes(1, "flat").bytes(2, "picture").bytes(3, "flat").message(301, Message()));
  network.message(1, Message().bytes(1, "sum").bytes(2, "flat").bytes(3, "sum").message(140, Message().number(1, 12).number(2, 3).message(20, Message().floats(1, weights))));
  network.message(1, Message().bytes(1, "likely").bytes(2, "sum").bytes(3, "likely").message(175, Message()));
  network.message(100, Message().bytes(1, "blue").bytes(1, "green").bytes(1, "red")).bytes(200, "likely");
  return Message().number(1, 1).message(2, about).message(403, network).data_;
}

/// An input that may be left out, and one of doubles. Adds up.
std::string doubles() {
  const auto array = [](uint64_t type) { return Message().message(5, Message().number(1, 4).number(2, type)); };
  constexpr uint64_t kDouble = 65600;
  Message about;
  about.message(1, Message().bytes(1, "in").message(3, array(kDouble)));
  about.message(10, Message().bytes(1, "out").message(3, Message().message(5, Message().number(1, 1).number(2, kDouble))));
  const auto network = Message().message(1, Message().bytes(1, "out").bytes(2, "in").bytes(3, "out").message(140, Message().number(1, 4).number(2, 1).message(20, Message().floats(1, {1, 1, 1, 1}))));
  return Message().number(1, 1).message(2, about).message(500, network).data_;
}

} // namespace

TEST(AccelFiles, APictureAndTheNamesOfClasses) {
  const Place place;
  const auto file = place.write("colours.mlmodel", classifier());
  for (const auto &device : accel::devices()) {
    std::string why;
    const auto model = device->load_file(file, {.why = &why});
    ASSERT_TRUE(model) << device->name() << ": " << why;
    EXPECT_EQ((*model)->labels(), (std::vector<std::string>{"blue", "green", "red"}));
    ASSERT_EQ((*model)->inputs().size(), 1U);
    const auto &in = (*model)->inputs()[0];
    EXPECT_TRUE(in.picture);
    EXPECT_EQ(in.type, accel::Type::Uint8);
    EXPECT_EQ(in.shape, (std::vector<std::size_t>{2, 2, 4}));
    ASSERT_EQ((*model)->outputs().size(), 1U); // the name is left out
    EXPECT_EQ((*model)->outputs()[0].shape, (std::vector<std::size_t>{3}));

    auto engine = accel::Engine::make(*model, {.contexts = 2});
    ASSERT_TRUE(engine);
    for (std::size_t colour = 0; colour < 3; ++colour) {
      auto c = (*engine)->try_acquire();
      ASSERT_TRUE(c);
      const auto pixels = c->input<uint8_t>();
      ASSERT_GE(pixels.size(), 16U);
      std::ranges::fill(pixels, uint8_t{0});
      for (std::size_t i = 0; i < 4; ++i) pixels[4 * i + colour] = 255;
      ASSERT_TRUE(c->run_blocking());
      const auto best = accel::best(c->output<float>().first(3));
      EXPECT_EQ(best[0].label, colour);
      EXPECT_NEAR(best[0].score, std::exp(4.F) / (std::exp(4.F) + 2), 0.01);
    }
  }
}

TEST(AccelFiles, DoublesAreFloatsHere) {
  const Place place;
  const auto file = place.write("doubles.mlmodel", doubles());
  for (const auto &device : accel::devices()) {
    const auto model = device->load_file(file);
    ASSERT_TRUE(model) << device->name();
    EXPECT_EQ((*model)->inputs()[0].type, accel::Type::Float32);
    ASSERT_EQ((*model)->outputs()[0].bytes(), 4U);
    accel::Pages in(16);
    accel::Pages out(4);
    std::iota(in.as<float>().begin(), in.as<float>().begin() + 4, 1.5F);
    auto job = (*model)->bind(in.bytes().first(16), out.bytes().first(4));
    ASSERT_TRUE(job && job->run_blocking());
    EXPECT_NEAR(out.as<float>()[0], 12, 0.01);
  }
}

TEST(AccelFiles, TheCacheIsUsed) {
  const Place place;
  const auto file = place.write("colours.mlmodel", classifier());
  const accel::FileOptions options{.cache = (place.path / "cache").string()};
  const auto cpu = accel::find(accel::Kind::Cpu);
  ASSERT_TRUE(cpu->load_file(file, options));
  ASSERT_EQ(place.count("cache"), 1U);
  const auto compiled = fs::directory_iterator(place.path / "cache")->path();
  const auto time = fs::last_write_time(compiled);
  ASSERT_TRUE(cpu->load_file(file, options));
  EXPECT_EQ(fs::last_write_time(compiled), time);
  // What is damaged is made again.
  for (const auto &f : fs::recursive_directory_iterator(compiled))
    if (f.is_regular_file()) std::ofstream(f.path(), std::ios::trunc) << "?";
  ASSERT_TRUE(cpu->load_file(file, options));
  ASSERT_TRUE(cpu->load_file(file, options));
  EXPECT_EQ(place.count("cache"), 1U);
  // Another content of the file is another model.
  place.write("colours.mlmodel", doubles());
  const auto other = cpu->load_file(file, options);
  ASSERT_TRUE(other);
  EXPECT_TRUE((*other)->labels().empty());
  EXPECT_EQ(place.count("cache"), 2U);
  // A cache that cannot be written is no reason to fail.
  EXPECT_TRUE(cpu->load_file(file, {.cache = "/dev/null/no"}));
}

TEST(AccelFiles, ItSaysWhatIsWrong) {
  const Place place;
  const auto cpu = accel::find(accel::Kind::Cpu);
  std::string why;
  auto r = cpu->load_file((place.path / "none.mlmodel").string(), {.why = &why});
  ASSERT_FALSE(r);
  EXPECT_EQ(r.error(), std::errc::no_such_file_or_directory);
  EXPECT_FALSE(why.empty());
  why.clear();
  EXPECT_FALSE(cpu->load_file(place.write("broken.mlmodel", "this is no model"), {.why = &why}));
  EXPECT_FALSE(why.empty());
  why.clear();
  r = cpu->load_file(place.write("colours.mlmodel", classifier()), {.shapes = {{"picture", {7, 7, 3}}}, .why = &why});
  ASSERT_FALSE(r);
  EXPECT_NE(why.find("picture"), std::string::npos) << why;
}

// The networks that Apple offers, with a real picture they know. See docs/guide/09-accelerators.md for where they are.
TEST(AccelFiles, RealModels) {
  const char *directory = std::getenv("QBUEM_TEST_MODELS"); // NOLINT(concurrency-mt-unsafe)
  if (directory == nullptr) GTEST_SKIP() << "QBUEM_TEST_MODELS is not set";
  int tried = 0;
  for (const auto &f : fs::directory_iterator(directory)) {
    const auto ending = f.path().extension();
    if (ending != ".mlmodel" && ending != ".mlpackage") continue;
    ++tried;
    for (const auto &device : accel::devices()) {
      std::string why;
      const auto model = device->load_file(f.path().string(), {.why = &why});
      ASSERT_TRUE(model) << f.path() << " " << device->name() << ": " << why;
      auto engine = accel::Engine::make(*model, {.contexts = 3});
      ASSERT_TRUE(engine);
      for (int i = 0; i < 20; ++i) {
        auto c = (*engine)->try_acquire();
        ASSERT_TRUE(c && c->run_blocking());
      }
    }
  }
  EXPECT_GT(tried, 0);
}

#endif
