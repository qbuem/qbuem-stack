/**
 * @file scatter_gather_example.cpp
 * @brief ScatterGatherAction, DebounceAction and ThrottleAction at work.
 *
 * - Scatter-gather: a sentence is split into words, they are worked on side by side, one result comes out.
 * - A full input: try_push() says no.
 * - Debounce: of items that follow each other quickly only the last passes.
 * - Throttle: a burst passes at once, the others at the given rate. None is lost.
 *
 * Ends with 1 if something else comes out than expected.
 */

#include <qbuem/compat/print.hpp>
#include <qbuem/core/awaiters.hpp>
#include <qbuem/core/dispatcher.hpp>
#include <qbuem/pipeline/event_actions.hpp>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <memory>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

using namespace qbuem;
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

namespace {

void check(bool ok, const char *what) {
  std::println("  {} {}", ok ? "ok " : "NOT", what);
  if (!ok) std::exit(EXIT_FAILURE);
}

template <typename T>
using Output = AsyncChannel<ContextualItem<T>>;

/// Up to @p n results, for at most five seconds.
template <typename T>
std::vector<T> collect(Output<T> &out, size_t n) {
  std::vector<T> got;
  for (const auto end = Clock::now() + 5s; got.size() < n && Clock::now() < end;) {
    if (auto item = out.try_recv()) got.push_back(std::move(item->value));
    else std::this_thread::sleep_for(1ms);
  }
  return got;
}

std::vector<std::string> words(const std::string &sentence) {
  std::istringstream in(sentence);
  std::vector<std::string> all;
  for (std::string w; in >> w;) all.push_back(w);
  return all;
}

// Stands for a question to another service: this is where doing it side by side helps.
Task<Result<size_t>> length(std::string word, ActionEnv) {
  co_await sleep(50);
  co_return word.size();
}

void scatter_gather(Dispatcher &dispatcher) {
  std::println("[ScatterGatherAction] the longest word, 50 ms per word");
  ScatterGatherAction<std::string, std::string, size_t, size_t> action(
      words, length,
      [](const std::string &, std::vector<size_t> lengths) { return lengths.empty() ? size_t{0} : std::ranges::max(lengths); },
      {.max_parallel = 4, .channel_cap = 2});

  check(action.try_push("hello world foo bar"), "the first is taken");
  check(action.try_push("a considerably longer sentence"), "the second is taken");
  check(!action.try_push("one more"), "the third is not: the input is full");

  auto out = std::make_shared<Output<size_t>>(16);
  const auto begin = Clock::now();
  action.start(dispatcher, out);
  const auto got = collect(*out, 2);
  const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - begin).count();
  std::println("  2 sentences with 4 words each took {} ms, one word after the other would be 400", ms);
  check(got == std::vector<size_t>{5, 12}, "the longest words have 5 and 12 letters");
  action.stop();
}

void debounce(Dispatcher &dispatcher) {
  std::println("[DebounceAction] five items at once, gap 50 ms");
  DebounceAction<int> action({.gap = 50ms, .channel_cap = 32});
  for (int i = 1; i <= 5; ++i) check(action.try_push(i), "taken");
  auto out = std::make_shared<Output<int>>(16);
  action.start(dispatcher, out);
  check(collect(*out, 1) == std::vector{5}, "the last one passes");
  std::this_thread::sleep_for(100ms);
  check(!out->try_recv(), "and nothing else");
  action.stop();
}

void throttle(Dispatcher &dispatcher) {
  std::println("[ThrottleAction] 30 items, 100 per second, 10 at once");
  ThrottleAction<int> action({.rate_per_sec = 100, .burst = 10, .channel_cap = 64});
  std::vector<int> sent;
  for (int i = 0; i < 30; ++i) {
    if (!action.try_push(i)) check(false, "taken");
    sent.push_back(i);
  }
  auto out = std::make_shared<Output<int>>(64);
  const auto begin = Clock::now();
  action.start(dispatcher, out);
  const auto got = collect(*out, 30);
  const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - begin).count();
  std::println("  took {} ms", ms);
  check(got == sent, "all arrive, in order");
  check(ms >= 190, "the 20 after the burst take 10 ms each");
  action.stop();
}

} // namespace

int main() {
  Dispatcher dispatcher(1); // before the actions, which must go first
  std::jthread thread([&] { dispatcher.run(); });
  scatter_gather(dispatcher);
  debounce(dispatcher);
  throttle(dispatcher);
  dispatcher.drain();
  dispatcher.stop();
}
