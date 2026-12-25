// Files for ONNX Runtime are written here, so that nothing has to be downloaded.
// With QBUEM_TEST_MODELS=DIRECTORY also those real models that are there.

#include "protobuf.hpp"

#include <qbuem/accel/engine.hpp>
#include <qbuem/accel/onnx.hpp>
#include <qbuem/accel/results.hpp>
#include <qbuem/core/dispatcher.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <latch>
#include <random>
#include <thread>
#include <unistd.h>

using namespace qbuem;
namespace fs = std::filesystem;
using accel::detail::Message;

namespace {

constexpr uint64_t kFloat = 1;
constexpr uint64_t kInt64 = 7;
constexpr uint64_t kBool = 9;
constexpr uint64_t kDouble = 11;

/// -1: a size with a name, which may be anything.
Message value(std::string_view name, uint64_t type, std::initializer_list<int64_t> sizes) {
  Message shape;
  int i = 0;
  for (const int64_t s : sizes) {
    ++i;
    if (s < 0) shape.message(1, Message().bytes(2, std::string(name) + std::to_string(i)));
    else shape.message(1, Message().number(1, static_cast<uint64_t>(s)));
  }
  return Message().bytes(1, name).message(2, Message().message(1, Message().number(1, type).message(2, shape)));
}
Message node(std::string_view what, std::initializer_list<std::string_view> in, std::string_view out) {
  Message n;
  for (const auto i : in) n.bytes(1, i);
  return n.bytes(2, out).bytes(4, what);
}
std::string file_of(const Message &graph, std::string_view labels = {}) {
  Message m;
  m.number(1, 8).message(7, graph).message(8, Message().number(2, 13));
  if (!labels.empty()) m.message(14, Message().bytes(1, "names").bytes(2, labels));
  return m.data_;
}
std::string relu(std::initializer_list<int64_t> sizes, std::string_view labels = {}, uint64_t type = kFloat) {
  Message g;
  g.message(1, node("Relu", {"in"}, "out")).bytes(2, "g").message(11, value("in", type, sizes)).message(12, value("out", type, sizes));
  return file_of(g, labels);
}
/// Where a row is not 0: nobody knows how many that are before.
std::string where() {
  Message g;
  g.message(1, node("Cast", {"in"}, "b").message(5, Message().bytes(1, "to").number(3, kBool).number(20, 2)));
  g.message(1, node("NonZero", {"b"}, "out")).message(1, node("Identity", {"b"}, "yes")).bytes(2, "g");
  g.message(11, value("in", kFloat, {6})).message(12, value("out", kInt64, {1, -1})).message(12, value("yes", kBool, {6}));
  return file_of(g);
}

class AccelOnnx : public ::testing::Test {
protected:
  AccelOnnx() { fs::create_directories(path); }
  ~AccelOnnx() override { fs::remove_all(path); }
  void SetUp() override { ASSERT_TRUE(accel::use_onnx()); }
  std::string write(const std::string &name, std::string_view content) const {
    std::ofstream(path / name, std::ios::binary) << content;
    return (path / name).string();
  }
  fs::path path = fs::temp_directory_path() / ("qbuem_onnx_" + std::to_string(::getpid()));
  std::shared_ptr<accel::Device> cpu = accel::find(accel::Kind::Cpu);
};

accel::Network random_network(std::mt19937 &random, std::vector<std::size_t> sizes, bool bias) {
  accel::Network n{.inputs = sizes[0]};
  std::normal_distribution<float> of(0, 0.2F);
  for (std::size_t i = 1; i < sizes.size(); ++i) {
    accel::Layer l{.outputs = sizes[i], .relu = i + 1 < sizes.size()};
    for (std::size_t k = 0; k < sizes[i] * sizes[i - 1]; ++k) l.weights.push_back(of(random));
    for (std::size_t k = 0; bias && k < sizes[i]; ++k) l.bias.push_back(of(random));
    n.layers.push_back(std::move(l));
  }
  return n;
}

} // namespace

TEST_F(AccelOnnx, TheSameAsOurOwnLoops) {
  std::mt19937 random(3);
  for (const bool bias : {true, false}) {
    const auto network = random_network(random, {40, 30, 7}, bias);
    const auto file = write("n.onnx", accel::to_onnx(network));
    const auto ours = cpu->load(network);
    ASSERT_TRUE(ours);
    for (const auto &device : accel::devices()) {
      std::string why;
      const auto theirs = device->load_file(file, {.why = &why});
      ASSERT_TRUE(theirs) << device->name() << ": " << why;
      EXPECT_NE((*theirs)->placement().find("ONNX Runtime"), std::string::npos);
      accel::Pages in(160);
      accel::Pages a(28);
      accel::Pages b(28);
      for (float &x : in.as<float>().first(40)) x = static_cast<float>(random() % 100) / 50 - 1;
      auto first = (*ours)->bind(in.bytes().first(160), a.bytes().first(28));
      auto second = (*theirs)->bind(in.bytes().first(160), b.bytes().first(28));
      ASSERT_TRUE(first && second && first->run_blocking() && second->run_blocking());
      for (std::size_t i = 0; i < 7; ++i) EXPECT_NEAR(a.as<float>()[i], b.as<float>()[i], 0.02) << device->name();
    }
  }
}

TEST_F(AccelOnnx, SizesThatMayBeAnything) {
  const auto file = write("r.onnx", relu({-1, 3, -1}));
  std::string why;
  EXPECT_FALSE(cpu->load_file(file, {.why = &why}));
  EXPECT_NE(why.find("in"), std::string::npos) << why;
  const auto model = cpu->load_file(file, {.shapes = {{"in", {1, 3, 5}}}});
  ASSERT_TRUE(model);
  EXPECT_EQ((*model)->inputs()[0].shape, (std::vector<std::size_t>{1, 3, 5}));
  EXPECT_EQ((*model)->outputs()[0].shape, (std::vector<std::size_t>{1, 3, 5}));
  EXPECT_FALSE(cpu->load_file(file, {.shapes = {{"in", {1, 4, 5}}}}));
  EXPECT_FALSE(cpu->load_file(file, {.shapes = {{"in", {1, 3}}}}));
  // One at a time without a word.
  const auto one = cpu->load_file(write("o.onnx", relu({-1, 4})));
  ASSERT_TRUE(one);
  EXPECT_EQ((*one)->outputs()[0].shape, (std::vector<std::size_t>{1, 4}));
  EXPECT_FALSE((*one)->outputs()[0].variable);
}

TEST_F(AccelOnnx, AsManyAsThereAre) {
  const auto file = write("w.onnx", where());
  for (const std::size_t most : {4U, 10U}) {
    const auto model = cpu->load_file(file, {.most_rows = most});
    ASSERT_TRUE(model);
    const auto &outputs = (*model)->outputs();
    ASSERT_EQ(outputs.size(), 2U);
    EXPECT_TRUE(outputs[0].variable);
    EXPECT_EQ(outputs[0].type, accel::Type::Int64);
    EXPECT_EQ(outputs[0].shape, (std::vector<std::size_t>{1, most}));
    EXPECT_EQ(outputs[1].type, accel::Type::Uint8);
    auto engine = accel::Engine::make(*model, {.contexts = 1});
    ASSERT_TRUE(engine);
    for (const auto &rows : {std::vector<float>{0, 1, 0, 1, 1, 0}, {1, 1, 1, 1, 1, 1}, {0, 0, 0, 0, 0, 0}, {0, 0, 1, 0, 0, 0}}) {
      auto c = (*engine)->try_acquire();
      ASSERT_TRUE(c);
      std::ranges::copy(rows, c->input<float>().begin());
      ASSERT_TRUE(c->run_blocking());
      std::vector<int64_t> wanted;
      for (std::size_t i = 0; i < rows.size(); ++i)
        if (rows[i] != 0) wanted.push_back(static_cast<int64_t>(i));
      wanted.resize(most); // cut off, or zeros
      const auto got = c->output<int64_t>(0).first(most);
      EXPECT_EQ(std::vector<int64_t>(got.begin(), got.end()), wanted);
      for (std::size_t i = 0; i < rows.size(); ++i) EXPECT_EQ(c->output<uint8_t>(1)[i], rows[i] != 0);
    }
  }
  const auto room = cpu->load_file(file, {.shapes = {{"out", {1, 6}}}});
  ASSERT_TRUE(room);
  EXPECT_EQ((*room)->outputs()[0].shape, (std::vector<std::size_t>{1, 6}));
}

TEST_F(AccelOnnx, NamesOfClasses) {
  const auto labels = [&](std::string_view text) {
    const auto m = cpu->load_file(write("l.onnx", relu({1, 2}, text)));
    return m ? (*m)->labels() : std::vector<std::string>{"?"};
  };
  EXPECT_EQ(labels("{0: 'a cat', 1: \"driver's cab\"}"), (std::vector<std::string>{"a cat", "driver's cab"}));
  EXPECT_TRUE(labels("").empty());
  for (const auto *const wrong : {"{", "{}", "{1: 'a'}", "{0: 'a", "{0 'a'", "{0: a}", "{0: 'a', 5: 'b'}", "{0:", "{99999999999999999999999: 'a'}", "['a']"}) EXPECT_LE(labels(wrong).size(), 1U) << wrong;
}

TEST_F(AccelOnnx, WhatCannotBe) {
  std::string why;
  auto r = cpu->load_file((path / "none.onnx").string(), {.why = &why});
  ASSERT_FALSE(r);
  EXPECT_EQ(r.error(), std::errc::no_such_file_or_directory);
  why.clear();
  EXPECT_FALSE(cpu->load_file(write("b.onnx", "no model"), {.why = &why}));
  EXPECT_FALSE(why.empty());
  r = cpu->load_file(write("d.onnx", relu({1, 2}, {}, kDouble)), {.why = &why});
  ASSERT_FALSE(r);
  EXPECT_EQ(r.error(), std::errc::not_supported);
  // A provider that is not there is an error, not a slow model.
  why.clear();
  EXPECT_FALSE(cpu->load_file(write("p.onnx", relu({1, 2})), {.provider = "Nonsense", .why = &why}));
  EXPECT_FALSE(why.empty());
  const auto providers = accel::onnx_providers();
  if (!std::ranges::contains(providers, "CUDAExecutionProvider")) EXPECT_FALSE(cpu->load_file((path / "p.onnx").string(), {.provider = "CUDA"}));
  // Damaged files are refused or do something, but nothing worse.
  std::mt19937 random(5);
  const auto network = random_network(random, {6, 5, 4}, true);
  const std::string good = accel::to_onnx(network);
  for (int i = 0; i < 300; ++i) {
    std::string bad = good;
    for (int k = 0; k < 3; ++k) bad[random() % bad.size()] = static_cast<char>(random());
    (void)cpu->load_file(write("x.onnx", bad));
  }
}

TEST_F(AccelOnnx, ManyAtOnceWhileModelsChange) {
  std::mt19937 random(9);
  const auto network = random_network(random, {64, 64, 8}, true);
  const auto file = write("n.onnx", accel::to_onnx(network));
  auto model = cpu->load_file(file, {.threads = 1});
  ASSERT_TRUE(model);
  auto engine = accel::Engine::make(*model, {.contexts = 8});
  ASSERT_TRUE(engine);
  std::vector<float> expected;
  {
    auto c = (*engine)->try_acquire();
    std::ranges::fill(c->input<float>().first(64), 0.5F);
    ASSERT_TRUE(c->run_blocking());
    expected.assign(c->output<float>().begin(), c->output<float>().begin() + 8);
  }
  std::atomic<bool> stop{false};
  std::atomic<int> wrong{0};
  std::atomic<int> runs{0};
  std::vector<std::jthread> threads;
  for (int t = 0; t < 3; ++t)
    threads.emplace_back([&] {
      while (!stop) {
        auto c = (*engine)->try_acquire();
        if (!c) continue;
        std::ranges::fill(c->input<float>().first(64), 0.5F);
        const auto r = c->run_blocking();
        if (!r) continue;
        ++runs;
        for (std::size_t i = 0; i < 8; ++i)
          if (std::abs(c->output<float>()[i] - expected[i]) > 1e-4) ++wrong;
      }
    });
  for (int i = 0; i < 10; ++i) {
    const auto next = cpu->load_file(file, {.threads = 1 + i % 2});
    ASSERT_TRUE(next);
    EXPECT_TRUE((*engine)->inject(*next));
  }
  stop = true;
  threads.clear();
  EXPECT_EQ(wrong, 0);
  EXPECT_GT(runs, 0);
}

TEST_F(AccelOnnx, InAReactor) {
  const auto model = cpu->load_file(write("r.onnx", relu({1, 4})));
  ASSERT_TRUE(model);
  accel::Pages in(16);
  accel::Pages out(16);
  auto job = (*model)->bind(in.bytes().first(16), out.bytes().first(16));
  ASSERT_TRUE(job);
  Dispatcher dispatcher(1);
  std::jthread thread([&] { dispatcher.run(); });
  std::latch done(1);
  std::atomic<int> good{0};
  dispatcher.spawn([](accel::Job &j, accel::Pages &i, accel::Pages &o, std::atomic<int> &g, std::latch &l) -> Task<void> {
    for (int k = 0; k < 200; ++k) {
      i.as<float>()[1] = static_cast<float>(k);
      i.as<float>()[2] = static_cast<float>(-k);
      const auto r = co_await j.run();
      if (r && o.as<float>()[1] == static_cast<float>(k) && o.as<float>()[2] == 0) ++g;
    }
    l.count_down();
  }(*job, in, out, good, done));
  done.wait();
  dispatcher.stop();
  EXPECT_EQ(good, 200);
}

TEST_F(AccelOnnx, RealModels) {
  const char *directory = std::getenv("QBUEM_TEST_MODELS"); // NOLINT(concurrency-mt-unsafe)
  if (directory == nullptr) GTEST_SKIP() << "QBUEM_TEST_MODELS is not set";
  int tried = 0;
  for (const auto &f : fs::directory_iterator(directory)) {
    if (f.path().extension() != ".onnx") continue;
    ++tried;
    std::string why;
    const auto model = cpu->load_file(f.path().string(), {.shapes = {{"input_1", {1, 3, 416, 416}}, {"inputs", {1, 300, 300, 3}}}, .why = &why});
    ASSERT_TRUE(model) << f.path() << ": " << why;
    auto engine = accel::Engine::make(*model, {.contexts = 2});
    ASSERT_TRUE(engine);
    for (int i = 0; i < 10; ++i) {
      auto c = (*engine)->try_acquire();
      ASSERT_TRUE(c && c->run_blocking()) << f.path();
    }
  }
  EXPECT_GT(tried, 0);
}
