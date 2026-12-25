// Models from files: what each system reads by itself, and loaders of the program.
// With QBUEM_TEST_MODELS=DIRECTORY also those real models that are there.

#include "test.hpp"

#include "protobuf.hpp"

#include <qbuem/accel/accel.hpp>
#include <qbuem/accel/engine.hpp>
#include <qbuem/accel/results.hpp>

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
  fs::path path = fs::temp_directory_path() / ("qbuem_files_" + std::to_string(::getpid()) + "_" + testing::current_test());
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

namespace {

constexpr uint64_t kFloat = 65568;
Message array_type(const std::vector<uint64_t> &shape, uint64_t type = kFloat) {
  Message a;
  for (const uint64_t n : shape) a.number(1, n);
  return Message().message(5, a.number(2, type));
}
/// `colours`: 10 for gray, 30 for BGRA.
Message picture_type(uint64_t w, uint64_t h, uint64_t colours) { return Message().message(4, Message().number(1, w).number(2, h).number(3, colours)); }
Message named(std::string_view name, const Message &type) { return Message().bytes(1, name).message(3, type); }
struct Shape {
  std::string name;
  Message type;
};
/// `exact`: the layers see the shape of the inputs as it is.
std::string model_of(const std::vector<Shape> &in, const std::vector<Shape> &out, const std::vector<Message> &layers, bool exact = false) {
  Message about;
  for (const auto &s : in) about.message(1, named(s.name, s.type));
  for (const auto &s : out) about.message(10, named(s.name, s.type));
  Message network;
  for (const auto &l : layers) network.message(1, l);
  if (exact) network.number(5, 1);
  return Message().number(1, 4).message(2, about).message(500, network).data_;
}
Message layer(std::string_view in, std::string_view out, uint32_t kind, const Message &how) { return Message().bytes(1, out).bytes(2, in).bytes(3, out).message(kind, how); }
/// Gives what it gets, if that is not negative.
Message same(std::string_view in, std::string_view out) { return layer(in, out, 130, Message().message(10, Message())); }
std::shared_ptr<accel::Device> cpu() { return accel::find(accel::Kind::Cpu); }

} // namespace

TEST(AccelFiles, PicturesComeOut) {
  const Place place;
  const std::array<std::pair<uint64_t, uint64_t>, 2> kinds{{{30, 3}, {10, 1}}}; // and how many channels
  for (const auto &[colours, channels] : kinds) {
    std::string why;
    const auto file = place.write("p" + std::to_string(colours) + ".mlmodel", model_of({{"in", array_type({channels, 2, 5})}}, {{"out", picture_type(5, 2, colours)}}, {same("in", "out")}));
    const auto model = cpu()->load_file(file, {.why = &why});
    ASSERT_TRUE(model) << why;
    const auto &t = (*model)->outputs().at(0);
    EXPECT_TRUE(t.picture);
    EXPECT_EQ(t.type, accel::Type::Uint8);
    EXPECT_EQ(t.shape, channels == 3 ? (std::vector<std::size_t>{2, 5, 4}) : (std::vector<std::size_t>{2, 5}));
    accel::Pages in((*model)->inputs()[0].bytes());
    accel::Pages out(t.bytes());
    const std::span<float> x(reinterpret_cast<float *>(in.bytes().data()), channels * 10);
    for (std::size_t i = 0; i < x.size(); ++i) x[i] = static_cast<float>(i * 3);
    const std::array<std::span<std::byte>, 1> from{in.bytes().first((*model)->inputs()[0].bytes())};
    const std::array<std::span<std::byte>, 1> to{out.bytes().first(t.bytes())};
    auto job = (*model)->bind(from, to);
    ASSERT_TRUE(job);
    ASSERT_TRUE(job->run_blocking());
    const auto at = [&](std::size_t i) { return static_cast<int>(to[0][i]); };
    EXPECT_NEAR(at(channels == 3 ? 4 * 7 : 7), 21, 1) << "the first channel of the third pixel in the second row";
    if (channels == 3) EXPECT_NEAR(at(4 * 7 + 2), 81, 1);
  }
}

/// How many answers there are depends on the question: so many places are there as one asks for, and the rest is 0.
TEST(AccelFiles, OutputsWithoutAFixedSize) {
  const Place place;
  const auto file = place.write("where.mlmodel", model_of({{"in", array_type({6})}}, {{"where", array_type({0, 1})}}, {layer("in", "where", 1313, Message())}, true));
  std::string why;
  auto model = cpu()->load_file(file, {.most_rows = 4, .why = &why});
  ASSERT_TRUE(model) << why;
  EXPECT_EQ((*model)->outputs().at(0).shape, (std::vector<std::size_t>{4, 1}));
  EXPECT_TRUE((*model)->outputs()[0].variable);
  std::array<float, 6> in{0, 1, 0, 1, 1, 0};
  std::array<float, 4> out{9, 9, 9, 9};
  const std::array<std::span<std::byte>, 1> from{std::as_writable_bytes(std::span(in))};
  const std::array<std::span<std::byte>, 1> to{std::as_writable_bytes(std::span(out))};
  auto job = (*model)->bind(from, to);
  ASSERT_TRUE(job);
  ASSERT_TRUE(job->run_blocking());
  EXPECT_EQ(out, (std::array<float, 4>{1, 3, 4, 0}));
  in.fill(0);
  ASSERT_TRUE(job->run_blocking());
  EXPECT_EQ(out, (std::array<float, 4>{0, 0, 0, 0})) << "none at all";
  // Said by the program.
  model = cpu()->load_file(file, {.shapes = {{"where", {2, 1}}}, .why = &why});
  ASSERT_TRUE(model) << why;
  EXPECT_EQ((*model)->outputs()[0].shape, (std::vector<std::size_t>{2, 1}));
  EXPECT_FALSE(cpu()->load_file(file, {.shapes = {{"where", {2}}}, .why = &why}));
  EXPECT_NE(why.find("where"), std::string::npos) << why;
  // The columns are how many there are.
  const auto across = place.write("across.mlmodel", model_of({{"in", array_type({2, 3})}}, {{"out", array_type({2, 0})}},
                                                             {layer("in", "where", 1313, Message()), layer("where", "out", 985, Message().number(1, 1).number(1, 0))}, true));
  EXPECT_FALSE(cpu()->load_file(across, {.why = &why}));
  EXPECT_NE(why.find("first size"), std::string::npos) << why;
}

TEST(AccelFiles, ShapesAndKindsThatDoNotGo) {
  const Place place;
  std::string why;
  const auto adds = place.write("doubles.mlmodel", doubles());
  EXPECT_FALSE(cpu()->load_file(adds, {.shapes = {{"in", {7, 7}}}, .why = &why}));
  EXPECT_FALSE(why.empty());
  const auto colours = place.write("colours.mlmodel", classifier());
  EXPECT_FALSE(cpu()->load_file(colours, {.shapes = {{"picture", {3, 3, 4}}}, .why = &why})) << "it can only be 2 x 2";
  // Models that are no networks: 2 x + 1.
  const Message number = Message().message(2, Message());
  const auto sum = [&](std::string_view in, const Message &type) {
    const double two = 2;
    const double one = 1;
    const auto packed = [](const double &d) { return std::string_view(reinterpret_cast<const char *>(&d), sizeof(d)); };
    const auto about = Message().message(1, named(in, type)).message(10, named("y", number)).bytes(11, "y");
    return Message().number(1, 1).message(2, about).message(300, Message().message(1, Message().bytes(1, packed(two))).bytes(2, packed(one)));
  };
  why.clear();
  EXPECT_FALSE(cpu()->load_file(place.write("number.mlmodel", sum("x", number).data_), {.why = &why}));
  EXPECT_NE(why.find("x: neither"), std::string::npos) << why;
  why.clear();
  EXPECT_FALSE(cpu()->load_file(place.write("array.mlmodel", sum("a", array_type({1}, 65600)).data_), {.why = &why}));
  EXPECT_NE(why.find("there is none"), std::string::npos) << why;
  // One after the other, which has no main result.
  const auto about = Message().message(1, named("a", array_type({1}, 65600))).message(10, named("y", number));
  why.clear();
  EXPECT_FALSE(cpu()->load_file(place.write("pipeline.mlmodel", Message().number(1, 1).message(2, about).message(202, Message().message(1, sum("a", array_type({1}, 65600)))).data_), {.why = &why}));
  EXPECT_NE(why.find("y: neither"), std::string::npos) << why;
  EXPECT_EQ(cpu()->load_file(place.write("x.onnx", "x"), {.why = &why}).error(), std::errc::not_supported);
  EXPECT_NE(why.find("add_loader"), std::string::npos) << why;
}

TEST(AccelFiles, WhichDeviceIsTheFastest) {
  const Place place;
  const auto file = place.write("colours.mlmodel", classifier());
  const auto all = accel::devices();
  const auto measured = accel::measure(file, all, std::chrono::milliseconds(1), 3);
  EXPECT_EQ(measured.size(), all.size());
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
  if (directory == nullptr) SKIP_TEST() << "QBUEM_TEST_MODELS is not set";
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
