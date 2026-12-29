// AsyncLogger, TraceLogger, and the queue below them.

#include "test.hpp"

#include <qbuem/core/async_logger.hpp>
#include <qbuem/core/logger.hpp>
#include <qbuem/qbuem_stack.hpp>
#include <qbuem/tracing/trace_logger.hpp>

#include <array>
#include <atomic>
#include <cstdio>
#include <format>
#include <memory>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include <csignal>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

using namespace qbuem;
using namespace std::chrono_literals;

namespace {

// GCC's AddressSanitizer looks for room for each stack frame one by one: a call takes microseconds then.
#ifdef __SANITIZE_ADDRESS__
constexpr int kFewer = 10;
#else
constexpr int kFewer = 1;
#endif


struct Output {
  std::FILE *file = std::tmpfile();
  ~Output() { std::fclose(file); }
  [[nodiscard]] std::string text() const {
    std::string s;
    std::rewind(file);
    for (int c = 0; (c = std::fgetc(file)) != EOF;) s += static_cast<char>(c);
    return s;
  }
  [[nodiscard]] std::vector<std::string> lines() const {
    std::vector<std::string> out;
    std::string s = text();
    for (size_t at = 0; at < s.size();) {
      const size_t end = s.find('\n', at);
      out.push_back(s.substr(at, end - at));
      if (end == std::string::npos) break;
      at = end + 1;
    }
    return out;
  }
};

/// Reads what append_json() has written. Fails if it is not the inside of a JSON string.
std::string unescape(std::string_view s) {
  std::string out;
  for (size_t i = 0; i < s.size(); ++i) {
    EXPECT_GE(static_cast<unsigned char>(s[i]), 0x20);
    EXPECT_NE(s[i], '"');
    if (s[i] != '\\') {
      out += s[i];
    } else if (s.at(i + 1) == 'u') {
      out += static_cast<char>(std::stoi(std::string(s.substr(i + 2, 4)), nullptr, 16));
      i += 5;
    } else {
      out += s[++i];
      EXPECT_TRUE(s[i] == '"' || s[i] == '\\');
    }
  }
  return out;
}

TEST(LogText, Json) {
  std::mt19937 rng(1);
  for (int round = 0; round < 20'000 / kFewer; ++round) {
    std::string in(rng() % 30, ' ');
    for (char &c : in) c = static_cast<char>(rng() % (round % 2 == 0 ? 128 : 256));
    std::string out;
    detail::append_json(out, in);
    EXPECT_TRUE(detail::valid_utf8(out));
    if (detail::valid_utf8(in)) { EXPECT_EQ(unescape(out), in); }
    std::string line;
    detail::append_line(line, in);
    EXPECT_TRUE(detail::valid_utf8(line));
    for (const char c : line) EXPECT_GE(static_cast<unsigned char>(c), 0x20);
  }
  std::string out;
  detail::append_json(out, "안녕 \"x\"\n");
  EXPECT_EQ(out, R"(안녕 \"x\"\u000a)");
}

/// The plain way to do it.
std::string one_by_one(std::string_view in, bool json) {
  const bool utf8 = detail::valid_utf8(in);
  std::string out;
  for (const char ch : in) {
    const auto c = static_cast<unsigned char>(ch);
    if (json && (c == '"' || c == '\\')) out += std::string("\\") + ch;
    else if (c < 0x20 || c == 0x7F || (c >= 0x80 && !utf8)) {
      if (json) out += c < 0x80 ? std::format("\\u{:04x}", c) : "\xEF\xBF\xBD";
      else out += std::format("\\x{:02x}", c);
    } else {
      out += ch;
    }
  }
  return out;
}

TEST(LogText, RunsAreCopiedAsOneByOne) {
  std::mt19937 rng(2);
  const std::array<std::string_view, 9> pieces{"plain words", "\"", "\\", "\n", "\x7f", "é", "\xff", "한글", ""};
  for (int round = 0; round < 20'000 / kFewer; ++round) {
    std::string in;
    for (size_t n = rng() % 8; n-- > 0;) in += pieces[rng() % pieces.size()];
    std::string json = "before ";
    detail::append_json(json, in);
    EXPECT_EQ(json, "before " + one_by_one(in, true));
    std::string line = "before ";
    detail::append_line(line, in);
    EXPECT_EQ(line, "before " + one_by_one(in, false));
  }
}

TEST(LogText, Timestamps) {
  detail::Timestamps t;
  std::string s;
  using namespace std::chrono;
  const system_clock::time_point at{duration_cast<system_clock::duration>(1'767'225'599s + 1'002'003us)};
  t.append(s, at, 6);
  EXPECT_EQ(s, "2026-01-01T00:00:00.002003Z");
  s.clear();
  t.append(s, at + 1ms, 3);
  EXPECT_EQ(s, "2026-01-01T00:00:00.003Z");
  s.clear();
  t.append(s, at - 1h, 3);
  EXPECT_EQ(s, "2025-12-31T23:00:00.002Z");
}

TEST(AsyncLogger, Lines) {
  const Output text;
  const Output json;
  {
    AsyncLogger a(8, text.file);
    AsyncLogger b(8, json.file, LogFormat::Json);
    for (AsyncLogger *l : {&a, &b}) {
      l->log("GET", "/before-start", 200, 5);
      l->start();
      l->start();
      l->log("PROPFIND", "/a\"b\n[fake] line", 404, -1);
      l->log({.method = "GET", .path = "/x", .status = 200, .duration_us = 7, .remote_addr = "::1", .request_id = {}, .trace_id = "t\\"});
      l->stop();
      l->log("GET", "/after-stop", 200, 5);
    }
  }
  const auto t = text.lines();
  ASSERT_EQ(t.size(), 4U);
  EXPECT_TRUE(t[0].ends_with("Z] GET /before-start 200 5µs"));
  EXPECT_TRUE(t[1].ends_with("Z] PROPFIND /a\"b\\x0a[fake] line 404 -1µs")) << t[1];
  EXPECT_TRUE(t[2].ends_with("Z] GET /x 200 7µs ::1 t\\"));
  EXPECT_TRUE(t[3].ends_with("/after-stop 200 5µs"));
  const auto j = json.lines();
  ASSERT_EQ(j.size(), 4U);
  EXPECT_TRUE(j[0].starts_with(R"({"ts":"20)"));
  EXPECT_TRUE(j[1].ends_with(R"(Z","method":"PROPFIND","path":"/a\"b\u000a[fake] line","status":404,"duration_us":-1})")) << j[1];
  EXPECT_TRUE(j[2].ends_with(R"("status":200,"duration_us":7,"remote_addr":"::1","trace_id":"t\\"})")) << j[2];
}

TEST(AsyncLogger, LongTexts) {
  const Output out;
  std::mt19937 rng(2);
  std::vector<size_t> ids;
  {
    AsyncLogger l(4096, out.file);
    for (int i = 0; i < 2000; ++i) {
      const std::string path(rng() % 1000, 'p');
      const std::string id(rng() % (i % 2 == 0 ? 40 : 100'000), 'i');
      ids.push_back(id.size());
      l.log({.method = "GET", .path = path, .status = 1, .duration_us = 1, .remote_addr = "1.2.3.4", .request_id = id, .trace_id = id});
    }
  }
  const auto lines = out.lines();
  ASSERT_EQ(lines.size(), 2000U);
  for (size_t i = 0; i < lines.size(); ++i) {
    EXPECT_NE(lines[i].find(" 1 1µs 1.2.3.4"), std::string::npos);
    if (ids[i] > 0 && ids[i] <= 40) EXPECT_TRUE(lines[i].ends_with(" " + std::string(ids[i], 'i') + " " + std::string(ids[i], 'i')));
  }
}

TEST(AsyncLogger, NothingIsLostWithoutBeingCounted) {
  const Output out;
  constexpr int kEach = 20'000;
  uint64_t dropped = 0;
  {
    AsyncLogger l(1000, out.file);
    l.start();
    {
      std::vector<std::jthread> threads;
      for (int t = 0; t < 4; ++t)
        threads.emplace_back([&, t] {
          const std::string path = "/" + std::to_string(t);
          for (int i = 0; i < kEach; ++i) l.log("GET", path, t, i);
        });
    }
    l.stop();
    dropped = l.dropped();
  }
  std::vector<int> last(4, -1);
  uint64_t seen = 0;
  uint64_t told = 0;
  for (const auto &line : out.lines()) {
    int thread = 0;
    int status = 0;
    int n = 0;
    unsigned long long d = 0;
    if (std::sscanf(line.c_str(), "(%llu records dropped)", &d) == 1) {
      told += d;
      continue;
    }
    ASSERT_EQ(std::sscanf(line.c_str(), "[%*[^]]] GET /%d %d %d", &thread, &status, &n), 3) << line;
    EXPECT_EQ(thread, status);
    EXPECT_GT(n, last.at(static_cast<size_t>(thread))) << "in order";
    last[static_cast<size_t>(thread)] = n;
    ++seen;
  }
  EXPECT_EQ(seen + dropped, 4U * kEach);
  EXPECT_EQ(told, dropped);
}

// The thread sleeps after some time without records. It has to notice the next one.
TEST(BackgroundQueue, WakesUp) {
  std::atomic<int> seen{0};
  std::atomic<int> batches{0};
  detail::BackgroundQueue<int> q(5);
  EXPECT_EQ(q.capacity(), 8U);
  q.start([&](const int &) { ++seen; }, [&] { ++batches; });
  for (int i = 0; i < 40; ++i) {
    std::this_thread::sleep_for(i % 2 == 0 ? 12ms : std::chrono::milliseconds(i));
    EXPECT_TRUE(q.push([&](int &v) { v = i; }));
    const auto end = std::chrono::steady_clock::now() + 5s;
    while (seen <= i && std::chrono::steady_clock::now() < end) std::this_thread::sleep_for(100us);
    ASSERT_EQ(seen, i + 1);
  }
  for (int i = 0; i < 5000 && batches < 40; ++i) std::this_thread::sleep_for(1ms); // it comes after the record
  EXPECT_EQ(batches, 40);
  std::this_thread::sleep_for(30ms);
  const auto begin = std::chrono::steady_clock::now();
  q.stop([] {});
  EXPECT_LT(std::chrono::steady_clock::now() - begin, 2s) << "it wakes up to end";
  for (int round = 0; round < 200; ++round) { // stop() at any moment
    detail::BackgroundQueue<int> r(2);
    r.start([](const int &) {}, [] {});
    if (round % 3 == 0) std::this_thread::sleep_for(std::chrono::milliseconds(round % 15));
  }
}

struct Collect final : tracing::ILogSink {
  std::vector<tracing::TraceLogRecord> records;
  int flushes = 0;
  void write(const tracing::TraceLogRecord &r) noexcept override { records.push_back(r); }
  void flush() noexcept override { ++flushes; }
};

struct NotToBeWritten {};
} // namespace
template <>
struct std::formatter<NotToBeWritten> : std::formatter<int> {
  static auto format(const NotToBeWritten & /*x*/, std::format_context &c) -> decltype(c.out()) { throw std::runtime_error("no"); }
};
namespace {

TEST(TraceLogger, NothingIsThrownAtTheCaller) {
  Collect sink;
  const auto ctx = tracing::TraceContext::generate();
  {
    tracing::TraceLogger l("s", &sink);
    l.start();
    l.warn(ctx, "careful");
    l.infof(ctx, "{}", NotToBeWritten{});
  }
  ASSERT_EQ(sink.records.size(), 2U);
  EXPECT_EQ(sink.records[0].level, tracing::LogLevel::Warn);
  EXPECT_EQ(sink.records[1].message(), "(a message that cannot be formatted)");
}

TEST(TraceLogger, KeepsTheTrace) {
  Collect sink;
  const auto ctx = tracing::TraceContext::generate();
  {
    tracing::TraceLogger l("a-service-with-a-long-name", &sink);
    l.start();
    l.debug(ctx, "not this");
    l.debugf(ctx, "nor {}", "this");
    l.info(ctx, "one");
    l.warnf(ctx, "{} and {}", 2, std::string(300, 'x'));
    l.error(ctx, std::string(256, 'y'));
    l.errorf(ctx, "{}", "");
  }
  ASSERT_EQ(sink.records.size(), 4U);
  EXPECT_GE(sink.flushes, 1);
  for (const auto &r : sink.records) EXPECT_EQ(r.context.to_traceparent(), ctx.to_traceparent());
  EXPECT_EQ(sink.records[0].message(), "one");
  EXPECT_STREQ(sink.records[0].service.data(), "a-service-with-");
  EXPECT_EQ(sink.records[1].message(), "2 and " + std::string(250, 'x'));
  EXPECT_EQ(sink.records[1].level, tracing::LogLevel::Warn);
  EXPECT_EQ(sink.records[2].message(), std::string(256, 'y'));
  EXPECT_EQ(sink.records[3].message(), "");
}

TEST(TraceLogger, ManyThreadsAndLines) {
  const Output out;
  tracing::StderrLogSink sink(out.file);
  const auto ctx = tracing::TraceContext::generate();
  {
    tracing::TraceLogger l("svc", &sink, tracing::LogLevel::Trace, 100'000);
    l.start();
    std::vector<std::jthread> threads;
    for (int t = 0; t < 4; ++t)
      threads.emplace_back([&, t] {
        for (int i = 0; i < 5000 / kFewer; ++i) l.logf(tracing::LogLevel::Trace, ctx, "{} {}\n", t, i);
      });
    threads.clear();
    EXPECT_EQ(l.dropped(), 0U);
  }
  const auto lines = out.lines();
  EXPECT_EQ(lines.size(), 20'000U / kFewer);
  std::vector<int> next(4, 0);
  for (const auto &line : lines) {
    const size_t at = line.find("Z] [TRACE] [" + ctx.to_traceparent() + "] [svc] ");
    ASSERT_NE(at, std::string::npos) << line;
    int t = 0;
    int i = 0;
    ASSERT_EQ(std::sscanf(line.c_str() + line.rfind(']') + 1, " %d %d\\x0a", &t, &i), 2) << line;
    EXPECT_EQ(i, next.at(static_cast<size_t>(t))++);
  }
}


// Every byte at every place: the way that takes eight at once must find the same as the one that takes one.
TEST(LogText, PlainText) {
  for (size_t size = 0; size < 20; ++size)
    for (size_t at = 0; at < std::max<size_t>(size, 1); ++at)
      for (int c = 0; c < 256; ++c) {
        std::string s(size, 'a');
        if (size != 0) s[at] = static_cast<char>(c);
        const bool plain = size == 0 || (c >= 0x20 && c < 0x7F);
        ASSERT_EQ(detail::all_plain<false>(s), plain) << size << ' ' << at << ' ' << c;
        ASSERT_EQ(detail::all_plain<true>(s), plain && (size == 0 || (c != '"' && c != '\\'))) << size << ' ' << at << ' ' << c;
      }
}

} // namespace

// Hours with a full disk, then there is room again. The old files have what led to it, so they have to stay.
TEST(RotatingFile, ADiskThatIsFull) {
  const std::string dir = std::filesystem::temp_directory_path() / ("qbuem-log-" + std::to_string(::getpid()));
  std::filesystem::create_directories(dir);
  const std::string path = dir + "/app.log";
  const auto load = [](const std::string &p) {
    std::ifstream f(p);
    return std::string(std::istreambuf_iterator<char>(f), {});
  };
  std::ofstream(path + ".1") << "what led to it\n";
  std::ofstream(path + ".2") << "and before that\n";
  const std::string line = std::string(98, 'x') + "\n";
  const pid_t child = ::fork();
  if (child == 0) {
    ::signal(SIGXFSZ, SIG_IGN);
    if (std::freopen("/dev/null", "w", stderr) == nullptr) ::_exit(2);
    rlimit most{.rlim_cur = 50'020, .rlim_max = 1'000'000};
    ::setrlimit(RLIMIT_FSIZE, &most);
    RotatingFile file(path, 100'000, 2);
    for (int i = 0; i < 20'000; ++i) file(line);
    most.rlim_cur = most.rlim_max;
    ::setrlimit(RLIMIT_FSIZE, &most);
    file("there is room again\n");
    file("and again\n");
    ::_exit(0);
  }
  int status = -1;
  ASSERT_EQ(::waitpid(child, &status, 0), child);
  EXPECT_EQ(status, 0);
  EXPECT_EQ(load(path + ".1"), "what led to it\n");
  EXPECT_EQ(load(path + ".2"), "and before that\n");
  const std::string now = load(path);
  EXPECT_TRUE(now.starts_with(line));
  EXPECT_TRUE(now.ends_with("\nthere is room again\nand again\n")) << now.substr(now.size() - std::min<size_t>(now.size(), 200));

  // Begun again after the machine went down in the middle of a line.
  std::ofstream(path) << "half a li";
  RotatingFile(path, 100'000, 2)("whole\n");
  EXPECT_EQ(load(path), "half a li\nwhole\n");
  // And the usual way.
  RotatingFile usual(path, 20, 2);
  usual("0123456789\n");
  EXPECT_EQ(load(path), "0123456789\n");
  EXPECT_EQ(load(path + ".1"), "half a li\nwhole\n");
  EXPECT_EQ(load(path + ".2"), "what led to it\n");
  std::filesystem::remove_all(dir);
}
