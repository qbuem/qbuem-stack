/**
 * @file logger_test.cpp
 * @brief Logger: every kind of argument, many threads, full rings, ends of threads and loggers, rotating files.
 */

#include <qbuem/core/logger.hpp>

#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <random>
#include <regex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

using namespace qbuem;
using namespace std::chrono_literals;

struct Money { // copied, and formatted later
  long cents;
};
template <>
inline constexpr bool qbuem::kLogByValue<Money> = true;
template <>
struct std::formatter<Money> : std::formatter<double> {
  auto format(const Money &m, auto &ctx) const { return std::formatter<double>::format(static_cast<double>(m.cents) / 100, ctx); }
};
struct Person { // formatted at once
  std::string name;
};
template <>
struct std::formatter<Person> : std::formatter<std::string> {
  auto format(const Person &p, auto &ctx) const { return std::formatter<std::string>::format("<" + p.name + ">", ctx); }
};
struct Throws {};
template <>
inline constexpr bool qbuem::kLogByValue<Throws> = true;
template <>
struct std::formatter<Throws> : std::formatter<int> {
  auto format(const Throws & /*t*/, auto &ctx) const {
    if (true) throw std::runtime_error("no way"); // NOLINT
    return ctx.out();
  }
};

namespace {

/// What was written. May be used while the logger runs.
struct Sink {
  struct Shared {
    std::mutex mu;
    std::string text;
  };
  std::shared_ptr<Shared> s = std::make_shared<Shared>();
  void operator()(std::string_view t) const {
    EXPECT_TRUE(t.ends_with('\n'));
    const std::lock_guard lock(s->mu);
    s->text += t;
  }
  [[nodiscard]] std::string text() const {
    const std::lock_guard lock(s->mu);
    return s->text;
  }
  [[nodiscard]] std::vector<std::string> lines() const {
    std::vector<std::string> all;
    std::istringstream in(text());
    for (std::string l; std::getline(in, l);) all.push_back(l);
    return all;
  }
  /// Without the time, the level and the thread.
  [[nodiscard]] std::vector<std::string> messages() const {
    auto all = lines();
    for (std::string &l : all) l = l.substr(l.find("] ") + 2);
    return all;
  }
};

struct Folder {
  std::filesystem::path path = std::filesystem::temp_directory_path() / ("qlog" + std::to_string(::getpid()));
  Folder() { std::filesystem::create_directories(path); }
  ~Folder() { std::filesystem::remove_all(path); }
  [[nodiscard]] std::string file(const std::string &n) const { return (path / n).string(); }
  [[nodiscard]] std::string read(const std::string &n) const {
    std::ifstream in(path / n);
    return {std::istreambuf_iterator<char>(in), {}};
  }
};

} // namespace

TEST(Logger, EveryKindOfArgument) {
  const Sink sink;
  Logger log({.write = sink, .level = LogLevel::Trace});
  std::vector<std::string> expected;
  const auto same = [&]<typename... A>(std::format_string<const A &...> f, const A &...a) {
    log.info(f, a...);
    expected.push_back(std::vformat(f.get(), std::make_format_args(a...)));
  };
  std::string gone(300, 'g');
  const std::string_view part = "partly";
  const char *pointer = "pointer";
  const char array[] = "array";
  int x = 5;
  same("nothing");
  same("{{}} {}", 1);
  same("{} {} {} {}", true, 'c', -7, 7U);
  same("{:>8}|{:<8}|{:^8}|{:08.3f}|{:#x}", 1, 2, 3, 3.14159, 255);
  same("{2} {0} {1}", 1, 2.5, 'x');
  same("{:{}}", 5, 10);
  same("{} {} {} {}", static_cast<signed char>(-1), short{3}, 1LL << 60U, ~0ULL);
  same("{} {}", 1.5F, 1e300);
  same("{} {} {} {} {}", gone, part.substr(0, 4), pointer, array, "literal");
  same("[{:>10}] [{:.2}]", std::string("right"), "cut");
  same("{}", std::string());
  same("{}", static_cast<const void *>(&x));
  same("{} {}", 250ms, 3s);
  same("{:%Y-%m-%d}", std::chrono::sys_days(std::chrono::year(2026) / 1 / 31));
  same("{:.2f} and {}", Money{1234}, 1);
  same("{} and {}", Person{"Kim"}, std::string("others"));
  for (const double d : {0.0, -0.0, 1.5, 0.125, 2.675, 1e16, 1e15, 123456.789, 1e-5, 1e-4, 1e308, 5e-324, -1.0 / 3, 1.0 / 0.0, -1.0 / 0.0}) {
    same("{} {:.0f} {:.1f} {:.2f} {:.9f}", d, d, d, d, d);
    same("{} {:.3f}", static_cast<float>(d), static_cast<float>(d));
  }
  same("{} {}", INT64_MIN, UINT64_MAX);
  same("{0} {0}", 1);
  same("only {}", 1, 2);
  same("}}{}{{", 'c');
  same("{}{{{}}}", 1, "x");
  same("{:}", 7);
  gone.assign(300, '!'); // the logger has a copy
  log.flush();
  EXPECT_EQ(sink.messages(), expected);
  log.info("{}", static_cast<const char *>(nullptr));
  log.flush();
  EXPECT_EQ(sink.messages().back(), "(null)");
}

TEST(Logger, LinesAndLevels) {
  const Sink sink;
  Logger log({.write = sink});
  log.debug("not this");
  EXPECT_FALSE(log.enabled(LogLevel::Debug));
  log.info("one");
  log.set_level(LogLevel::Error);
  log.warn("nor this");
  log.error("two");
  log.set_level(LogLevel::Trace);
  log.trace("three\nof \x01 lines \xff");
  log.fatal("{}", "four"); // is written when it returns
  const auto lines = sink.lines();
  ASSERT_EQ(lines.size(), 4U);
  const std::regex form(R"(\d{4}-\d\d-\d\dT\d\d:\d\d:\d\d\.\d{6}Z (INFO |ERROR|TRACE|FATAL) \[\d+\] .*)");
  for (const auto &l : lines) EXPECT_TRUE(std::regex_match(l, form)) << l;
  EXPECT_EQ(sink.messages(), (std::vector<std::string>{"one", "two", R"(three\x0aof \x01 lines \xff)", "four"}));
}

TEST(Logger, Json) {
  const Sink sink;
  Logger log({.write = sink, .format = LogFormat::Json});
  log.warn("say \"{}\"\n", "hi\\");
  log.flush();
  const std::regex form(R"re(\{"ts":"[^"]+Z","level":"WARN","thread":\d+,"msg":"say \\"hi\\\\\\"\\u000a"\}\n)re");
  EXPECT_TRUE(std::regex_match(sink.text(), form)) << sink.text();
}

TEST(Logger, TimesAreRight) {
  const Sink sink;
  Logger log({.write = sink});
  std::vector<std::chrono::system_clock::time_point> times;
  for (int i = 0; i < 20; ++i) {
    times.push_back(std::chrono::system_clock::now());
    log.info("{}", i);
    std::this_thread::sleep_for(1500us);
  }
  log.flush();
  const auto lines = sink.lines();
  ASSERT_EQ(lines.size(), 20U);
  for (size_t i = 0; i < lines.size(); ++i) {
    std::string before;
    detail::Timestamps().append(before, times[i] - 200us, 6);
    std::string after;
    detail::Timestamps().append(after, times[i] + 50ms, 6); // this thread may have been interrupted
    EXPECT_GE(lines[i], before);
    EXPECT_LE(lines[i], after);
  }
}

TEST(Logger, FormatterThatThrows) {
  const Sink sink;
  Logger log({.write = sink});
  log.info("a {}", Throws{});
  log.info("{:{}}", 1, -5);
  log.info("goes on");
  log.flush();
  const auto m = sink.messages();
  ASSERT_EQ(m.size(), 3U);
  EXPECT_EQ(m[0], "cannot format \"a {}\": no way");
  EXPECT_TRUE(m[1].starts_with("cannot format \"{:{}}\": ")) << m[1];
  EXPECT_EQ(m[2], "goes on");
}

TEST(Logger, ManyThreadsInOrder) {
  const Sink sink;
  constexpr int kThreads = 8;
  constexpr int kEach = 5000;
  {
    Logger log({.write = sink, .bytes_per_thread = 1 << 14U, .wait_if_full = true});
    std::vector<std::jthread> threads;
    for (int t = 0; t < kThreads; ++t)
      threads.emplace_back([&, t] {
        for (int i = 0; i < kEach; ++i) log.info("{} {} {}", t, i, std::string(static_cast<size_t>(i * 7 % 200), 'x'));
      });
    threads.clear();
    EXPECT_EQ(log.dropped(), 0U);
  } // its end writes the rest
  std::map<int, int> next;
  std::map<int, std::string> before; // for each thread
  std::string last;
  int late = 0;
  for (const auto &l : sink.lines()) {
    const std::string time = l.substr(0, 27);
    if (time < last) ++late; // of a thread that lost its CPU while it handed the message over
    last = time;
    std::istringstream in(l.substr(l.find("] ") + 2));
    int t = 0;
    int i = 0;
    std::string x;
    in >> t >> i >> x;
    EXPECT_GE(time, before[t]);
    before[t] = time;
    ASSERT_EQ(next[t]++, i);
    ASSERT_EQ(x.size(), static_cast<size_t>(i * 7 % 200));
  }
  for (int t = 0; t < kThreads; ++t) EXPECT_EQ(next[t], kEach);
  EXPECT_LT(late, kThreads * kEach / 100);
}

TEST(Logger, FullRingsAreCounted) {
  const Sink sink;
  std::mutex blocked;
  constexpr int kN = 20000;
  uint64_t dropped = 0;
  {
    std::unique_lock lock(blocked);
    Logger log({.write = [&](std::string_view t) {
                  { const std::lock_guard wait(blocked); }
                  sink(t);
                },
                .bytes_per_thread = 4096});
    std::jthread([&] {
      for (int i = 0; i < kN; ++i) log.info("{}", i);
    }).join();
    dropped = log.dropped();
    EXPECT_GT(dropped, 0U);
    lock.unlock();
    log.flush();
    log.flush();
    EXPECT_EQ(log.dropped(), dropped); // also when the thread is gone
  }
  uint64_t written = 0;
  uint64_t said = 0;
  int before = -1;
  for (const auto &m : sink.messages()) {
    if (m.ends_with(" messages dropped")) {
      said += std::stoul(m);
    } else {
      ++written;
      EXPECT_GT(std::stoi(m), before);
      before = std::stoi(m);
    }
  }
  EXPECT_EQ(said, dropped);
  EXPECT_EQ(written + dropped, static_cast<uint64_t>(kN));
}

// Every size, so that each way to the end of the ring comes.
TEST(Logger, EverySize) {
  const Sink sink;
  Logger log({.write = sink, .bytes_per_thread = 4096, .wait_if_full = true});
  std::vector<std::string> expected;
  std::mt19937 random(1);
  for (int i = 0; i < 20000; ++i) {
    const std::string a(random() % 600, 'a');
    const std::string b(random() % 40, 'b');
    log.info("{}{}{}", a, i, b);
    expected.push_back(a.substr(0, 4096 / 8) + std::to_string(i) + b);
  }
  log.flush();
  EXPECT_EQ(sink.messages(), expected);
}

TEST(Logger, SeveralLoggersAndThreadsThatEnd) {
  for (int round = 0; round < 50; ++round) {
    const Sink a;
    const Sink b;
    auto one = std::make_unique<Logger>(Logger::Options{.write = a, .bytes_per_thread = 4096});
    Logger two({.write = b, .bytes_per_thread = 4096});
    for (int t = 0; t < 4; ++t)
      std::jthread([&] {
        one->prepare_thread();
        for (int i = 0; i < 10; ++i) {
          one->info("{}", i);
          two.info("{}", -i);
        }
      }).join();
    one->info("here");
    one.reset();
    two.info("still");
    two.flush();
    EXPECT_EQ(a.lines().size(), 41U);
    EXPECT_EQ(b.lines().size(), 41U);
    EXPECT_EQ(b.messages().back(), "still");
  }
}

TEST(Logger, FlushFromManyThreads) {
  const Sink sink;
  Logger log({.write = sink, .interval = 100ms});
  std::vector<std::jthread> threads;
  for (int t = 0; t < 4; ++t)
    threads.emplace_back([&, t] {
      for (int i = 0; i < 50; ++i) {
        const std::string mine = std::to_string(t) + "." + std::to_string(i) + ".";
        log.info("{}", mine);
        log.flush();
        EXPECT_NE(sink.text().find("] " + mine), std::string::npos);
      }
    });
}

TEST(RotatingFile, KeepsSoMany) {
  const Folder folder;
  {
    Logger log({.write = RotatingFile(folder.file("a.log"), 2000, 2), .interval = 50us});
    for (int i = 0; i < 300; ++i) {
      log.info("{} {}", i, std::string(60, '.'));
      if (i % 3 == 0) log.flush();
    }
  }
  EXPECT_FALSE(std::filesystem::exists(folder.file("a.log.3")));
  const std::string all = folder.read("a.log.2") + folder.read("a.log.1") + folder.read("a.log");
  for (const char *n : {"a.log", "a.log.1", "a.log.2"}) {
    EXPECT_LE(std::filesystem::file_size(folder.file(n)), 2000U) << n;
    EXPECT_GT(std::filesystem::file_size(folder.file(n)), 0U) << n;
  }
  EXPECT_NE(all.find(" 299 ."), std::string::npos);
  EXPECT_NE(all.find(" 280 ."), std::string::npos);

  RotatingFile again(folder.file("a.log"), 1 << 20U, 0); // goes on where it was
  again("more\n");
  EXPECT_TRUE(folder.read("a.log").ends_with("more\n"));
  EXPECT_NE(folder.read("a.log").find(" 299 ."), std::string::npos);

  RotatingFile none(folder.file("b.log"), 10, 0);
  none("12345678\n");
  none("abcdefgh\n");
  EXPECT_EQ(folder.read("b.log"), "abcdefgh\n");

  RotatingFile nowhere(folder.file("no/such/c.log"), 10, 1);
  EXPECT_FALSE(nowhere.is_open());
  nowhere("lost\n");
  std::filesystem::create_directories(folder.path / "no/such");
  nowhere("there\n");
  EXPECT_EQ(folder.read("no/such/c.log"), "there\n");
}
