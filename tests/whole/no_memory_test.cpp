// Memory runs out once, at each place in turn: the first allocation of a scenario fails, then the second and so on, in whatever
// thread it is made. Whatever happens then, three things have to be true:
//   it ends (nobody waits for something that will never come),
//   nothing is lost in silence (what did not arrive has been reported as an error),
//   and it does not last (the same thing works right afterwards).

#include "msg_link_test.hpp"
#include "silent.hpp"

#include <qbuem/buf/tiled_bitset.hpp>
#include <qbuem/core/cancel.hpp>
#include <qbuem/core/for_all.hpp>
#include <qbuem/core/offload_pool.hpp>
#include <qbuem/db/connection_pool.hpp>
#include <qbuem/http/fetch.hpp>
#include <qbuem/middleware/token_auth.hpp>
#include <qbuem/msg.hpp>
#include <qbuem/net/rudp_socket.hpp>
#include <qbuem/pipeline/batch_action.hpp>
#include <qbuem/pipeline/dynamic_pipeline.hpp>
#include <qbuem/pipeline/event_actions.hpp>
#include <qbuem/pipeline/message_bus.hpp>
#include <qbuem/pipeline/pipeline_graph.hpp>
#include <qbuem/pipeline/saga.hpp>
#include <qbuem/pipeline/service_registry.hpp>
#include <qbuem/pipeline/static_pipeline.hpp>
#include <qbuem/pipeline/windowed_action.hpp>
#include <qbuem/qbuem_stack.hpp>
#include <qbuem/shm/shm_broadcast.hpp>
#include <qbuem/shm/shm_call.hpp>
#include <qbuem/shm/shm_channel.hpp>

#include <arpa/inet.h>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <new>
#include <functional>
#include <numeric>
#include <fcntl.h>
#include <sys/socket.h>
#include <unistd.h>

using namespace link_test;

// ─── The allocation that fails ───────────────────────────────────────────────

namespace {
constinit std::atomic<long> g_made{0};       // since arm()
constinit std::atomic<long> g_fails{-1};     // which of them; -1: none
constinit std::atomic<bool> g_is_armed{false};

void *take(std::size_t n, std::size_t alignment) noexcept {
  if (g_is_armed.load(std::memory_order_relaxed) && g_made.fetch_add(1, std::memory_order_relaxed) == g_fails.load(std::memory_order_relaxed)) return nullptr;
  if (n == 0) n = 1;
  return alignment <= alignof(std::max_align_t) ? std::malloc(n) : std::aligned_alloc(alignment, (n + alignment - 1) / alignment * alignment);
}
void *take_or_throw(std::size_t n, std::size_t alignment) {
  if (void *p = take(n, alignment)) return p;
  throw std::bad_alloc();
}
void arm(long which) {
  g_made = 0;
  g_fails = which;
  g_is_armed = true;
}
} // namespace

// NOLINTBEGIN(misc-new-delete-overloads)
void *operator new(std::size_t n) { return take_or_throw(n, 0); }
void *operator new[](std::size_t n) { return take_or_throw(n, 0); }
void *operator new(std::size_t n, std::align_val_t a) { return take_or_throw(n, static_cast<std::size_t>(a)); }
void *operator new[](std::size_t n, std::align_val_t a) { return take_or_throw(n, static_cast<std::size_t>(a)); }
void *operator new(std::size_t n, const std::nothrow_t & /*t*/) noexcept { return take(n, 0); }
void *operator new[](std::size_t n, const std::nothrow_t & /*t*/) noexcept { return take(n, 0); }
void *operator new(std::size_t n, std::align_val_t a, const std::nothrow_t & /*t*/) noexcept { return take(n, static_cast<std::size_t>(a)); }
void *operator new[](std::size_t n, std::align_val_t a, const std::nothrow_t & /*t*/) noexcept { return take(n, static_cast<std::size_t>(a)); }
void operator delete(void *p) noexcept { std::free(p); }
void operator delete[](void *p) noexcept { std::free(p); }
void operator delete(void *p, std::size_t /*n*/) noexcept { std::free(p); }
void operator delete[](void *p, std::size_t /*n*/) noexcept { std::free(p); }
void operator delete(void *p, std::align_val_t /*a*/) noexcept { std::free(p); }
void operator delete[](void *p, std::align_val_t /*a*/) noexcept { std::free(p); }
void operator delete(void *p, std::size_t /*n*/, std::align_val_t /*a*/) noexcept { std::free(p); }
void operator delete[](void *p, std::size_t /*n*/, std::align_val_t /*a*/) noexcept { std::free(p); }
// NOLINTEND(misc-new-delete-overloads)

namespace {

constexpr auto kLimit = 20s; // for one round. None takes more than some milliseconds, but with a sanitizer on a busy machine
constexpr long kMostRounds = 300;

/// What nobody can catch is expected here, and would fill the screen.
struct Quiet {
  std::atomic<int> told{0};
  Quiet() {
    set_unhandled_exception_handler([this](const std::exception_ptr & /*e*/) { ++told; });
  }
  Quiet(const Quiet &) = delete;
  Quiet &operator=(const Quiet &) = delete;
  ~Quiet() { set_unhandled_exception_handler(nullptr); }
};

/// Ends the program, with the name of what hangs, if a round takes too long: nothing else could end it.
class Watch {
public:
  explicit Watch(const char *what) : what_(what) {}
  Watch(const Watch &) = delete;
  Watch &operator=(const Watch &) = delete;
  ~Watch() { over_ = true; }
  void round(long n) {
    n_ = n;
    begin_ = std::chrono::steady_clock::now().time_since_epoch().count();
  }

private:
  void look() const {
    while (!over_) {
      std::this_thread::sleep_for(20ms);
      const std::chrono::steady_clock::duration since(begin_);
      if (begin_ == 0 || std::chrono::steady_clock::now().time_since_epoch() - since < kLimit) continue;
      std::fprintf(stderr, "%s: hangs when allocation %ld fails\n", what_, n_.load());
      std::abort();
    }
  }
  const char *what_;
  std::atomic<long> n_{0};
  std::atomic<std::chrono::steady_clock::rep> begin_{0};
  std::atomic<bool> over_{false};
  std::jthread thread_{[this] { look(); }};
};

/// `once` is a coroutine that gives whether all went well. It may say no or throw when memory was short, but not when it was not.
/// What it returns has to be `Lost` if something has got lost without a word.
enum class End : uint8_t { Well, Failed, Lost };

template <typename F>
void at_every_place(const char *what, Loop &loop, F once) {
  const Quiet quiet;
  Watch watch(what);
  const auto round = [&](long which) {
    watch.round(which);
    End end = End::Failed;
    const auto begin = std::chrono::steady_clock::now();
    loop.run([&]() -> Task<void> {
      arm(which);
      try {
        end = co_await once();
      } catch (const std::bad_alloc &) { // it came to the one who asked, as it should
        end = End::Failed;
      }
      g_is_armed = false;
    });
    // All that is asked for here takes a moment. Who finds out by its limit that something is wrong has waited for nothing.
    EXPECT_LT(std::chrono::steady_clock::now() - begin, 7s) << what << ": waited for nothing when allocation " << which << " failed";
    return end;
  };
  for (const bool cold : {false, true}) {
    // Coroutines take the memory of those before them. Without that each of them is an allocation, too.
    if (cold) loop.run([]() -> Task<void> {
      qbuem::detail::ThreadRecycler::memory.end();
      co_return;
    });
    long places = 0;
    for (int i = 0; i < 3; ++i) { // so that the number is about the same every time
      ASSERT_TRUE(round(-1) == End::Well) << what << " without a failure";
      places = g_made;
    }
    const long step = places / kMostRounds + 1;
    long failed = 0;
    for (long n = 0; n < places; n += step) {
      const End end = round(n);
      failed += end != End::Well ? 1 : 0;
      ASSERT_FALSE(end == End::Lost) << what << ": something was lost in silence when allocation " << n << " failed";
      // If all went well the failure may have come after the last answer, such as in the next read. Then the next one hears of it.
      if (end == End::Well && round(-1) == End::Lost) FAIL() << what << ": something was lost in silence after allocation " << n << " had failed";
      ASSERT_TRUE(round(-1) == End::Well) << what << " after allocation " << n << " had failed";
    }
    std::printf("             %s: %ld allocations%s, tried every %ld., %ld were noticed\n", what, places, cold ? " with those of the coroutines" : "", step, failed);
  }
}

Task<Result<int>> twice(int x) {
  if (x % 4 == 0) co_await sleep(100us);
  co_return 2 * x;
}

/// Push `kItems` and count what comes out.
constexpr int kItems = 40;
struct Count {
  std::atomic<int> errors{0};
  ItemErrorFn counter() {
    return [this](std::error_code /*e*/, const Context & /*c*/) { ++errors; };
  }
};
template <typename P, typename Out>
Task<End> through(P &p, Out out, const Count &count) {
  int refused = 0;
  int came = 0;
  int sent = 0;
  for (; sent < kItems; ++sent) {
    while (out->try_recv()) ++came;
    if (!p.try_push(int{sent})) {
      ++refused;
    }
    if (sent % 8 == 0) co_await sleep(200us);
  }
  // The end comes only when somebody takes what is ready.
  TaskGroup end;
  bool short_of_memory = false;
  try {
    end.spawn([](P &pipe) -> Task<Result<void>> {
      try {
        co_await pipe.drain();
      } catch (const std::bad_alloc &) { // then not in good order
        pipe.stop();
        throw;
      }
      co_return Result<void>{};
    }(p));
  } catch (const std::bad_alloc &) {
    short_of_memory = true;
  }
  if (short_of_memory) {
    p.stop();
    co_return End::Failed;
  }
  while (co_await out->recv()) ++came;
  const auto r = co_await end.join();
  if (!r) co_return End::Failed;
  if (came + refused + count.errors < sent) co_return End::Lost;
  co_return came == sent ? End::Well : End::Failed;
}

} // namespace

// ─── Pipelines ───────────────────────────────────────────────────────────────

TEST(NoMemory, StaticPipeline) {
  Loop loop;
  at_every_place("static pipeline", loop, [&]() -> Task<End> {
    Count count;
    auto p = pipeline_builder<int>().add<int>(twice, {.min_workers = 2, .on_error = count.counter()}).add<int>(twice, {.on_error = count.counter()}).build();
    if (!p.start(loop.d)) co_return End::Failed;
    co_return co_await through(p, p.output(), count);
  });
}

TEST(NoMemory, Batches) {
  Loop loop;
  at_every_place("batches", loop, [&]() -> Task<End> {
    BatchAction<int, int> batches(
        [](std::vector<int> v, ActionEnv /*env*/) -> Task<Result<std::vector<int>>> {
          co_return v;
        },
        {.max_batch_size = 8, .max_wait_ms = 1});
    const auto out = std::make_shared<AsyncChannel<ContextualItem<int>>>(256);
    batches.start(loop.d, out);
    int sent = 0;
    for (int i = 0; i < kItems; ++i) sent += batches.try_push(i) ? 1 : 0;
    co_await batches.drain();
    int came = 0;
    while (out->try_recv()) ++came;
    co_return came == kItems ? End::Well : End::Failed;
  });
}

TEST(NoMemory, Windows) {
  Loop loop;
  at_every_place("windows", loop, [&]() -> Task<End> {
    Count count;
    WindowedAction<int, int, int, int> windows({.type = WindowType::Tumbling,
                                                .size = 5ms,
                                                .key_fn = [](const int &x) { return x % 2; },
                                                .acc_fn = [](int &sum, const int & /*x*/) { ++sum; },
                                                .emit_fn = [](int /*key*/, int sum, auto /*begin*/) { return sum; },
                                                .on_error = count.counter()});
    const auto out = std::make_shared<AsyncChannel<ContextualItem<int>>>(256);
    windows.start(loop.d, out);
    int sent = 0;
    for (int i = 0; i < kItems; ++i) {
      sent += windows.try_push(i) ? 1 : 0;
      if (i % 10 == 0) co_await sleep(1ms);
    }
    co_await windows.drain();
    int came = 0;
    while (const auto n = out->try_recv()) came += n->value;
    if (came == sent) co_return End::Well;
    co_return count.errors > 0 ? End::Failed : End::Lost;
  });
}

/// A task with others that refer to what it has. If it has begun it must come to its end, or they refer to nothing.
TEST(NoMemory, GroupsInGroups) {
  Loop loop;
  at_every_place("groups in groups", loop, []() -> Task<End> {
    struct Shared {
      std::atomic<int> began{0};
      std::atomic<int> ended{0};
    };
    const auto child = [](Shared &with, std::shared_ptr<std::atomic<int>> orphans, const bool *parent_is_there) -> Task<Result<void>> {
      ++with.began;
      co_await sleep(200us);
      if (!*parent_is_there) ++*orphans;
      ++with.ended;
      co_return Result<void>{};
    };
    static constexpr int kParents = 3;
    auto shared = std::make_shared<Shared>();
    auto orphans = std::make_shared<std::atomic<int>>(0);
    // Kept until the end of the test: a flag that a destroyed parent has lowered can still be read.
    auto flags = std::make_shared<std::array<bool, kParents>>();
    const auto parent = [&child](Shared &with, std::shared_ptr<std::atomic<int>> count, bool *flag) -> Task<Result<void>> {
      struct Here {
        explicit Here(bool *f) : is_there(f) { *f = true; }
        Here(const Here &) = delete;
        Here &operator=(const Here &) = delete;
        ~Here() { *is_there = false; }
        bool *is_there;
      } here(flag);
      TaskGroup children;
      bool is_short = false;
      try {
        for (int i = 0; i < 3; ++i) children.spawn(child(with, count, flag));
      } catch (const std::bad_alloc &) {
        is_short = true;
      }
      co_await children.wait();
      if (is_short) co_return unexpected(std::make_error_code(std::errc::not_enough_memory));
      co_return Result<void>{};
    };
    bool is_short = false;
    TaskGroup parents;
    try {
      for (int i = 0; i < kParents; ++i) parents.spawn(parent(*shared, orphans, &(*flags)[static_cast<size_t>(i)]));
    } catch (const std::bad_alloc &) {
      is_short = true;
    }
    co_await parents.wait();
    while (shared->ended < shared->began) co_await sleep(1); // of a parent that should not have gone
    if (*orphans != 0) co_return End::Lost;
    const auto r = co_await parents.join();
    co_return is_short || !r ? End::Failed : shared->ended == 3 * kParents ? End::Well : End::Lost;
  });
}

TEST(NoMemory, ForAll) {
  Loop loop;
  struct Count {
    int now = 0, ended = 0;
  } count;
  at_every_place("for_all", loop, [&]() -> Task<End> {
    count = {};
    struct Here {
      explicit Here(Count &c) : in(c) { ++in.now; }
      Here(const Here &) = delete;
      Here &operator=(const Here &) = delete;
      ~Here() { --in.now; }
      Count &in;
    };
    const auto f = [&count](int i, std::stop_token) -> Task<Result<std::string>> {
      const Here here(count);
      co_await sleep(10us);
      ++count.ended;
      co_return "a text that is too long for the string itself " + std::to_string(i);
    };
    bool is_short = false, is_good = false;
    try {
      const ForAllOptions o{.at_once = 3};
      const auto r = co_await for_all(std::vector<int>{0, 1, 2, 3, 4, 5, 6}, f, o);
      if (r) is_good = r->size() == 7 && r->back().ends_with('6');
      else is_short = r.error() == std::errc::not_enough_memory;
    } catch (const std::bad_alloc &) {
      is_short = true;
    }
    if (count.now != 0) co_return End::Lost; // some go on, although it has ended
    co_return is_good ? End::Well : is_short ? End::Failed : End::Lost;
  });
}

TEST(NoMemory, Saga) {
  Loop loop;
  at_every_place("saga", loop, [&]() -> Task<End> {
    int done = 0;
    SagaOrchestrator<int> saga;
    for (int i = 0; i < 4; ++i)
      saga.add_step({.name = std::string("a step with a name that is not short ") + std::to_string(i),
                     .execute = [&done](int x) -> Task<Result<int>> {
                       co_await sleep(10us); // memory runs out before or here, but not after the work is done
                       ++done;
                       co_return x + 1;
                     },
                     .compensate = [&done](int /*x*/) -> Task<void> {
                       --done;
                       co_return;
                     }});
    Result<int> r;
    try {
      r = co_await saga.run(0);
    } catch (const std::bad_alloc &) {
      r = std::unexpected(std::make_error_code(std::errc::not_enough_memory));
    }
    if (r) co_return done == 4 ? End::Well : End::Lost;
    // Whatever could not be undone is known.
    co_return done == static_cast<int>(saga.compensation_failures().size()) ? End::Failed : End::Lost;
  });
}

TEST(NoMemory, MessageBusAndRegistry) {
  Loop loop;
  struct Service {
    std::vector<int> v = std::vector<int>(10);
  };
  at_every_place("message bus", loop, [&]() -> Task<End> {
    MessageBus bus;
    int heard = 0;
    const auto one = bus.subscribe("a topic with a name that is not short", [&](std::any x, Context /*c*/) -> Task<Result<void>> {
      heard += std::any_cast<int>(x);
      co_return Result<void>{};
    });
    const auto two = bus.subscribe_stream<int>("a topic with a name that is not short", 8);
    ServiceRegistry registry;
    int refused = 0;
    for (int i = 0; i < 5; ++i) {
      try {
        const auto r = co_await bus.publish<int>("a topic with a name that is not short", 1);
        if (!r) ++refused;
      } catch (const std::bad_alloc &) {
        ++refused;
      }
    }
    try {
      (void)registry.get_or_create<Service>().v.at(9);
    } catch (const std::bad_alloc &) { // and once more, when there is memory again
      if (registry.get_or_create<Service>().v.size() != 10) co_return End::Lost;
    }
    co_await bus.drain();
    if (heard + refused < 5) co_return End::Lost;

    co_return heard == 5 && refused == 0 ? End::Well : End::Failed;
  });
}

// ─── Modules, jobs and links ─────────────────────────────────────────────────

namespace note {
struct Sum {
  int64_t n = 0;
  std::string text;
};
struct Add {
  using Answer = Sum;
  int64_t a = 0, b = 0;
  std::string text;
};
struct Look { // a picture there and another one back
  using Answer = Blob;
  Blob pixels;
};
using Api = Protocol<Add, Look>;
} // namespace note

namespace {
struct Adds {
  static Task<Result<note::Sum>> on(note::Add &m) {
    co_await sleep(20us);
    co_return note::Sum{m.a + m.b, m.text + " and what makes it too long for the string itself"};
  }
  static Result<Blob> on(note::Look &m) {
    std::vector<std::byte> all(m.pixels.bytes().begin(), m.pixels.bytes().end());
    for (std::byte &b : all) b ^= std::byte{0xFF};
    return Blob(std::move(all));
  }
};
} // namespace

TEST(NoMemory, Inbox) {
  Loop loop;
  Adds module;
  at_every_place("inbox", loop, [&]() -> Task<End> {
    Inbox<note::Api> box(8);
    TaskGroup all;
    all.spawn([](Inbox<note::Api> &b, Adds &m) -> Task<Result<void>> {
      for (;;) { // it says so if it cannot begin. Without another try the others would ask nobody
        try {
          co_await b.serve(m);
          co_return Result<void>{};
        } catch (const std::bad_alloc &) {} // NOLINT(bugprone-empty-catch): again
      }
    }(box, module));
    const auto to = box.address();
    int right = 0;
    for (int i = 0; i < 5; ++i) {
      try {
        const auto r = co_await to.ask(note::Add{i, 1, "a text that is too long for the string itself"}, 10s);
        right += r && r->n == i + 1 ? 1 : 0;
      } catch (const std::bad_alloc &) {} // NOLINT(bugprone-empty-catch): the next one
    }
    box.close();
    co_await all.wait();
    co_return right == 5 ? End::Well : End::Failed;
  });
}

TEST(NoMemory, Jobs) {
  Loop loop;
  using Work = Jobs<note::Add, note::Sum>;
  at_every_place("jobs", loop, [&]() -> Task<End> {
    Work jobs({.workers = 2, .waiting = 8, .first_pause = 1ms});
    TaskGroup all;
    all.spawn([](Work &j) -> Task<Result<void>> {
      for (;;) { // as above
        try {
          co_await j.run([](Work::Run job) -> Task<Result<note::Sum>> { co_return note::Sum{job.question().a * 2, "a text that is too long for the string itself"}; });
          co_return Result<void>{};
        } catch (const std::bad_alloc &) {} // NOLINT(bugprone-empty-catch): again
      }
    }(jobs));
    const auto client = jobs.client();
    int right = 0;
    bool silent = false;
    for (int i = 0; i < 4; ++i) {
      uint64_t id = 0;
      try {
        const auto s = co_await client.start({i, 0, "a text that is too long for the string itself"}, {.key = {}, .limit = 5s});
        if (!s) continue;
        id = s->id;
      } catch (const std::bad_alloc &) {
        continue;
      }
      for (int attempt = 0; attempt < 3; ++attempt) { // it was accepted: so it has an end
        try {
          const auto end = co_await client.wait(id, 10s);
          if (!end) continue;
          silent = !end->ended();
          right += end->state == JobState::Done && end->result.n == 2 * i ? 1 : 0;
          break;
        } catch (const std::bad_alloc &) {} // NOLINT(bugprone-empty-catch): once more
      }
    }
    jobs.close();
    jobs.give_up();
    co_await all.wait();
    if (silent) co_return End::Lost;
    co_return right == 4 ? End::Well : End::Failed;
  });
}

namespace {
class NoMemoryOnALink : public testing::TestWithParam<std::string> {};
} // namespace
INSTANTIATE_TEST_SUITE_P(Kinds, NoMemoryOnALink, testing::Values("tcp", "unix", "shm"));

TEST_P(NoMemoryOnALink, Asks) {
  ServerOf<note::Api, Adds> server(place(GetParam(), a_name()));
  ClientOf<note::Api> client(server.address);
  ASSERT_TRUE(client.ready());
  at_every_place(GetParam().c_str(), client.loop, [&]() -> Task<End> {
    // If the last round has cost the connection there will be another.
    if (!co_await client.link->ready(15s)) co_return End::Lost;
    int right = 0;
    for (int i = 0; i < 3; ++i) {
      const auto begin = std::chrono::steady_clock::now();
      try {
        const auto r = co_await client.to.ask(note::Add{i, 1, std::string(100, 'x')}, 8s);
        right += r && r->n == i + 1 ? 1 : 0;
      } catch (const std::bad_alloc &) {} // NOLINT(bugprone-empty-catch): the next one
      // An answer that will never come is an error at once, and not only when the time is over.
      if (std::chrono::steady_clock::now() - begin > 7s) co_return End::Lost;
    }
    co_return right == 3 ? End::Well : End::Failed;
  });
}

TEST_P(NoMemoryOnALink, AsksWithLargeData) {
  ServerOf<note::Api, Adds> server(place(GetParam(), a_name()));
  ClientOf<note::Api> client(server.address);
  ASSERT_TRUE(client.ready());
  const std::string name = GetParam() + " with large data";
  at_every_place(name.c_str(), client.loop, [&]() -> Task<End> {
    if (!co_await client.link->ready(15s)) co_return End::Lost;
    int right = 0;
    for (int i = 0; i < 2; ++i) {
      const auto begin = std::chrono::steady_clock::now();
      try {
        const auto r = co_await client.to.ask(note::Look{Blob(std::vector<std::byte>(200'000, std::byte(i)))}, 8s);
        const auto is_right = [i](std::byte b) { return b == (std::byte(i) ^ std::byte{0xFF}); };
        if (r && (r->bytes().size() != 200'000 || !std::ranges::all_of(r->bytes(), is_right))) co_return End::Lost;
        right += r ? 1 : 0;
      } catch (const std::bad_alloc &) {} // NOLINT(bugprone-empty-catch): the next one
      if (std::chrono::steady_clock::now() - begin > 7s) co_return End::Lost;
    }
    co_return right == 2 ? End::Well : End::Failed;
  });
}

// ─── The network ─────────────────────────────────────────────────────────────

TEST(NoMemory, WebServerAndClient) {
  App app(1);
  app.set_signal_handling(false);
  app.get("/hello/:name", AsyncHandler([](const Request &q, Response &r) -> Task<void> {
            co_await sleep(20us);
            r.header("X-Something", std::string(60, 'x')).body("hello " + std::string(q.param("name")) + std::string(100, '.'));
          }));
  std::thread serving([&] { EXPECT_TRUE(app.listen(0)); });
  ASSERT_TRUE(eventually([&] { return app.port() != 0; }));
  {
    Loop loop;
    FetchClient client;
    const std::string url = "http://127.0.0.1:" + std::to_string(app.port()) + "/hello/somebody-with-a-long-name";
    at_every_place("web", loop, [&]() -> Task<End> {
      int right = 0;
      for (int i = 0; i < 2; ++i) {
        const auto begin = std::chrono::steady_clock::now();
        try {
          const auto r = co_await client.request(url).timeout(9s).send();
          right += r && r->status() == 200 && r->body().starts_with("hello somebody") ? 1 : 0;
        } catch (const std::bad_alloc &) {} // NOLINT(bugprone-empty-catch): the next one
        if (std::chrono::steady_clock::now() - begin > 8s) co_return End::Lost;
      }
      client.clear_pool(); // so that connecting is tried as well
      co_return right == 2 ? End::Well : End::Failed;
    });
  }
  app.stop();
  serving.join();
}

/// The first address does not answer, the second one refuses, the third one takes us.
TEST(NoMemory, ConnectingToOneOfSeveralAddresses) {
  const Silent silent;
  const auto listener = TcpListener::bind(*SocketAddr::from_ipv4("127.0.0.1", 0));
  ASSERT_TRUE(listener);
  const std::vector<SocketAddr> all{silent.address, *SocketAddr::from_ipv4("127.0.0.1", quiet_port()), *listener->local_address()};
  Loop loop;
  at_every_place("connecting", loop, [&]() -> Task<End> {
    auto first = TcpStream::connect(all.front());
    const auto s = co_await qbuem::detail::ConnectRace::run(all, std::move(first), 2ms);
    co_return s ? End::Well : End::Failed;
  });
}

/// It says so, or throws, and nothing of it is left: no socket, no port and no file.
void start_a_server(const char *what, const std::function<Result<void>(App &)> &listen, const std::string &file) {
  const auto files = [] {
    int n = 0;
    for (int fd = 0; fd < 1024; ++fd) n += ::fcntl(fd, F_GETFD) >= 0 ? 1 : 0;
    return n;
  };
  Watch watch(what);
  App app(2);
  app.set_signal_handling(false);
  const auto start = [&](long which) {
    watch.round(which);
    app.stop(); // in advance: so it ends as soon as it is there
    bool is_well = false;
    arm(which);
    try {
      const auto r = listen(app);
      g_is_armed = false;
      is_well = r.has_value();
      if (!r) EXPECT_EQ(r.error(), std::errc::not_enough_memory) << which;
    } catch (const std::bad_alloc &) {
      g_is_armed = false;
    }
    EXPECT_EQ(app.port(), 0) << which;
    EXPECT_TRUE(file.empty() || ::access(file.c_str(), F_OK) != 0) << which;
    return is_well;
  };
  ASSERT_TRUE(start(-1));
  ASSERT_TRUE(start(-1));
  const long places = g_made;
  const int before = files();
  long failed = 0;
  for (long n = 0; n < places; ++n) {
    failed += start(n) ? 0 : 1;
    ASSERT_EQ(files(), before) << "when allocation " << n << " fails";
    ASSERT_TRUE(start(-1)) << "after allocation " << n << " had failed";
  }
  std::printf("             %s: %ld allocations, %ld were noticed\n", what, places, failed);
  EXPECT_GT(failed, 0);
}
TEST(NoMemory, StartingAServer) {
  start_a_server("starting at a port", [](App &app) { return app.listen(0); }, "");
  const std::string file = "/tmp/qbuem-no-memory-" + std::to_string(::getpid()) + ".socket"; // longer than a string has room for
  start_a_server("starting at a file", [&](App &app) { return app.listen_unix(file); }, file);
}

/// A server that is told to stop closes its WebSockets, whether or not there is memory for it.
TEST(NoMemory, StoppingAServer) {
  const Quiet quiet;
  Watch watch("stopping a server");
  long places = 1;
  for (long n = -1; n < places; ++n) {
    watch.round(n);
    App app(1);
    app.set_signal_handling(false);
    app.ws("/ws", {.on_message = [](auto /*conn*/, WsMessage /*m*/) {}});
    std::thread serving([&] { EXPECT_TRUE(app.listen(0)); });
    ASSERT_TRUE(eventually([&] { return app.port() != 0; }));
    std::vector<std::jthread> clients;
    std::atomic<int> connected{0};
    for (int i = 0; i < 3; ++i)
      clients.emplace_back([&] {
        const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in to{};
        to.sin_family = AF_INET;
        to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        to.sin_port = htons(app.port());
        EXPECT_EQ(::connect(fd, reinterpret_cast<const sockaddr *>(&to), sizeof(to)), 0);
        static constexpr std::string_view kHello = "GET /ws HTTP/1.1\r\nHost: x\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                                                   "Sec-WebSocket-Version: 13\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n\r\n";
        EXPECT_EQ(::send(fd, kHello.data(), kHello.size(), 0), static_cast<ssize_t>(kHello.size()));
        std::array<char, 1024> bytes{};
        EXPECT_GT(::recv(fd, bytes.data(), bytes.size(), 0), 0);
        ++connected;
        (void)::recv(fd, bytes.data(), bytes.size(), 0); // that it is over
        ::close(fd);
      });
    EXPECT_TRUE(eventually([&] { return connected == 3; }));
    std::this_thread::sleep_for(2ms); // all is quiet
    const auto begin = std::chrono::steady_clock::now();
    arm(n);
    app.stop(8000);
    serving.join();
    g_is_armed = false;
    EXPECT_LT(std::chrono::steady_clock::now() - begin, 4s) << "allocation " << n;
    if (n < 0) places = std::min(g_made.load(), 100L);
  }
  std::printf("             stopping a server: %ld allocations\n", places);
}

TEST(NoMemory, DatagramsThatArrive) {
  Loop loop;
  at_every_place("rudp", loop, [&]() -> Task<End> {
    const RudpConfig config{.connect_timeout = 2s, .idle_timeout = 3s};
    auto listener = RudpListener::bind(*SocketAddr::from_ipv4("127.0.0.1", 0), config);
    if (!listener) co_return End::Failed;
    auto a = co_await RudpSocket::connect(*listener->local_address(), config);
    if (!a) co_return End::Failed;
    auto b = co_await with_timeout(listener->accept(), 3s);
    if (!b) co_return End::Failed;
    std::array<std::byte, 100> text{};
    int came = 0;
    int accepted = 0;
    for (int i = 0; i < 5; ++i) {
      if (!co_await a->send(text)) break;
      ++accepted;
    }
    for (; came < accepted; ++came) {
      const auto m = co_await with_timeout(b->recv(), 5s);
      if (!m) co_return m.error() == std::errc::timed_out ? End::Lost : End::Failed;
      if (!*m) co_return End::Failed;
    }
    co_return came == 5 ? End::Well : End::Failed;
  });
}

// ─── Shared memory ───────────────────────────────────────────────────────────

TEST(NoMemory, SharedMemory) {
  Loop loop;
  at_every_place("shared memory", loop, [&]() -> Task<End> {
    static int n = 0;
    std::array<char, 40> name{}; // no memory for that
    std::snprintf(name.data(), name.size(), "nm%d.%d", static_cast<int>(::getpid()), ++n);
    struct Unlink {
      const char *name;
      ~Unlink() { // whether or not there is memory
        g_is_armed = false;
        (void)shm::SHMChannel<int>::unlink(name);
        (void)shm::SHMPublisher<int>::unlink(name);
      }
    } const unlink{name.data()};
    auto channel = shm::SHMChannel<int>::create(name.data(), 16);
    if (!channel) co_return End::Failed;
    int came = 0;
    for (int i = 0; i < 10; ++i) {
      if (!co_await (*channel)->send(i)) co_return End::Failed;
      const auto v = co_await (*channel)->recv();
      came += v && **v == i ? 1 : 0;
    }
    if (came != 10) co_return End::Lost;
    channel->reset();
    if (const auto r = shm::SHMChannel<int>::unlink(name.data()); !r) co_return End::Failed;
    co_return End::Well;
  });
}

// ─── The foundation ──────────────────────────────────────────────────────────

/// The same server for all rounds: a question that fails for want of memory must not be the end of it.
TEST(NoMemory, QuestionsThroughSharedMemory) {
  Loop loop;
  const std::string name = "nmq" + std::to_string(::getpid());
  auto server = shm::SHMServer::create(name);
  ASSERT_TRUE(server);
  auto client = shm::SHMClient::open(name);
  ASSERT_TRUE(client);
  std::atomic<bool> has_ended{false};
  loop.d.spawn([](shm::SHMServer &s, std::atomic<bool> &over) -> Task<void> {
    co_await s.serve<int>([](const int &x) -> Task<Result<int>> { return twice(x); });
    over = true;
  }(**server, has_ended));
  at_every_place("questions through shared memory", loop, [&]() -> Task<End> {
    int failed = 0;
    for (int i = 0; i < 12; ++i) {
      const Result<int> r = co_await (*client)->call<int>(i);
      if (r && *r != 2 * i) co_return End::Lost;
      failed += r ? 0 : 1;
    }
    co_return failed == 0 ? End::Well : End::Failed;
  });
  EXPECT_FALSE(has_ended);
  (*server)->stop();
  EXPECT_TRUE(eventually([&] { return has_ended.load(); }));
  client->reset();
  (void)shm::SHMServer::unlink(name);
}

/// Another pool each time, so that its blocks are new as well.
TEST(NoMemory, LargeDataInAPool) {
  Loop loop;
  at_every_place("large data in a pool", loop, []() -> Task<End> {
    BlobPool pool(1 << 20);
    const auto fill = [](std::span<std::byte> to) { std::ranges::fill(to, std::byte{7}); };
    int made = 0;
    for (int i = 0; i < 3; ++i) {
      try {
        const auto one = pool.make(100'000, fill), two = pool.make(300'000, fill);
        if (!one || !two || one->bytes()[99'999] != std::byte{7}) co_return End::Lost;
        ++made;
      } catch (const std::bad_alloc &) {} // NOLINT(bugprone-empty-catch): the next one
    }
    if (made < 2 || !pool.make(700'000, fill)) co_return End::Lost; // a block that nobody has, but that counts for ever
    co_return made == 3 ? End::Well : End::Failed;
  });
}

TEST(NoMemory, LimitsAndThreads) {
  Loop loop;
  OffloadPool pool(2);
  at_every_place("limits and threads", loop, [&]() -> Task<End> {
    // A wait with a limit has one, even if there is no memory for the timer.
    AsyncChannel<int> never(4);
    const auto begin = std::chrono::steady_clock::now();
    const auto nothing = co_await with_timeout(never.recv(), 2ms);
    if (nothing || std::chrono::steady_clock::now() - begin > 5s) co_return End::Lost;
    std::atomic<int> sum{0};
    TaskGroup group;
    int begun = 0;
    try {
      for (int i = 1; i <= 5; ++i) {
        group.spawn([](OffloadPool &p, std::atomic<int> &s, int k) -> Task<Result<void>> {
          s += co_await p.run([k] { return k; });
          co_return Result<void>{};
        }(pool, sum, i));
        ++begun;
      }
    } catch (const std::bad_alloc &) {} // NOLINT(bugprone-empty-catch): those that have begun have to end
    const auto r = co_await group.join();
    if (r && begun == 5 && sum != 15) co_return End::Lost;
    co_return r && begun == 5 && nothing.error() == std::errc::timed_out ? End::Well : End::Failed;
  });
}

/// Nobody awaits it and there is no handler: that is a line on stderr, and not the end of everything.
TEST(NoMemory, ATaskThatNobodyAwaits) {
  testing::capture_stderr();
  Dispatcher d(1);
  d.spawn([]() -> Task<void> {
    co_await sleep(1);
    throw std::runtime_error("nobody is there");
  }());
  d.spawn([](Dispatcher &dispatcher) -> Task<void> {
    co_await sleep(20);
    dispatcher.stop();
  }(d));
  d.run();
  EXPECT_EQ(d.in_flight(), 0U);
  EXPECT_NE(testing::captured_stderr().find("nobody is there"), std::string::npos);
}

// What shared memory leaves behind stays until the machine starts again, so it can be removed without memory.
// These are not allowed to throw, so without memory they have to do without.
TEST(NoMemory, WhatMustNotThrowDoesNot) {
  const std::string name = "nw" + std::to_string(::getpid());
  auto out = shm::SHMPublisher<int>::create(name, 64);
  auto in = shm::SHMSubscriber<int>::open(name);
  ASSERT_TRUE(out && in);
  Dispatcher d(1);
  std::atomic<int> got{0};
  d.spawn([](shm::SHMSubscriber<int> &s, std::atomic<int> &n, Dispatcher &all) -> Task<void> {
    while (const auto v = co_await s.recv()) n = *v;
    all.stop();
  }(**in, got, d));
  std::thread t([&] { d.run(); });
  for (int i = 1; i <= 20; ++i) { // it sleeps, and has to be woken for the first time
    std::this_thread::sleep_for(2ms);
    arm(i <= 10 ? 0 : -1);
    (*out)->publish(i);
    g_is_armed = false;
  }
  const auto end = std::chrono::steady_clock::now() + 10s;
  while (got != 20 && std::chrono::steady_clock::now() < end) std::this_thread::sleep_for(1ms);
  EXPECT_EQ(got, 20);
  (*out)->close();
  t.join();
  EXPECT_TRUE(shm::SHMPublisher<int>::unlink(name));

  struct Yes final : middleware::ITokenVerifier {
    std::optional<middleware::TokenClaims> verify(std::string_view /*token*/) noexcept override {
      middleware::TokenClaims c;
      c.exp = -1;
      return c;
    }
  };
  middleware::CachingTokenVerifier tokens(std::make_shared<Yes>());
  const std::string token(100, 't');
  int refused = 0;
  for (long n = 0; n < 6; ++n) {
    arm(n);
    refused += tokens.verify(token) ? 0 : 1;
    g_is_armed = false;
  }
  EXPECT_GT(refused, 0);
  EXPECT_TRUE(tokens.verify(token));

  using Map = TiledBitset<64, 64>;
  Map map;
  int thrown = 0;
  for (long n = 0; n < 6; ++n) {
    arm(n);
    try {
      map.set(1000, 1000, 3);
    } catch (const std::bad_alloc &) {
      ++thrown;
    }
    g_is_armed = false;
    EXPECT_EQ(map.evict_empty_tiles(), 0U); // looks at each of them
  }
  EXPECT_GT(thrown, 0);
  EXPECT_TRUE(map.test(1000, 1000, 3));
}

TEST(NoMemory, NamesOfSharedMemoryAreRemovedWithoutAny) {
  const std::string n = "nn" + std::to_string(::getpid());
  const std::string ring = n + "r", channel = n + "c", bus = n + "b", server = n + "s";
  ASSERT_TRUE(shm::SHMSender::create(ring, 4096));
  ASSERT_TRUE(shm::SHMChannel<int>::create(channel, 4));
  ASSERT_TRUE(shm::SHMPublisher<int>::create(bus, 4));
  ASSERT_TRUE(shm::SHMServer::create(server, {.calls = 2, .max_request = 8, .max_response = 8}));
  arm(-1);
  const bool ok = shm::SHMSender::unlink(ring) && shm::SHMChannel<int>::unlink(channel) && shm::SHMPublisher<int>::unlink(bus) &&
                  shm::SHMServer::unlink(server);
  g_is_armed = false;
  EXPECT_TRUE(ok);
  EXPECT_EQ(g_made.load(), 0);
  for (const auto &name : {ring, channel, bus, server}) {
    EXPECT_FALSE(shm::SHMSegment::open(name)) << name;
    for (const char *side : {"r", "s", "q"}) EXPECT_NE(::access(shm::detail::fifo_path(name, side).c_str(), F_OK), 0) << name << side;
  }
  const std::string longer(600, 'x');
  EXPECT_EQ(shm::SHMSegment::unlink(longer).error(), std::errc::filename_too_long);
  EXPECT_EQ(shm::SHMSegment::create(longer, 10).error(), std::errc::filename_too_long);
  EXPECT_FALSE(shm::SHMSender::create(longer, 4096));
}
