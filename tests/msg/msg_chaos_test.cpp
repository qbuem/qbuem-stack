/**
 * @file msg_chaos_test.cpp
 * @brief A module in another process that is killed, stopped and ended again and again, while others ask it.
 *
 * What an error promises is compared with what the module has really done: an answer means once, "surely not done" means
 * never, and nothing is ever done twice.
 */

#include "msg_link_test.hpp"

#include <qbuem/msg/blob.hpp>

#include <atomic>
#include <csignal>
#include <filesystem>
#include <memory>
#include <random>
#include <sys/mman.h>
#include <sys/wait.h>

using namespace link_test;

namespace chaos {

struct Sum {
  int64_t id;
  uint64_t sum;
};
struct Add {
  using Answer = Sum;
  int64_t id;
  std::string text;
};
struct Look {
  using Answer = Sum;
  int64_t id;
  Blob pixels;
};
struct Note {
  int64_t id;
};
using Api = Protocol<Add, Look, Note>;

constexpr size_t kMost = 4'000'000;
/// Seen by all processes.
struct World {
  std::atomic<bool> stop{false};
  std::atomic<int> lives{0};
  std::array<std::atomic<uint8_t>, kMost> done;
};

template <typename Bytes>
uint64_t sum_of(const Bytes &b) {
  uint64_t s = 0;
  for (const auto c : b) s = s * 31 + static_cast<uint8_t>(c);
  return s;
}

struct Module {
  World *world;
  Sum on(Add &a) {
    ++world->done[static_cast<size_t>(a.id)];
    return {a.id, sum_of(a.text)};
  }
  Task<Sum> on(Look &l) {
    ++world->done[static_cast<size_t>(l.id)];
    if (l.id % 8 == 0) co_await sleep(1);
    co_return Sum{l.id, sum_of(l.pixels.bytes())};
  }
  void on(Note &n) const { ++world->done[static_cast<size_t>(n.id)]; }
};

LinkOptions options() { return {.window = 64, .ring = 64 * 1024, .dead_after = 200ms, .on_change = [](LinkChange, std::string_view) {}}; }

/// One life of the server. Ends well, or is killed.
[[noreturn]] void live(World *w, const std::string &where, bool ends_well) {
  {
    Loop loop;
    Module module{w};
    Inbox<Api> box(32);
    auto door = Door::listen(where, options());
    if (!door) ::_exit(3);
    door->open("calc", box.address());
    loop.d.spawn_on(0, box.serve(module, 4));
    loop.d.spawn_on(0, door->serve());
    ++w->lives;
    std::this_thread::sleep_for(ends_well ? 60ms : 60s);
    box.close();
    door->close();
  }
  ::_exit(0);
}
/// Has only one thread, so it may fork.
[[noreturn]] void nurse(World *w, const std::string &where) {
  std::mt19937 random(7);
  while (!w->stop) {
    const auto kind = random() % 3;
    const pid_t child = ::fork();
    if (child == 0) live(w, where, kind == 0);
    for (int i = 0; kind == 2 && i < 3; ++i) { // it stands still for a while
      ::usleep(20'000);
      ::kill(child, SIGSTOP);
      ::usleep(static_cast<useconds_t>(random() % 30'000));
      ::kill(child, SIGCONT);
    }
    if (kind != 0) {
      ::usleep(static_cast<useconds_t>(30'000 + random() % 90'000));
      ::kill(child, SIGKILL);
    }
    int status = 0;
    ::waitpid(child, &status, 0);
  }
  ::_exit(0);
}

size_t open_files() {
  size_t n = 0;
  for (int fd = 0; fd < 1024; ++fd) n += ::fcntl(fd, F_GETFD) != -1 ? 1U : 0U;
  return n;
}

void run(const std::string &where) {
  void *memory = ::mmap(nullptr, sizeof(World), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANON, -1, 0);
  ASSERT_TRUE(memory != MAP_FAILED);
  auto *const w = ::new (memory) World;
  const pid_t nursery = ::fork();
  ASSERT_GE(nursery, 0);
  if (nursery == 0) nurse(w, where);
  const size_t files = open_files();
  std::atomic<int64_t> next{0}, answered{0}, not_done{0}, unknown{0}, told{0};
  {
    BlobPool pool(size_t{4} << 20U);
    ClientOf<Api> c(where, options());
    std::vector<std::thread> threads;
    for (unsigned t = 0; t < 3; ++t)
      threads.emplace_back([&, t] {
        std::mt19937 random(t);
        while (!w->stop) {
          const int64_t id = next++;
          if (static_cast<size_t>(id) >= kMost) break;
          const auto times = [&] { return static_cast<int>(w->done[static_cast<size_t>(id)]); };
          const auto kind = random() % 4;
          if (kind == 0) {
            if (c.to.tell(Note{id})) ++told;
            else EXPECT_EQ(times(), 0);
            continue;
          }
          Result<Sum> r;
          uint64_t sum = 0;
          if (kind == 1) {
            const std::string text(random() % (random() % 20 == 0 ? 30'000 : 200), static_cast<char>('a' + id % 26));
            sum = sum_of(text);
            r = c.to.ask_blocking(Add{id, text}, 400ms);
          } else {
            const size_t size = 1 + random() % 100'000;
            const auto fill = [&](std::span<std::byte> to) { std::ranges::fill(to, static_cast<std::byte>(id)); };
            const auto b = pool.make(size, fill);
            if (!b) continue; // those that were killed had them, and it has not been noticed yet
            sum = sum_of(b->bytes());
            r = c.to.ask_blocking(Look{id, *b}, 400ms);
          }
          if (r) {
            EXPECT_EQ(r->id, id);
            EXPECT_EQ(r->sum, sum);
            EXPECT_EQ(times(), 1);
            ++answered;
          } else if (surely_not_done(r.error())) {
            EXPECT_EQ(times(), 0);
            ++not_done;
            std::this_thread::sleep_for(200us);
          } else {
            EXPECT_TRUE(is(r, std::errc::timed_out) || is(r, std::errc::connection_reset)) << r.error().message();
            ++unknown;
          }
        }
      });
    std::this_thread::sleep_for(4s);
    w->stop = true;
    for (auto &t : threads) t.join();
    int status = 0;
    ::waitpid(nursery, &status, 0);
    // All that was lent is back, though most of those who had it were killed.
    EXPECT_TRUE(eventually([&] {
      std::vector<Blob> all;
      while (auto b = pool.make((size_t{1} << 20U) - 4096, [](std::span<std::byte>) {})) all.push_back(std::move(*b));
      return all.size() == 4;
    }));
  }
  EXPECT_LE(open_files(), files);
  int64_t twice = 0;
  for (size_t i = 0; i < std::min(kMost, static_cast<size_t>(next)); ++i) twice += w->done[i] > 1 ? 1 : 0;
  EXPECT_EQ(twice, 0);
  EXPECT_GT(answered.load(), 10); // some hundreds, but with a sanitizer on a busy machine
  EXPECT_GT(unknown.load(), 0);
  std::printf("  %d lives, %lld answered, %lld surely not done, %lld unknown, %lld told\n", w->lives.load(), static_cast<long long>(answered),
              static_cast<long long>(not_done), static_cast<long long>(unknown), static_cast<long long>(told));
  ::munmap(memory, sizeof(World));
}

} // namespace chaos

TEST(MsgChaos, Shm) {
  const auto rings = [] { // names that are left, where they can be seen
    size_t n = 0;
    std::error_code e;
    for (const auto &f : std::filesystem::directory_iterator("/dev/shm", e)) n += f.path().filename().string().starts_with("m") ? 1U : 0U;
    return n;
  };
  const size_t before = rings();
  chaos::run("shm:" + a_name());
  // One that was made at the moment when both were killed. Other tests that run now have some as well, while they connect:
  // those are gone in no time, and what is left here stays.
  EXPECT_TRUE(eventually([&] { return rings() <= before + 1; }));
}
TEST(MsgChaos, Unix) { chaos::run("unix:/tmp/" + a_name()); }
TEST(MsgChaos, Tcp) {
  uint16_t port = 0;
  {
    auto l = TcpListener::bind(*SocketAddr::from_ipv4("127.0.0.1", 0));
    ASSERT_TRUE(l);
    port = l->local_address()->port();
  }
  chaos::run("tcp:127.0.0.1:" + std::to_string(port));
}
