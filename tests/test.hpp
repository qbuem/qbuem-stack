#pragma once
// The tests of this project need no library, so this is what they are written with.
//
//   TEST(Suite, Name) { EXPECT_EQ(f(2), 4) << "why it matters"; }
//
// EXPECT_ goes on after a failure, ASSERT_ leaves the function. TEST_F takes a fixture derived from testing::Test, TEST_P one
// derived from testing::TestWithParam<T> together with INSTANTIATE_TEST_SUITE_P, TYPED_TEST a template. Names and behaviour are
// those many people know from GoogleTest, of which this is no copy: only what is used here is here. Failures may come from any thread.
//
//   program [--list] [--filter=Suite.*:Other.Name-Suite.NotThis] [--repeat=N]        or TEST_FILTER in the environment

#include <chrono>
#include <cmath>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <initializer_list>
#include <iterator>
#include <limits>
#include <memory>
#include <optional>
#include <ostream>
#include <ranges>
#include <sstream>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

namespace testing {

// ── Values as text ───────────────────────────────────────────────────────────

template <typename T>
concept Printable = requires(std::ostream &o, const T &v) { o << v; };

template <typename T>
std::string PrintToString(const T &v) {
  std::ostringstream o;
  if constexpr (std::is_same_v<T, bool>) {
    o << (v ? "true" : "false");
  } else if constexpr (std::is_same_v<T, std::nullptr_t>) {
    o << "nullptr";
  } else if constexpr (std::is_same_v<T, char> || std::is_same_v<T, signed char> || std::is_same_v<T, unsigned char>) {
    o << static_cast<int>(v);
    if (v >= 32 && v < 127) o << " '" << static_cast<char>(v) << '\'';
  } else if constexpr (std::is_convertible_v<const T &, const char *>) {
    const char *text = v;
    o << (text == nullptr ? std::string("null") : PrintToString(std::string_view(text)));
  } else if constexpr (std::is_convertible_v<const T &, std::string_view>) {
    constexpr std::string_view kHex = "0123456789abcdef";
    o << '"';
    for (const char c : std::string_view(v)) {
      const auto u = static_cast<unsigned char>(c);
      if (c == '\n') o << "\\n";
      else if (c == '\r') o << "\\r";
      else if (u < 32 || u == 127) o << "\\x" << kHex[u >> 4] << kHex[u & 15];
      else o << c;
    }
    o << '"';
  } else if constexpr (std::is_floating_point_v<T>) {
    o.precision(std::numeric_limits<T>::max_digits10);
    o << v;
  } else if constexpr (Printable<T>) {
    o << v;
  } else if constexpr (std::is_enum_v<T>) {
    o << +static_cast<std::underlying_type_t<T>>(v);
  } else if constexpr (requires { v.has_value(); *v; }) {
    if (v.has_value()) o << PrintToString(*v);
    else o << "nothing";
  } else if constexpr (std::ranges::input_range<const T>) {
    o << '{';
    size_t n = 0;
    for (const auto &e : v) {
      if (n == 32) {
        o << ", ...";
        break;
      }
      o << (n++ == 0 ? "" : ", ") << PrintToString(static_cast<const std::ranges::range_value_t<const T> &>(e));
    }
    o << '}';
  } else if constexpr (requires { v.first; v.second; }) {
    o << '(' << PrintToString(v.first) << ", " << PrintToString(v.second) << ')';
  } else {
    o << "something of " << sizeof(T) << " bytes";
  }
  return o.str();
}

/// What is written behind a check.
class Message {
public:
  template <typename T>
  Message &operator<<(const T &v) {
    if constexpr (std::is_same_v<T, bool>) out_ << (v ? "true" : "false");
    else if constexpr (std::is_same_v<T, std::nullptr_t>) out_ << "nullptr";
    else if constexpr (std::is_same_v<T, Message>) out_ << v.text();
    else out_ << v;
    return *this;
  }
  [[nodiscard]] std::string text() const { return out_.str(); }

private:
  std::ostringstream out_;
};

// ── Results of checks ────────────────────────────────────────────────────────

struct Verdict {
  bool ok = true;
  std::string text{}; // if it is not
  explicit operator bool() const noexcept { return ok; }
};

enum class Kind : uint8_t { Failure, Fatal, Skip };

/// `Report{...} = Message() << ...`, which binds as it should and is void, so that it can stand behind `return`.
struct Report {
  Kind kind;
  const char *file;
  int line;
  std::string text{};
  void operator=(const Message &more) const; // NOLINT(misc-unconventional-assign-operator)
};

Verdict judge_bool(bool value, bool wanted, const char *text);
Verdict judge_text(const char *a_text, const char *b_text, const char *a, const char *b, bool equal);
Verdict judge_near(const char *a_text, const char *b_text, double a, double b, double most);

template <typename A, typename B>
[[gnu::noinline]] Verdict wrong(const char *a_text, const char *op, const char *b_text, const A &a, const B &b) {
  return {false, std::string("Expected: ") + a_text + ' ' + op + ' ' + b_text + "\n  Left:  " + PrintToString(a) + "\n  Right: " + PrintToString(b)};
}

// As in a test: `size() == 3` is meant, whatever the sign of 3 is.
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wsign-compare"
#pragma GCC diagnostic ignored "-Wfloat-equal"
#define QBUEM_TEST_COMPARE(name, op)                                                                 \
  template <typename A, typename B>                                                                  \
  Verdict name(const char *a_text, const char *b_text, const A &a, const B &b) {                     \
    if (a op b) return {};                                                                           \
    return wrong(a_text, #op, b_text, a, b);                                                         \
  }
QBUEM_TEST_COMPARE(judge_eq, ==)
QBUEM_TEST_COMPARE(judge_ne, !=)
QBUEM_TEST_COMPARE(judge_lt, <)
QBUEM_TEST_COMPARE(judge_le, <=)
QBUEM_TEST_COMPARE(judge_gt, >)
QBUEM_TEST_COMPARE(judge_ge, >=)
#undef QBUEM_TEST_COMPARE
#pragma GCC diagnostic pop

/// Equal but for the last digits: at most 4 numbers lie between them.
template <typename T>
Verdict judge_close(const char *a_text, const char *b_text, std::type_identity_t<T> a, std::type_identity_t<T> b) {
  using Bits = std::conditional_t<sizeof(T) == 4, int32_t, int64_t>;
  const auto place = [](T v) { // of all numbers in order
    Bits i;
    std::memcpy(&i, &v, sizeof i);
    using U = std::make_unsigned_t<Bits>;
    constexpr U kSign = U{1} << (sizeof(Bits) * 8 - 1);
    const U u = static_cast<U>(i);
    return (u & kSign) != 0 ? static_cast<U>(~u + 1) : static_cast<U>(kSign | u);
  };
  if (!std::isnan(a) && !std::isnan(b)) {
    const auto x = place(a);
    const auto y = place(b);
    if ((x > y ? x - y : y - x) <= 4) return {};
  }
  return wrong(a_text, "==", b_text, a, b);
}

/// Belongs to what fails in this thread as long as it lives.
class Trace {
public:
  Trace(const char *file, int line, const Message &text);
  Trace(const Trace &) = delete;
  Trace &operator=(const Trace &) = delete;
  ~Trace();
};

// ── Tests ────────────────────────────────────────────────────────────────────

class Test {
public:
  Test() = default;
  Test(const Test &) = delete;
  Test &operator=(const Test &) = delete;
  virtual ~Test() = default;

  static void SetUpTestSuite() {}
  static void TearDownTestSuite() {}
  /// Of the test that is running.
  static bool HasFatalFailure() noexcept;
  /// Printed with the test.
  template <typename T>
  static void RecordProperty(const std::string &name, const T &value) { note(name + ": " + PrintToString(value)); }

protected:
  virtual void SetUp() {}
  virtual void TearDown() {}

private:
  friend struct Runner;
  virtual void TestBody() = 0;
  static void note(const std::string &text);
};

template <typename T>
class TestWithParam : public Test {
public:
  using ParamType = T;
  static const T &GetParam() noexcept { return *current; }
  static inline const T *current = nullptr; // set by those who start the test
};

struct Case {
  std::string suite;
  std::string name;
  std::function<std::unique_ptr<Test>()> make;
  void (*begin)(); // before the first of the suite, and after the last
  void (*end)();
};

bool add(Case c);
bool add_later(std::function<void()> expand); // when the program runs: it calls add()

template <typename Fixture>
struct Statics : Fixture { // they may be protected
  static void begin() { Fixture::SetUpTestSuite(); }
  static void end() { Fixture::TearDownTestSuite(); }
};

template <typename T, typename Fixture>
bool add_test(const char *suite, const char *name) {
  return add({suite, name, [] { return std::make_unique<T>(); }, &Statics<Fixture>::begin, &Statics<Fixture>::end});
}

template <typename... Ts>
struct Types {};

template <template <typename> class T, template <typename> class Fixture, typename... Ts>
bool add_typed(const char *suite, const char *name, Types<Ts...> /*types*/) {
  int i = 0;
  return (add_test<T<Ts>, Fixture<Ts>>((std::string(suite) + '/' + std::to_string(i++)).c_str(), name) && ...);
}

// ── Tests with values ────────────────────────────────────────────────────────

template <typename... Vs>
struct Values {
  std::tuple<Vs...> values;
  explicit Values(Vs... v) : values(std::move(v)...) {}
  template <typename T>
  [[nodiscard]] std::vector<T> all() const {
    return std::apply([](const auto &...v) { return std::vector<T>{static_cast<T>(v)...}; }, values);
  }
};
template <typename Container>
struct ValuesIn {
  Container values;
  explicit ValuesIn(Container c) : values(std::move(c)) {}
  template <typename T>
  [[nodiscard]] std::vector<T> all() const { return {std::begin(values), std::end(values)}; }
};
inline Values<bool, bool> Bool() { return Values(false, true); }
/// Each of the first with each of the second.
template <typename First, typename Second>
struct Combine {
  First first;
  Second second;
  Combine(First a, Second b) : first(std::move(a)), second(std::move(b)) {}
  template <typename T>
  [[nodiscard]] std::vector<T> all() const {
    std::vector<T> r;
    for (const auto &a : first.template all<std::tuple_element_t<0, T>>())
      for (const auto &b : second.template all<std::tuple_element_t<1, T>>()) r.emplace_back(a, b);
    return r;
  }
};

template <typename T>
struct ParamInfo {
  T param;
  size_t index;
};

template <typename Fixture>
class ParamSuite {
public:
  using Param = typename Fixture::ParamType;

  template <typename T>
  static bool add_test(const char *name) {
    tests().push_back({name, [] { return std::unique_ptr<Test>(std::make_unique<T>()); }});
    return true;
  }
  /// `make()` gives a tuple of the values and, if wanted, a function for their names.
  template <typename Make>
  static bool add_values(std::string prefix, const char *suite, Make make) {
    return add_later([prefix = std::move(prefix), suite, make] {
      const auto what = make();
      const auto values = std::make_shared<std::vector<Param>>(std::get<0>(what).template all<Param>());
      for (const auto &[name, create] : tests()) {
        for (size_t i = 0; i < values->size(); ++i) {
          std::string label = std::to_string(i);
          if constexpr (std::tuple_size_v<std::remove_cvref_t<decltype(what)>> > 1) label = std::get<1>(what)(ParamInfo<Param>{(*values)[i], i});
          add({prefix.empty() ? suite : prefix + '/' + suite, name + ('/' + label),
               [values, i, create] {
                 TestWithParam<Param>::current = &(*values)[i];
                 return create();
               },
               &Statics<Fixture>::begin, &Statics<Fixture>::end});
        }
      }
    });
  }

private:
  struct Entry {
    std::string name;
    std::unique_ptr<Test> (*create)();
  };
  static std::vector<Entry> &tests() {
    static std::vector<Entry> t;
    return t;
  }
};

// ── Running them ─────────────────────────────────────────────────────────────

struct Outcome {
  size_t ran = 0;
  std::vector<std::string> failed;
  std::vector<std::string> skipped;
};
Outcome run(std::string_view filter);
int run(int argc, char **argv); ///< For main(): what the program should return.

std::string current_test(); ///< Its name without the suite.
std::string TempDir();      ///< With a / at the end.
void capture_stderr();      ///< Until captured_stderr(), which returns it.
std::string captured_stderr();

} // namespace testing

// ── Macros ───────────────────────────────────────────────────────────────────

#define QBUEM_TEST_CLASS(suite, name) suite##_##name##_Test
#define QBUEM_TEST_JOIN_(a, b) a##b
#define QBUEM_TEST_JOIN(a, b) QBUEM_TEST_JOIN_(a, b)

#define QBUEM_TEST(suite, name, fixture)                                                             \
  class QBUEM_TEST_CLASS(suite, name) : public fixture {                                             \
    void TestBody() override;                                                                        \
  };                                                                                                 \
  [[maybe_unused]] static const bool QBUEM_TEST_JOIN(suite##_##name, _added) =                       \
      ::testing::add_test<QBUEM_TEST_CLASS(suite, name), fixture>(#suite, #name);                    \
  void QBUEM_TEST_CLASS(suite, name)::TestBody()

#define TEST(suite, name) QBUEM_TEST(suite, name, ::testing::Test)
#define TEST_F(fixture, name) QBUEM_TEST(fixture, name, fixture)

#define TEST_P(fixture, name)                                                                        \
  class QBUEM_TEST_CLASS(fixture, name) : public fixture {                                           \
    void TestBody() override;                                                                        \
  };                                                                                                 \
  [[maybe_unused]] static const bool QBUEM_TEST_JOIN(fixture##_##name, _added) =                     \
      ::testing::ParamSuite<fixture>::add_test<QBUEM_TEST_CLASS(fixture, name)>(#name);              \
  void QBUEM_TEST_CLASS(fixture, name)::TestBody()

#define INSTANTIATE_TEST_SUITE_P(prefix, fixture, ...)                                               \
  [[maybe_unused]] static const bool QBUEM_TEST_JOIN(fixture##_values_, __LINE__) =                  \
      ::testing::ParamSuite<fixture>::add_values(#prefix, #fixture, [] { return std::make_tuple(__VA_ARGS__); })

#define TYPED_TEST_SUITE(fixture, types) using fixture##_Types = types
#define TYPED_TEST(fixture, name)                                                                    \
  template <typename TypeParam>                                                                      \
  class QBUEM_TEST_CLASS(fixture, name) : public fixture<TypeParam> {                                \
    using TestFixture = fixture<TypeParam>;                                                          \
    void TestBody() override;                                                                        \
  };                                                                                                 \
  [[maybe_unused]] static const bool QBUEM_TEST_JOIN(fixture##_##name, _added) =                     \
      ::testing::add_typed<QBUEM_TEST_CLASS(fixture, name), fixture>(#fixture, #name, fixture##_Types{}); \
  template <typename TypeParam>                                                                      \
  void QBUEM_TEST_CLASS(fixture, name)<TypeParam>::TestBody()

// The switch: an `else` behind a check in an `if` without braces belongs to that `if`.
#define QBUEM_TEST_CHECK(verdict, on_failure)                                                        \
  switch (0)                                                                                         \
  case 0:                                                                                            \
  default:                                                                                           \
    if (const ::testing::Verdict qbuem_verdict = verdict; qbuem_verdict.ok) {                        \
    } else                                                                                           \
      on_failure
#define QBUEM_TEST_EXPECT(verdict)                                                                   \
  QBUEM_TEST_CHECK(verdict, (::testing::Report{::testing::Kind::Failure, __FILE__, __LINE__, qbuem_verdict.text}) = ::testing::Message())
#define QBUEM_TEST_ASSERT(verdict)                                                                   \
  QBUEM_TEST_CHECK(verdict, return (::testing::Report{::testing::Kind::Fatal, __FILE__, __LINE__, qbuem_verdict.text}) = ::testing::Message())

#define EXPECT_TRUE(x) QBUEM_TEST_EXPECT(::testing::judge_bool(static_cast<bool>(x), true, #x))
#define ASSERT_TRUE(x) QBUEM_TEST_ASSERT(::testing::judge_bool(static_cast<bool>(x), true, #x))
#define EXPECT_FALSE(x) QBUEM_TEST_EXPECT(::testing::judge_bool(static_cast<bool>(x), false, #x))
#define ASSERT_FALSE(x) QBUEM_TEST_ASSERT(::testing::judge_bool(static_cast<bool>(x), false, #x))
#define EXPECT_EQ(a, b) QBUEM_TEST_EXPECT(::testing::judge_eq(#a, #b, a, b))
#define ASSERT_EQ(a, b) QBUEM_TEST_ASSERT(::testing::judge_eq(#a, #b, a, b))
#define EXPECT_NE(a, b) QBUEM_TEST_EXPECT(::testing::judge_ne(#a, #b, a, b))
#define ASSERT_NE(a, b) QBUEM_TEST_ASSERT(::testing::judge_ne(#a, #b, a, b))
#define EXPECT_LT(a, b) QBUEM_TEST_EXPECT(::testing::judge_lt(#a, #b, a, b))
#define ASSERT_LT(a, b) QBUEM_TEST_ASSERT(::testing::judge_lt(#a, #b, a, b))
#define EXPECT_LE(a, b) QBUEM_TEST_EXPECT(::testing::judge_le(#a, #b, a, b))
#define ASSERT_LE(a, b) QBUEM_TEST_ASSERT(::testing::judge_le(#a, #b, a, b))
#define EXPECT_GT(a, b) QBUEM_TEST_EXPECT(::testing::judge_gt(#a, #b, a, b))
#define ASSERT_GT(a, b) QBUEM_TEST_ASSERT(::testing::judge_gt(#a, #b, a, b))
#define EXPECT_GE(a, b) QBUEM_TEST_EXPECT(::testing::judge_ge(#a, #b, a, b))
#define ASSERT_GE(a, b) QBUEM_TEST_ASSERT(::testing::judge_ge(#a, #b, a, b))
#define EXPECT_STREQ(a, b) QBUEM_TEST_EXPECT(::testing::judge_text(#a, #b, a, b, true))
#define EXPECT_STRNE(a, b) QBUEM_TEST_EXPECT(::testing::judge_text(#a, #b, a, b, false))
#define EXPECT_FLOAT_EQ(a, b) QBUEM_TEST_EXPECT(::testing::judge_close<float>(#a, #b, a, b))
#define EXPECT_DOUBLE_EQ(a, b) QBUEM_TEST_EXPECT(::testing::judge_close<double>(#a, #b, a, b))
#define ASSERT_DOUBLE_EQ(a, b) QBUEM_TEST_ASSERT(::testing::judge_close<double>(#a, #b, a, b))
#define EXPECT_NEAR(a, b, most) QBUEM_TEST_EXPECT(::testing::judge_near(#a, #b, a, b, most))
#define ASSERT_NEAR(a, b, most) QBUEM_TEST_ASSERT(::testing::judge_near(#a, #b, a, b, most))

#define EXPECT_THROW(statement, type)                                                                \
  do {                                                                                               \
    const char *qbuem_thrown = "nothing";                                                            \
    try {                                                                                            \
      statement;                                                                                     \
    } catch (const type &) {                                                                         \
      qbuem_thrown = nullptr;                                                                        \
    } catch (...) {                                                                                  \
      qbuem_thrown = "something else";                                                               \
    }                                                                                                \
    if (qbuem_thrown != nullptr)                                                                     \
      ::testing::Report{::testing::Kind::Failure, __FILE__, __LINE__,                                \
                        std::string("Expected: " #statement " throws " #type "\n  It throws ") + qbuem_thrown} = ::testing::Message(); \
  } while (false)

#define ADD_FAILURE() (::testing::Report{::testing::Kind::Failure, __FILE__, __LINE__, "Failed"}) = ::testing::Message()
#define FAIL() return (::testing::Report{::testing::Kind::Fatal, __FILE__, __LINE__, "Failed"}) = ::testing::Message()
#define SKIP_TEST() return (::testing::Report{::testing::Kind::Skip, __FILE__, __LINE__, "Skipped"}) = ::testing::Message()
#define SUCCEED() ::testing::Message()
#define SCOPED_TRACE(text) const ::testing::Trace QBUEM_TEST_JOIN(qbuem_trace_, __LINE__)(__FILE__, __LINE__, ::testing::Message() << text)
