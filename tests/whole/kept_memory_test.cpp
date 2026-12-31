/**
 * @file kept_memory_test.cpp
 * @brief What is large only for a moment must not cost memory for as long as a connection is there.
 */

#include "msg_link_test.hpp"

#include <qbuem/pipeline/task_group.hpp>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <new>
#include <thread>
#include <vector>
#if defined(__APPLE__)
#include <malloc/malloc.h>
#elif defined(__linux__)
#include <malloc.h>
#endif

using namespace link_test;

// What the program has taken with `new` and not given back, counted here: heap() also has what the system keeps for itself,
// on macOS 15 the last large block of each processor.
#ifndef QBUEM_NO_RECYCLER // the sanitizers have their own operator new
#if defined(__APPLE__)
#define QBUEM_SIZE_OF(p) ::malloc_size(p)
#else
#define QBUEM_SIZE_OF(p) ::malloc_usable_size(p)
#endif
namespace {
std::atomic<size_t> g_taken{0};
void *counted(void *p) {
  if (p == nullptr) throw std::bad_alloc();
  g_taken.fetch_add(QBUEM_SIZE_OF(p), std::memory_order_relaxed);
  return p;
}
void give_back(void *p) noexcept {
  if (p != nullptr) g_taken.fetch_sub(QBUEM_SIZE_OF(p), std::memory_order_relaxed);
  std::free(p);
}
size_t taken() { return g_taken.load(); }
} // namespace
void *operator new(size_t n) { return counted(std::malloc(n == 0 ? 1 : n)); }
void *operator new(size_t n, std::align_val_t a) {
  void *p = nullptr;
  return counted(::posix_memalign(&p, std::max(sizeof(void *), static_cast<size_t>(a)), n == 0 ? 1 : n) == 0 ? p : nullptr);
}
void operator delete(void *p) noexcept { give_back(p); }
void operator delete(void *p, size_t /*n*/) noexcept { give_back(p); }
void operator delete(void *p, std::align_val_t /*a*/) noexcept { give_back(p); }
void operator delete(void *p, size_t /*n*/, std::align_val_t /*a*/) noexcept { give_back(p); }
#else
namespace {
size_t taken() { return 0; }
} // namespace
#endif

namespace kept {
struct Turn {
  using Answer = std::string;
  std::string text;
};
using Api = Protocol<Turn>;
} // namespace kept

namespace {
struct Back {
  static std::string on(kept::Turn &m) { return std::move(m.text); }
};

/// Bytes that the program has. 0 if nobody knows.
size_t heap() {
#if defined(QBUEM_NO_RECYCLER) // a sanitizer keeps what has been given back
  return 0;
#elif defined(__APPLE__)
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

class KeptMemory : public testing::TestWithParam<std::string> {};
} // namespace
INSTANTIATE_TEST_SUITE_P(Kinds, KeptMemory, testing::Values("tcp", "unix", "shm"));

TEST_P(KeptMemory, OfALink) {
  constexpr size_t kSize = 1'000'000;
  LinkOptions options{.max_message = kSize + 1000, .ring = 4 * kSize, .dead_after = 400ms};
  ServerOf<kept::Api, Back> server(place(GetParam(), a_name()), options);
  ClientOf<kept::Api> client(server.address, options);
  ASSERT_TRUE(client.ready());
  ASSERT_TRUE(client.to.ask_blocking(kept::Turn{"small"}, 20s));
  const size_t before = taken();
  const size_t system_before = heap();
  int well = 0;
  client.loop.run([&]() -> Task<void> {
    TaskGroup all;
    for (int i = 0; i < 16; ++i)
      all.spawn([](Address<kept::Api> to, int &n) -> Task<Result<void>> {
        const auto r = co_await to.ask(kept::Turn{std::string(kSize, 'x')}, 20s);
        if (r && r->size() == kSize) ++n;
        co_return Result<void>{};
      }(client.to, well));
    (void)co_await all.join();
  });
  EXPECT_GT(well, 0); // the others found no room
  EXPECT_TRUE(eventually([&] { return taken() < before + 200'000; })) << taken() << " bytes, and " << before << " before";
  std::printf("             %zu bytes before and %zu after; the system says %zu and %zu\n", before, taken(), system_before, heap());
  EXPECT_TRUE(client.to.ask_blocking(kept::Turn{std::string(kSize, 'y')}, 20s)); // and it still takes them
}

// ─── The same thing many times ───────────────────────────────────────────────

namespace {
/// Whatever `once` costs, it must not cost it again each time. If the memory grows, it is done twice as often, and so on: what is
/// lost each time grows with that, but not what is kept for later or a table that becomes larger.
template <typename F>
void many_times(const char *what, Loop &loop, int n, F once) {
  const auto part = [&](int times) {
    loop.run([&]() -> Task<void> {
      for (int i = 0; i < times; ++i) co_await once();
    });
    std::this_thread::sleep_for(20ms); // for what others still have to do
  };
  part(n);
  std::string sizes = std::to_string(heap());
  bool is_well = false;
  for (int i = 0; i < 6 && !is_well; ++i, n *= 2) {
    const size_t before = heap();
    const size_t taken_before = taken();
    part(n);
    const size_t after = heap();
    is_well = after < before + static_cast<size_t>(n) * 8;
    sizes += ", after " + std::to_string(n) + " more " + std::to_string(after) + " (with new: " + std::to_string(taken_before) + " to " +
             std::to_string(taken()) + ")";
  }
  EXPECT_TRUE(is_well) << what << ", bytes: " << sizes;
}
} // namespace

TEST(ManyTimes, WaitsThatEndTooEarly) {
  Loop loop;
  AsyncChannel<int> channel(4);
  many_times("with_timeout()", loop, 1000, [&]() -> Task<void> { (void)co_await with_timeout(channel.recv(), 20us); });
  many_times("recv_until()", loop, 1000, [&]() -> Task<void> { (void)co_await channel.recv_until(std::chrono::steady_clock::now() + 20us); });
  many_times("a group", loop, 500, [&]() -> Task<void> {
    TaskGroup all;
    for (int i = 0; i < 3; ++i)
      all.spawn([](AsyncChannel<int> &c) -> Task<Result<void>> {
        (void)co_await c.recv_until(std::chrono::steady_clock::now() + 10us);
        co_return std::unexpected(std::make_error_code(std::errc::io_error));
      }(channel));
    (void)co_await all.join();
  });
}

TEST_P(KeptMemory, OfManyLinks) {
  Back module;
  Inbox<kept::Api> box(64);
  const std::string there_is = place(GetParam(), a_name());
  auto door = Door::listen(there_is, {.on_change = [](LinkChange, std::string_view) {}});
  ASSERT_TRUE(door);
  door->open("calc", box.address());
  Loop there;
  there.d.spawn_on(0, box.serve(module));
  there.d.spawn_on(0, door->serve());
  const std::string where = address_of(*door, there_is);
  Loop loop;
  int well = 0;
  many_times(where.c_str(), loop, 40, [&]() -> Task<void> {
    Link link = std::move(*Link::to(where, {.on_change = [](LinkChange, std::string_view) {}}));
    const auto to = link.address<kept::Api>("calc");
    TaskGroup running;
    running.spawn([](Link &l) -> Task<Result<void>> {
      co_await l.run();
      co_return Result<void>{};
    }(link));
    if (co_await link.ready(5s)) {
      const auto r = co_await to.ask(kept::Turn{"a"}, 5s);
      if (r) ++well;
    }
    link.close();
    (void)co_await running.join();
  });
  EXPECT_GE(well, 80);
  box.close();
  door->close();
}
