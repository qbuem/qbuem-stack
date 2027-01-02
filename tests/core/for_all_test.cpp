/**
 * @file for_all_test.cpp
 * @brief The same for many items, one after the other or several at once.
 */

#include "test.hpp"

#include <qbuem/channel/async_channel.hpp>
#include <qbuem/core/awaiters.hpp>
#include <qbuem/core/cancel.hpp>
#include <qbuem/core/dispatcher.hpp>
#include <qbuem/core/for_all.hpp>
#include <qbuem/core/offload_pool.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <memory>
#include <numeric>
#include <ranges>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

using namespace qbuem;
using namespace std::chrono_literals;

namespace {

template <typename F>
void run(F body) {
  Dispatcher d(1);
  const auto all = [&]() -> Task<void> {
    co_await body();
    d.stop();
  };
  d.spawn(all());
  d.run();
}

/// How many are in it at the moment, and the most there were.
struct Inside {
  int now = 0, most = 0, begun = 0;
};
struct Visit {
  explicit Visit(Inside &i) : in(i) {
    ++in.begun;
    in.most = std::max(in.most, ++in.now);
  }
  ~Visit() { --in.now; }
  Visit(const Visit &) = delete;
  Visit &operator=(const Visit &) = delete;
  Inside &in;
};

std::vector<int> numbers(int n) {
  std::vector<int> v(static_cast<size_t>(n));
  std::iota(v.begin(), v.end(), 0);
  return v;
}

Task<Result<int>> twice(int i) { co_return 2 * i; }

} // namespace

TEST(ForAllTest, InTheOrderOfTheItemsHoweverManyAtOnce) {
  run([]() -> Task<void> {
    for (const size_t at_once : {size_t{0}, size_t{1}, size_t{3}, size_t{20}, size_t{1000}}) {
      Inside inside;
      const auto slow_first = [&](int i) -> Task<Result<std::string>> {
        const Visit v(inside);
        co_await AsyncSleep(std::chrono::microseconds(100 * (20 - i)));
        co_return std::to_string(i);
      };
      const auto r = co_await for_all(numbers(20), slow_first, ForAllOptions{.at_once = at_once});
      EXPECT_TRUE(r);
      if (!r) co_return;
      EXPECT_EQ(r->size(), 20U);
      for (size_t i = 0; i < r->size(); ++i) EXPECT_EQ((*r)[i], std::to_string(i));
      EXPECT_EQ(inside.most, static_cast<int>(std::clamp<size_t>(at_once, 1, 20)));
      EXPECT_EQ(inside.now, 0);
    }
  });
}

TEST(ForAllTest, AsSoonAsOneHasEndedTheNextOneBegins) {
  run([]() -> Task<void> {
    // One takes as long as all the others together: two at once need its time, not more.
    const auto f = [](int i) -> Task<Result<void>> {
      co_await AsyncSleep(i == 0 ? 100ms : 10ms);
      co_return Result<void>{};
    };
    const auto begin = std::chrono::steady_clock::now();
    const auto r = co_await for_all(numbers(9), f, ForAllOptions{.at_once = 2});
    EXPECT_TRUE(r);
    EXPECT_LT(std::chrono::steady_clock::now() - begin, 170ms);
  });
}

TEST(ForAllTest, NothingToDo) {
  run([]() -> Task<void> {
    for (const size_t at_once : {size_t{1}, size_t{4}}) {
      const ForAllOptions o{.at_once = at_once};
      const auto r = co_await for_all(std::vector<int>{}, twice, o);
      EXPECT_TRUE(r && r->empty());
      const auto t = co_await try_all(std::vector<int>{}, twice, o);
      EXPECT_TRUE(t.empty());
    }
  });
}

TEST(ForAllTest, TheFirstErrorEndsItButNotWhatIsUnderWay) {
  run([]() -> Task<void> {
    for (const size_t at_once : {size_t{1}, size_t{4}}) {
      Inside inside;
      int ended = 0;
      const auto f = [&](int i) -> Task<Result<int>> {
        const Visit v(inside);
        co_await AsyncSleep(i == 2 ? 2ms : 10ms);
        ++ended;
        if (i >= 2) co_return unexpected(std::make_error_code(i == 2 ? std::errc::io_error : std::errc::timed_out));
        co_return i;
      };
      const auto r = co_await for_all(numbers(100), f, ForAllOptions{.at_once = at_once});
      EXPECT_FALSE(r);
      EXPECT_EQ(r.error(), std::errc::io_error);
      EXPECT_EQ(inside.now, 0);
      EXPECT_EQ(ended, inside.begun);
      EXPECT_EQ(inside.begun, at_once == 1 ? 3 : 4);
    }
  });
}

TEST(ForAllTest, TryAllGoesOn) {
  run([]() -> Task<void> {
    const auto f = [](int i) -> Task<Result<int>> {
      if (i % 3 == 0) co_return unexpected(std::make_error_code(std::errc::io_error));
      if (i % 3 == 1) throw std::runtime_error("no");
      co_await AsyncSleep(1ms);
      co_return i;
    };
    for (const size_t at_once : {size_t{1}, size_t{5}}) {
      const auto all = co_await try_all(numbers(30), f, ForAllOptions{.at_once = at_once});
      EXPECT_EQ(all.size(), 30U);
      for (size_t i = 0; i < all.size(); ++i) {
        if (i % 3 == 2) {
          EXPECT_EQ(all[i].value_or(-1), static_cast<int>(i));
        } else {
          EXPECT_EQ(all[i].error(), i % 3 == 0 ? std::errc::io_error : std::errc::state_not_recoverable);
        }
      }
    }
  });
}

TEST(ForAllTest, AnExceptionIsAnError) {
  run([]() -> Task<void> {
    const auto in_it = [](int) -> Task<Result<int>> {
      co_await AsyncSleep(1ms);
      throw std::system_error(std::make_error_code(std::errc::no_such_device));
    };
    const auto a = co_await for_all(numbers(5), in_it, ForAllOptions{.at_once = 2});
    EXPECT_EQ(a.error(), std::errc::no_such_device);
    const auto before_it = [](int) -> Task<Result<int>> { throw std::bad_alloc(); }; // a plain function
    const auto b = co_await for_all(numbers(5), before_it);
    EXPECT_EQ(b.error(), std::errc::not_enough_memory);
  });
}

TEST(ForAllTest, WhatItTakesAndGives) {
  run([]() -> Task<void> {
    // Items and results that can only be moved
    std::vector<std::unique_ptr<int>> items;
    for (int i = 0; i < 5; ++i) items.push_back(std::make_unique<int>(i));
    const auto keep = [](std::unique_ptr<int> p) -> Task<Result<std::unique_ptr<int>>> {
      co_await AsyncSleep(1ms);
      co_return p;
    };
    const auto moved = co_await for_all(std::move(items), keep, ForAllOptions{.at_once = 2});
    EXPECT_TRUE(moved && *(*moved)[4] == 4);

    // A view: the items stay as they are
    std::vector<std::string> texts{"a text that is too long for the string itself", "b"};
    const auto size_of = [](std::string s) -> Task<Result<size_t>> { co_return s.size(); };
    const auto sizes = co_await for_all(std::span<std::string>(texts), size_of);
    EXPECT_TRUE(sizes && (*sizes)[1] == 1);
    EXPECT_EQ(texts[0], "a text that is too long for the string itself");
    const auto again = co_await for_all(texts, size_of); // a copy
    EXPECT_TRUE(again);
    EXPECT_EQ(texts[1], "b");

    const auto counted = co_await for_all(std::views::iota(0, 4), twice);
    EXPECT_EQ(counted.value_or(std::vector<int>{}), (std::vector{0, 2, 4, 6}));
    const auto fixed = co_await for_all(std::array{1, 2}, twice);
    EXPECT_EQ(fixed.value_or(std::vector<int>{}), (std::vector{2, 4}));
    const auto is_odd = [](int i) -> Task<Result<bool>> { co_return i % 2 == 1; };
    const auto bits = co_await for_all(numbers(3), is_odd, ForAllOptions{.at_once = 2});
    EXPECT_EQ(bits.value_or(std::vector<bool>{}), (std::vector{false, true, false}));

    // By reference: the items are there until the end
    const auto later = [](const std::string &s) -> Task<Result<size_t>> {
      co_await AsyncSleep(1ms);
      co_return s.size();
    };
    const auto lengths = co_await for_all(std::vector<std::string>(8, std::string(100, 'x')), later, ForAllOptions{.at_once = 3});
    EXPECT_TRUE(lengths && (*lengths)[7] == 100);

    // A Step that does not wait, and one that does
    const auto step = [](int i) -> Step<Result<int>> {
      if (i % 2 == 0) return Result<int>(i);
      return twice(i);
    };
    const auto steps = co_await for_all(numbers(4), step, ForAllOptions{.at_once = 2});
    EXPECT_EQ(steps.value_or(std::vector<int>{}), (std::vector{0, 2, 2, 6}));
  });
}

TEST(ForAllTest, AFunctionThatIsOnlyHere) {
  run([]() -> Task<void> {
    // The lambda is a temporary, and what it has captured is used after it has waited.
    auto all = for_all(
        numbers(6),
        [name = std::string("a text that is too long for the string itself")](int i) -> Task<Result<std::string>> {
          co_await AsyncSleep(1ms);
          co_return name + std::to_string(i);
        },
        ForAllOptions{.at_once = 3});
    const auto r = co_await all;
    EXPECT_TRUE(r && (*r)[5] == "a text that is too long for the string itself5");
  });
}

TEST(ForAllTest, StopFromOutside) {
  run([]() -> Task<void> {
    for (const size_t at_once : {size_t{1}, size_t{3}}) {
      std::stop_source stop;
      Inside inside;
      const auto f = [&](int i) -> Task<Result<int>> {
        const Visit v(inside);
        co_await AsyncSleep(1ms);
        if (i == 5) stop.request_stop();
        co_return i;
      };
      const ForAllOptions o{.at_once = at_once, .stop = stop.get_token()};
      const auto r = co_await for_all(numbers(100), f, o);
      EXPECT_EQ(r.error(), std::errc::operation_canceled);
      EXPECT_LT(inside.begun, 10);
      const auto none = co_await try_all(numbers(4), f, o); // from the beginning
      EXPECT_EQ(none.size(), 4U);
      for (const auto &n : none) EXPECT_EQ(n.error(), std::errc::operation_canceled);
    }
    // After the last one it is too late.
    std::stop_source stop;
    const auto last = [&](int i) -> Task<Result<int>> {
      if (i == 2) stop.request_stop();
      co_return i;
    };
    const auto r = co_await for_all(numbers(3), last, ForAllOptions{.stop = stop.get_token()});
    EXPECT_TRUE(r);
  });
}

TEST(ForAllTest, TheOthersAreAskedToStop) {
  run([]() -> Task<void> {
    std::stop_source stop;
    int asked = 0;
    const auto f = [&](int i, std::stop_token token) -> Task<Result<int>> {
      if (i == 0) co_await AsyncSleep(5ms);
      if (i == 0) co_return unexpected(std::make_error_code(std::errc::io_error));
      const auto r = co_await with_stop([]() -> Task<Result<int>> {
        co_await AsyncSleep(1h);
        co_return 1;
      }(), token);
      asked += token.stop_requested() ? 1 : 0;
      co_return r;
    };
    const auto r = co_await for_all(numbers(3), f, ForAllOptions{.at_once = 3});
    EXPECT_EQ(r.error(), std::errc::io_error);
    EXPECT_EQ(asked, 2);
    // From outside, also for try_all()
    const auto wait = [&](int, std::stop_token token) -> Task<Result<int>> {
      co_return co_await with_stop([]() -> Task<Result<int>> {
        co_await AsyncSleep(1h);
        co_return 1;
      }(), token);
    };
    auto waiting = try_all(numbers(4), wait, ForAllOptions{.at_once = 2, .stop = stop.get_token()});
    (void)waiting.start();
    co_await AsyncSleep(2ms);
    stop.request_stop();
    const auto all = co_await waiting;
    for (const auto &one : all) EXPECT_EQ(one.error(), std::errc::operation_canceled);
  });
}

TEST(ForAllTest, WhatIsUnderWayGoesWithIt) {
  run([]() -> Task<void> {
    for (const size_t at_once : {size_t{1}, size_t{4}}) {
      Inside inside;
      const auto f = [&](int) -> Task<Result<int>> {
        const Visit v(inside);
        co_await AsyncSleep(1h);
        co_return 1;
      };
      const auto r = co_await with_timeout(for_all(numbers(10), f, ForAllOptions{.at_once = at_once}), 5ms);
      EXPECT_EQ(r.error(), std::errc::timed_out);
      EXPECT_EQ(inside.now, 0);
      EXPECT_EQ(inside.begun, static_cast<int>(at_once));
    }
    { const auto never = for_all(numbers(10), twice); } // not begun
  });
}

TEST(ForAllTest, OneInTheOther) {
  run([]() -> Task<void> {
    const auto row = [](int y) -> Task<Result<std::vector<int>>> {
      const auto cell = [y](int x) -> Task<Result<int>> {
        co_await AsyncSleep(100us);
        co_return 10 * y + x;
      };
      co_return co_await for_all(numbers(3), cell, ForAllOptions{.at_once = 2});
    };
    const auto r = co_await for_all(numbers(4), row, ForAllOptions{.at_once = 3});
    EXPECT_TRUE(r && (*r)[3] == (std::vector{30, 31, 32}));
  });
}

TEST(ForAllTest, ManyThatNeverWait) {
  run([]() -> Task<void> { // no deeper on the stack with each
    for (const size_t at_once : {size_t{1}, size_t{8}}) {
      const auto r = co_await for_all(std::views::iota(0, 300'000), twice, ForAllOptions{.at_once = at_once});
      EXPECT_TRUE(r && r->back() == 599'998);
    }
  });
}

TEST(ForAllTest, WorkInOtherThreads) {
  OffloadPool pool(4);
  run([&]() -> Task<void> {
    std::atomic<int> sum{0};
    const auto f = [&](int i) -> Task<Result<int>> {
      co_return co_await pool.run([&sum, i] {
        sum += i;
        return i;
      });
    };
    const auto r = co_await for_all(numbers(2000), f, ForAllOptions{.at_once = 16});
    EXPECT_TRUE(r && r->back() == 1999);
    EXPECT_EQ(sum, 1999 * 1000);
  });
}

TEST(ForAllTest, TheDispatcherEndsFirst) {
  Inside inside;
  AsyncChannel<int> nothing_comes(4);
  const auto f = [&](int) -> Task<Result<int>> {
    const Visit v(inside);
    (void)co_await nothing_comes.recv();
    co_return 1;
  };
  auto all = for_all(numbers(10), f, ForAllOptions{.at_once = 3});
  {
    Dispatcher d(1);
    const auto begin = [&]() -> Task<void> {
      (void)all.start();
      d.stop();
      co_return;
    };
    d.spawn(begin());
    d.run();
  }
  EXPECT_EQ(inside.now, 3); // they wait for what does not come any more
  all = for_all(numbers(1), f);
  EXPECT_EQ(inside.now, 0);
}
