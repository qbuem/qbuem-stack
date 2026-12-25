#include "test.hpp"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <fcntl.h>
#include <iostream>
#include <mutex>
#include <unistd.h>

namespace testing {

namespace {

struct State {
  std::vector<Case> cases;
  std::vector<std::function<void()>> later;
  std::mutex lock; // of the output and `why_skipped`
  std::string why_skipped;
  std::string running;
  std::atomic<bool> failed{false};
  std::atomic<bool> fatal{false};
  std::atomic<bool> skip{false};
  int saved_stderr = -1;
  std::string captured; // the file
};

State &state() { // tests are added before main(), from several files
  static State s;
  return s;
}

std::vector<std::string> &traces() {
  thread_local std::vector<std::string> t;
  return t;
}

bool matches(std::string_view pattern, std::string_view text) {
  size_t p = 0;
  size_t star = std::string_view::npos;
  size_t from = 0;
  for (size_t t = 0; t < text.size();) {
    if (p < pattern.size() && pattern[p] == '*') {
      star = p++;
      from = t;
    } else if (p < pattern.size() && (pattern[p] == '?' || pattern[p] == text[t])) {
      ++p;
      ++t;
    } else if (star != std::string_view::npos) {
      p = star + 1;
      t = ++from;
    } else {
      return false;
    }
  }
  return pattern.find_first_not_of('*', p) == std::string_view::npos;
}

bool any_matches(std::string_view patterns, std::string_view text) {
  while (true) {
    const size_t colon = patterns.find(':');
    if (matches(patterns.substr(0, colon), text)) return true;
    if (colon == std::string_view::npos) return false;
    patterns.remove_prefix(colon + 1);
  }
}

bool wanted(std::string_view filter, std::string_view name) {
  const size_t minus = filter.find('-');
  const std::string_view yes = filter.substr(0, minus);
  return (yes.empty() || any_matches(yes, name)) && (minus == std::string_view::npos || !any_matches(filter.substr(minus + 1), name));
}

template <typename F>
void guarded(const char *where, F &&f) {
  std::string what;
  try {
    f();
    return;
  } catch (const std::exception &e) {
    what = e.what();
  } catch (...) {
    what = "something that is no std::exception";
  }
  Report{Kind::Fatal, state().running.c_str(), 0, "Exception in " + std::string(where) + ": " + what} = Message();
}

void expand() {
  for (const auto &f : std::exchange(state().later, {})) f();
}

} // namespace

struct Runner {
  static void one(const Case &c) {
    std::unique_ptr<Test> t;
    guarded("the constructor", [&] { t = c.make(); });
    if (t == nullptr) return;
    const State &s = state();
    if (!s.fatal && !s.skip) guarded("SetUp()", [&] { t->SetUp(); });
    if (!s.fatal && !s.skip) guarded("the test", [&] { t->TestBody(); });
    guarded("TearDown()", [&] { t->TearDown(); });
    guarded("the destructor", [&] { t.reset(); });
  }
};

void Report::operator=(const Message &more) const { // NOLINT(misc-unconventional-assign-operator)
  State &s = state();
  const std::string extra = more.text();
  const std::scoped_lock hold(s.lock);
  if (kind == Kind::Skip) {
    s.why_skipped = extra;
    s.skip = true;
    return;
  }
  std::cout << file << ':' << line << ": Failure\n" << text << '\n';
  if (!extra.empty()) std::cout << extra << '\n';
  for (const std::string &t : traces()) std::cout << "  in " << t << '\n';
  std::cout << std::flush;
  s.failed = true;
  if (kind == Kind::Fatal) s.fatal = true;
}

Verdict judge_bool(bool value, bool wanted, const char *text) {
  if (value == wanted) return {};
  return {false, std::string("Expected: ") + text + " is " + (wanted ? "true" : "false")};
}

Verdict judge_text(const char *a_text, const char *b_text, const char *a, const char *b, bool equal) {
  const bool same = a == nullptr || b == nullptr ? a == b : std::strcmp(a, b) == 0;
  return same == equal ? Verdict{} : wrong(a_text, equal ? "==" : "!=", b_text, a, b);
}

Verdict judge_near(const char *a_text, const char *b_text, double a, double b, double most) {
  if (a == b || std::abs(a - b) <= most) return {}; // the same infinity is near
  Verdict v = wrong(a_text, "is near", b_text, a, b);
  v.text += "\n  Apart: " + PrintToString(std::abs(a - b)) + ", at most " + PrintToString(most);
  return v;
}

Trace::Trace(const char *file, int line, const Message &text) { traces().push_back(std::string(file) + ':' + std::to_string(line) + ": " + text.text()); }
Trace::~Trace() { traces().pop_back(); }

bool Test::HasFatalFailure() noexcept { return state().fatal; }
void Test::note(const std::string &text) {
  const std::scoped_lock hold(state().lock);
  std::cout << "    " << text << '\n';
}

bool add(Case c) {
  state().cases.push_back(std::move(c));
  return true;
}
bool add_later(std::function<void()> f) {
  state().later.push_back(std::move(f));
  return true;
}

Outcome run(std::string_view filter) {
  using Clock = std::chrono::steady_clock;
  expand();
  State &s = state();
  std::vector<const Case *> chosen;
  for (const Case &c : s.cases)
    if (wanted(filter, c.suite + '.' + c.name)) chosen.push_back(&c);
  // Those of a suite together, in the order in which the suites came.
  std::vector<std::string_view> suites;
  for (const Case *c : chosen)
    if (std::ranges::find(suites, c->suite) == suites.end()) suites.push_back(c->suite);
  Outcome o;
  for (const std::string_view suite : suites) {
    const Case *last = nullptr;
    for (const Case *c : chosen) {
      if (c->suite != suite) continue;
      s.running = c->suite + '.' + c->name;
      s.failed = s.fatal = s.skip = false;
      std::cout << "[ RUN  ] " << s.running << std::endl;
      const auto start = Clock::now();
      if (last == nullptr) guarded("SetUpTestSuite()", c->begin);
      last = c;
      if (!s.fatal) Runner::one(*c);
      const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start).count();
      ++o.ran;
      if (s.failed) o.failed.push_back(s.running);
      else if (s.skip) o.skipped.push_back(s.running);
      std::cout << (s.failed ? "[FAILED] " : s.skip ? "[ SKIP ] " : "[  OK  ] ") << s.running << " (" << ms << " ms)";
      if (s.skip && !s.why_skipped.empty()) std::cout << ": " << s.why_skipped;
      std::cout << std::endl;
    }
    s.failed = false;
    s.running = std::string(suite);
    guarded("TearDownTestSuite()", last->end);
    if (s.failed) o.failed.push_back(s.running);
  }
  return o;
}

int run(int argc, char **argv) {
  const char *from_outside = std::getenv("TEST_FILTER"); // NOLINT(concurrency-mt-unsafe): there is one thread
  std::string filter = from_outside == nullptr ? "" : from_outside;
  bool list = false;
  int times = 1;
  for (int i = 1; i < argc; ++i) {
    const std::string_view a = argv[i];
    if (a.starts_with("--filter=")) filter = a.substr(9);
    else if (a.starts_with("--repeat=")) times = std::max(1, std::atoi(argv[i] + 9));
    else if (a == "--list") list = true;
    else {
      std::cerr << argv[0] << " [--list] [--filter=Suite.*:Other.Name-Suite.NotThis] [--repeat=N]\n";
      return 2;
    }
  }
  if (list) {
    expand();
    for (const Case &c : state().cases)
      if (wanted(filter, c.suite + '.' + c.name)) std::cout << c.suite << '.' << c.name << '\n';
    return 0;
  }
  bool good = true;
  for (int i = 0; i < times; ++i) {
    const Outcome o = run(filter);
    std::cout << '\n' << o.ran << " tests, " << o.failed.size() << " failed, " << o.skipped.size() << " skipped\n";
    for (const std::string &f : o.failed) std::cout << "[FAILED] " << f << '\n';
    if (o.ran == 0) std::cout << "No test has this name.\n"; // which must not look like success
    good = good && o.failed.empty() && o.ran != 0;
  }
  std::cout << std::flush;
  return good ? 0 : 1;
}

std::string current_test() {
  const std::string &r = state().running;
  return r.substr(r.find('.') + 1);
}

std::string TempDir() {
  const char *d = std::getenv("TMPDIR"); // NOLINT(concurrency-mt-unsafe): nobody changes it
  std::string s = d == nullptr || *d == 0 ? "/tmp" : d;
  return s.ends_with('/') ? s : s + '/';
}

void capture_stderr() {
  State &s = state();
  std::fflush(stderr);
  s.captured = TempDir() + "qbuem_stderr_XXXXXX";
  const int file = ::mkstemp(s.captured.data());
  if (file == -1) std::abort();
  s.saved_stderr = ::dup(STDERR_FILENO);
  ::dup2(file, STDERR_FILENO);
  ::close(file);
}

std::string captured_stderr() {
  State &s = state();
  std::fflush(stderr);
  ::dup2(s.saved_stderr, STDERR_FILENO);
  ::close(s.saved_stderr);
  std::string text;
  const int file = ::open(s.captured.c_str(), O_RDONLY | O_CLOEXEC);
  char part[4096];
  for (ssize_t n = 0; (n = ::read(file, part, sizeof part)) > 0;) text.append(part, static_cast<size_t>(n));
  ::close(file);
  ::unlink(s.captured.c_str());
  return text;
}

} // namespace testing
