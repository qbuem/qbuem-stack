// A server and a client that go on for hours. tool/soak.py starts them, kills some of them again and again, and judges what
// they print. No test for CTest.
//
//   qbuem_soak server NAME TCP-PORT HTTP-PORT
//   qbuem_soak client NAME TCP-PORT HTTP-PORT
//
// Every few seconds each writes a line of JSON: what went well since the last one, what did not, how long it took, and what the
// process has of the system. "wrong" is an answer that is not right, or something out of order. There must never be one.

#include <qbuem/http/fetch.hpp>
#include <qbuem/msg.hpp>
#include <qbuem/pipeline/static_pipeline.hpp>
#include <qbuem/qbuem_stack.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <map>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

#if defined(__APPLE__)
#  include <malloc/malloc.h>
#elif defined(__GLIBC__)
#  include <malloc.h>
#endif

using namespace qbuem;
using namespace std::chrono_literals;

namespace soak {
struct Sum {
  int64_t n = 0;
  std::string text;
};
struct Add {
  using Answer = Sum;
  int64_t a = 0, b = 0;
  std::string text;
};
struct Turn { // each byte the other way round
  using Answer = Blob;
  Blob bytes;
};
struct Slow { // longer than some of those who ask want to wait
  using Answer = int64_t;
  int64_t ms = 0;
};
struct Note {
  int64_t n = 0;
};
using Api = Protocol<Add, Turn, Slow, Note>;
} // namespace soak

namespace {

constexpr auto kEvery = 5s;
std::atomic<bool> g_stop{false};
std::atomic<uint64_t> g_wrong{0};

void wrong(const char *what) {
  ++g_wrong;
  std::fprintf(stderr, "WRONG: %s\n", what);
}

/// Bytes that the program has from malloc() and not given back. 0 if nobody knows.
size_t heap() {
#if defined(__APPLE__)
  malloc_statistics_t s{};
  malloc_zone_statistics(nullptr, &s);
  return s.size_in_use;
#elif defined(__GLIBC__)
  const auto m = ::mallinfo2();
  return m.uordblks + m.hblkhd;
#else
  return 0;
#endif
}
int files() {
  int n = 0;
  for (int fd = 0; fd < 4096; ++fd) n += ::fcntl(fd, F_GETFD) >= 0 ? 1 : 0;
  return n;
}

/// What came of one way to ask. For one thread.
struct Way {
  uint64_t ok = 0;
  std::map<std::string, uint64_t> errors;
  std::vector<uint32_t> us;

  void took(std::chrono::steady_clock::time_point since) {
    ++ok;
    us.push_back(static_cast<uint32_t>((std::chrono::steady_clock::now() - since) / 1us));
  }
  std::string json() {
    std::ranges::sort(us);
    const auto at = [this](double q) { return us.empty() ? 0U : us[static_cast<size_t>(q * static_cast<double>(us.size() - 1))]; };
    std::string s = "{\"ok\":" + std::to_string(ok) + ",\"p50\":" + std::to_string(at(0.5)) + ",\"p99\":" + std::to_string(at(0.99)) +
                    ",\"most\":" + std::to_string(at(1)) + ",\"errors\":{";
    for (const auto &[what, n] : errors) s += (s.back() == '{' ? "\"" : ",\"") + what + "\":" + std::to_string(n);
    ok = 0;
    errors.clear();
    us.clear();
    return s + "}}";
  }
};

void report(const std::string &ways) {
  std::printf("{\"wrong\":%llu,\"heap\":%zu,\"files\":%d,\"ways\":{%s}}\n", static_cast<unsigned long long>(g_wrong.load()), heap(), files(), ways.c_str());
  std::fflush(stdout);
}

// ─── The server ──────────────────────────────────────────────────────────────

struct Module {
  static Task<Result<soak::Sum>> on(soak::Add &m) {
    if (m.a % 7 == 0) co_await sleep(200us);
    co_return soak::Sum{m.a + m.b, std::string(m.text.rbegin(), m.text.rend())};
  }
  Result<Blob> on(soak::Turn &m) {
    return pool.make(m.bytes.size(), [&m](std::span<std::byte> to) {
      std::ranges::transform(m.bytes.bytes(), to.begin(), [](std::byte b) { return ~b; });
    });
  }
  static Task<int64_t> on(soak::Slow &m) {
    co_await sleep(std::chrono::milliseconds(m.ms));
    co_return m.ms;
  }
  void on(soak::Note & /*m*/) { ++notes; }
  BlobPool pool;
  uint64_t notes = 0;
};

Task<void> feed(StaticPipeline<int64_t, int64_t> &p) {
  for (int64_t n = 0; !g_stop; ++n) {
    if (!co_await p.push(n)) co_return;
    if (n % 100 == 99) co_await sleep(1ms); // some CPU is to be left
  }
}
Task<void> drink(StaticPipeline<int64_t, int64_t> &p, Way &way) {
  int64_t next = 0;
  while (auto r = co_await p.output()->recv()) {
    if (r->value != next * 3 + 1) wrong("the pipeline: something is missing or out of order");
    ++next;
    ++way.ok;
  }
}

int server(const std::string &name, const std::string &tcp, int http) {
  Module module;
  Inbox<soak::Api> box(256);
  std::vector<Door> doors;
  for (const std::string &where : {"shm:" + name, "unix:/tmp/" + name, "tcp:127.0.0.1:" + tcp}) {
    auto d = Door::listen(where);
    if (!d) {
      std::fprintf(stderr, "%s: %s\n", where.c_str(), d.error().message().c_str());
      return 3;
    }
    d->open("soak", box.address());
    doors.push_back(std::move(*d));
  }
  Dispatcher threads(2);
  auto pipeline = PipelineBuilder<int64_t>()
                      .add<int64_t>([](int64_t n) { return n * 3; }, {.min_workers = 3, .max_workers = 3, .keep_order = true})
                      .add<int64_t>([](int64_t n) -> Task<Result<int64_t>> {
                        if (n % 1000 == 0) co_await sleep(50us);
                        co_return n + 1;
                      }, {.min_workers = 2, .max_workers = 2, .keep_order = true})
                      .build();
  Way through; // on thread 1
  threads.spawn_on(0, box.serve(module, 8));
  for (Door &d : doors) threads.spawn_on(0, d.serve());
  (void)pipeline.start(threads);
  threads.spawn_on(1, drink(pipeline, through));
  threads.spawn_on(1, feed(pipeline));
  threads.spawn_on(1, [](Way &way) -> Task<void> {
    while (!g_stop) {
      for (int i = 0; i < kEvery / 100ms && !g_stop; ++i) co_await sleep(100ms);
      report("\"pipeline\":" + way.json());
    }
  }(through));

  App app(1);
  app.set_signal_handling(false);
  app.get("/add/:a", AsyncHandler([to = box.address()](const Request &q, Response &r) -> Task<void> {
            const auto a = std::strtoll(std::string(q.param("a")).c_str(), nullptr, 10);
            const auto s = co_await to.ask(soak::Add{a, 5, "web"}, 5s);
            if (s) r.body(std::to_string(s->n) + s->text);
            else r.status(503).body(s.error().message());
          }));
  std::thread web([&] {
    if (const auto r = app.listen(http); !r) {
      std::fprintf(stderr, "http: %s\n", r.error().message().c_str());
      std::_Exit(3);
    }
  });
  std::thread end([&] {
    while (!g_stop) std::this_thread::sleep_for(20ms);
    app.stop();
    web.join();
    for (Door &d : doors) d.close();
    box.close();
    threads.spawn_on(1, pipeline.drain());
    if (const size_t left = threads.drain(10s); left != 0) {
      std::fprintf(stderr, "%zu coroutines do not end\n", left);
      std::_Exit(4);
    }
    threads.stop();
  });
  threads.run();
  end.join();
  return g_wrong == 0 ? 0 : 5;
}

// ─── The client ──────────────────────────────────────────────────────────────

bool is_right(const Blob &b, size_t size, std::byte first) {
  return b.size() == size && std::ranges::all_of(b.bytes(), [first](std::byte x) { return x == static_cast<std::byte>(~first); });
}

Task<void> ask(Address<soak::Api> to, Way &way, int64_t seed) {
  for (int64_t n = seed; !g_stop; n += 10) {
    const auto begun = std::chrono::steady_clock::now();
    std::error_code error;
    if (n % 40 == seed) {
      const size_t size = 1000 + static_cast<size_t>(n * 7919 % 300'000);
      const auto first = static_cast<std::byte>(n);
      const auto r = co_await to.ask(soak::Turn{Blob(std::vector<std::byte>(size, first))}, 5s);
      if (!r) error = r.error();
      else if (!is_right(*r, size, first)) wrong("a blob");
    } else if (n % 1000 == seed + 10) { // given up before the answer comes
      const auto r = co_await to.ask(soak::Slow{30}, 5ms);
      if (r && std::chrono::steady_clock::now() - begun < 29ms) wrong("an answer that nobody can have yet");
      else if (!r && r.error() != std::errc::timed_out) error = r.error(); // later there may be one, if this process stood still
      (void)co_await to.send(soak::Note{n}, 1s);
    } else {
      const std::string text = "from " + std::to_string(n);
      const auto r = co_await to.ask(soak::Add{n, 1, text}, 5s);
      if (!r) error = r.error();
      else if (r->n != n + 1 || r->text != std::string(text.rbegin(), text.rend())) wrong("a sum");
    }
    if (error) ++way.errors[error.message()];
    else way.took(begun);
    co_await sleep(error ? 20ms : 1ms);
  }
}

Task<void> fetch(FetchClient &web, std::string url, Way &way, int64_t seed) {
  for (int64_t n = seed; !g_stop; ++n) {
    const auto begun = std::chrono::steady_clock::now();
    const auto r = co_await web.request(url + std::to_string(n)).timeout(5s).send();
    if (!r) ++way.errors[r.error().message()];
    else if (r->status() != 200) ++way.errors["status " + std::to_string(r->status())];
    else if (r->body() != std::to_string(n + 5) + "bew") wrong("a response");
    else way.took(begun);
    co_await sleep(r ? 1ms : 20ms);
  }
}

int client(const std::string &name, const std::string &tcp, const std::string &http) {
  Dispatcher thread(1);
  const std::array<std::pair<std::string, std::string>, 3> places{{{"shm", "shm:" + name}, {"unix", "unix:/tmp/" + name}, {"tcp", "tcp:127.0.0.1:" + tcp}}};
  std::vector<Link> links;
  std::array<Way, 4> ways;
  FetchClient web;
  for (size_t i = 0; i < places.size(); ++i) {
    links.push_back(*Link::to(places[i].second));
    const auto to = links.back().address<soak::Api>("soak");
    thread.spawn_on(0, links.back().run());
    for (int64_t k = 0; k < 4; ++k) thread.spawn_on(0, ask(to, ways[i], k));
  }
  for (int64_t k = 0; k < 2; ++k) thread.spawn_on(0, fetch(web, "http://127.0.0.1:" + http + "/add/", ways[3], k * 1'000'000));
  thread.spawn_on(0, [](auto &where, auto &all) -> Task<void> {
    while (!g_stop) {
      for (int i = 0; i < kEvery / 100ms && !g_stop; ++i) co_await sleep(100ms);
      std::string s;
      for (size_t i = 0; i < 4; ++i) s += (i > 0 ? ",\"" : "\"") + (i < 3 ? where[i].first : std::string("http")) + "\":" + all[i].json();
      report(s);
    }
  }(places, ways));
  std::thread end([&] {
    while (!g_stop) std::this_thread::sleep_for(20ms);
    std::this_thread::sleep_for(200ms); // the last questions
    for (Link &l : links) l.close();
    if (const size_t left = thread.drain(10s); left != 0) {
      std::fprintf(stderr, "%zu coroutines do not end\n", left);
      std::_Exit(4);
    }
    thread.stop();
  });
  thread.run();
  end.join();
  return g_wrong == 0 ? 0 : 5;
}

} // namespace

int main(int argc, char **argv) {
  if (argc != 5) {
    std::fprintf(stderr, "%s server|client NAME TCP-PORT HTTP-PORT\n", argv[0]);
    return 2;
  }
  for (const int s : {SIGTERM, SIGINT}) std::signal(s, [](int) { g_stop = true; });
  if (std::string(argv[1]) == "server") return server(argv[2], argv[3], std::atoi(argv[4]));
  return client(argv[2], argv[3], argv[4]);
}
