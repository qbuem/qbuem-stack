// Tests that must fail do so: otherwise all the others would say nothing.

#include "test.hpp"

#include <algorithm>
#include <cstdio>
#include <stdexcept>
#include <thread>

namespace {

int g_steps = 0;
int g_suites = 0;

struct Fixture : testing::Test {
  static void SetUpTestSuite() { ++g_suites; }
  static void TearDownTestSuite() { g_suites += 10; }
  void SetUp() override { ++g_steps; }
  void TearDown() override { g_steps += 100; }
};
struct NotReady : testing::Test {
  void SetUp() override { FAIL() << "not ready"; }
};
struct NoConstructor : testing::Test {
  NoConstructor() { throw std::runtime_error("no"); }
};
struct Numbers : testing::TestWithParam<int> {};
struct Pairs : testing::TestWithParam<std::tuple<int, bool>> {};
template <typename T>
struct Sizes : testing::Test {};
using Two = testing::Types<char, int>;

int g_sum = 0;

} // namespace

TEST(Bad, True) { EXPECT_TRUE(1 > 2); }
TEST(Bad, False) { EXPECT_FALSE(2 > 1) << "with a text"; }
TEST(Bad, Eq) { EXPECT_EQ(std::string("a"), "b"); }
TEST(Bad, Ne) { EXPECT_NE(1, 1); }
TEST(Bad, Lt) { EXPECT_LT(2, 2); }
TEST(Bad, Le) { EXPECT_LE(3, 2); }
TEST(Bad, Gt) { EXPECT_GT(2, 2); }
TEST(Bad, Ge) { EXPECT_GE(1, 2); }
TEST(Bad, Near) { EXPECT_NEAR(1.0, 1.2, 0.1); }
TEST(Bad, NearNan) { EXPECT_NEAR(std::nan(""), 1.0, 0.1); }
TEST(Bad, Double) { EXPECT_DOUBLE_EQ(1.0, 1.0 + 1e-14); }
TEST(Bad, Float) { EXPECT_FLOAT_EQ(1.0F, 1.00001F); }
TEST(Bad, NanIsNothing) { EXPECT_DOUBLE_EQ(std::nan(""), std::nan("")); }
TEST(Bad, Text) { EXPECT_STREQ("a", "b"); }
TEST(Bad, TextNull) { EXPECT_STREQ("a", nullptr); }
TEST(Bad, TextSame) { EXPECT_STRNE("a", "a"); }
TEST(Bad, NoThrow) { EXPECT_THROW((void)0, std::runtime_error); }
TEST(Bad, OtherThrow) { EXPECT_THROW(throw 1, std::runtime_error); }
TEST(Bad, Add) { ADD_FAILURE(); }
TEST(Bad, Fail) { FAIL(); }
TEST(Bad, Throws) { throw std::runtime_error("on its own"); }
TEST(Bad, OtherThread) {
  std::thread([] { EXPECT_EQ(1, 2); }).join();
}
TEST(Bad, OnlyTheFirstOfTwo) {
  EXPECT_EQ(1, 2);
  EXPECT_EQ(1, 1);
}
TEST(Bad, SkippedTooLate) {
  EXPECT_EQ(1, 2);
  SKIP_TEST();
}
TEST_F(NotReady, Body) { g_sum = -1'000'000; }
TEST_F(NoConstructor, Body) { g_sum = -1'000'000; }

TEST(Stops, Assert) {
  ASSERT_EQ(1, 2);
  g_sum = -1'000'000;
}
TEST(Goes, Expect) {
  EXPECT_EQ(1, 2);
  g_sum += 1000;
}

TEST(Good, Everything) {
  EXPECT_EQ(std::vector<int>(3).size(), 3); // whatever the sign
  EXPECT_EQ(static_cast<int *>(nullptr), nullptr);
  EXPECT_DOUBLE_EQ(0.1 + 0.2, 0.3);
  EXPECT_DOUBLE_EQ(0.0, -0.0);
  EXPECT_NEAR(1.0, 1.05, 0.1);
  EXPECT_THROW(throw std::out_of_range("x"), std::logic_error);
  if (g_sum == -1) EXPECT_TRUE(false);
  else g_sum += 0;
  SCOPED_TRACE("not seen");
  testing::capture_stderr();
  std::fputs("to stderr", stderr);
  EXPECT_EQ(testing::captured_stderr(), "to stderr");
  EXPECT_EQ(testing::current_test(), "Everything");
  EXPECT_FALSE(HasFatalFailure());
}
TEST(Good, Skipped) { SKIP_TEST() << "no reason"; }
TEST_F(Fixture, One) { ++g_steps; }
TEST_F(Fixture, Other) { ++g_steps; }
TEST_P(Numbers, Sum) { g_sum += GetParam(); }
INSTANTIATE_TEST_SUITE_P(, Numbers, testing::Values(1, 2, 3));
TEST_P(Pairs, Sum) { g_sum += std::get<1>(GetParam()) ? std::get<0>(GetParam()) : 0; }
INSTANTIATE_TEST_SUITE_P(Some, Pairs, testing::Combine(testing::ValuesIn(std::vector{10, 20}), testing::Bool()),
                         [](const auto &i) { return std::to_string(std::get<0>(i.param)) + (std::get<1>(i.param) ? "Yes" : "No"); });
TYPED_TEST_SUITE(Sizes, Two);
TYPED_TEST(Sizes, Sum) { g_sum += static_cast<int>(sizeof(TypeParam)) * 100; }

int main() {
  int wrong = 0;
  const auto must = [&](bool ok, const char *what) { // not with what is tested here
    if (ok) return;
    std::printf("WRONG: %s\n", what);
    ++wrong;
  };
  const testing::Outcome bad = testing::run("Bad.*:NotReady.*:NoConstructor.*:Stops.*:Goes.*");
  must(bad.ran == 28, "28 tests that must fail");
  must(bad.failed.size() == bad.ran && bad.skipped.empty(), "all of them fail");
  must(g_sum == 1000, "ASSERT_ leaves, EXPECT_ goes on, and nothing runs after SetUp() has failed");

  g_sum = 0;
  const testing::Outcome good = testing::run("-Bad.*:NotReady.*:NoConstructor.*:Stops.*:Goes.*");
  must(good.failed.empty(), "none of the others fails");
  must(good.ran == 13, "13 others");
  must(good.skipped == std::vector<std::string>{"Good.Skipped"}, "one is skipped");
  must(g_sum == 6 + 30 + 500, "each value and each type once");
  must(g_steps == 204 && g_suites == 11, "SetUp() and TearDown() for each, those of the suite once");
  must(testing::run("Some/Pairs.Sum/20Yes").ran == 1 && testing::run("*.Sum/?").ran == 3 && testing::run("Nothing").ran == 0, "filters");
  const char *args[] = {"program", "--filter=Nothing"};
  must(testing::run(2, const_cast<char **>(args)) == 1, "no test is no success");
  std::printf(wrong == 0 ? "\nThe checks can be trusted.\n" : "\n%d things are wrong.\n", wrong);
  return wrong == 0 ? 0 : 1;
}
