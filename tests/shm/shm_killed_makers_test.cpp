/**
 * @file tests/shm/shm_killed_makers_test.cpp
 * @brief Whoever is killed while it makes shared memory, or takes its place there, leaves a name that others can use.
 */

#include "test.hpp"

#include <qbuem/shm/shm_broadcast.hpp>
#include <qbuem/shm/shm_byte_channel.hpp>
#include <qbuem/shm/shm_call.hpp>
#include <qbuem/shm/shm_channel.hpp>

#include <chrono>
#include <csignal>
#include <fcntl.h>
#include <functional>
#include <random>
#include <string>
#include <sys/mman.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

using namespace qbuem;
using namespace qbuem::shm;
using namespace std::chrono_literals;

namespace {

/// One kind of memory with a name.
struct Kind {
  std::string title;
  std::function<std::error_code(const std::string &)> make; ///< And let go again.
  std::function<void(const std::string &)> unlink;
};
template <typename R>
std::error_code error_of(const R &r) {
  return r ? std::error_code() : r.error();
}
const std::vector<Kind> kKinds{
    {"channel", [](const std::string &n) { return error_of(SHMChannel<int>::open_or_create(n, 64)); }, [](const std::string &n) { (void)SHMChannel<int>::unlink(n); }},
    {"bytes", [](const std::string &n) { return error_of(SHMSender::create(n, 4096)); }, [](const std::string &n) { (void)SHMSender::unlink(n); }},
    {"broadcast", [](const std::string &n) { return error_of(SHMPublisher<int>::create(n, 64)); }, [](const std::string &n) { (void)SHMPublisher<int>::unlink(n); }},
    {"call", [](const std::string &n) { return error_of(SHMServer::create(n, {.calls = 4})); }, [](const std::string &n) { (void)SHMServer::unlink(n); }},
};
std::string fresh() {
  static int count = 0;
  return "qk" + std::to_string(::getpid()) + "." + std::to_string(++count);
}

} // namespace

TEST(ShmKilledMakers, WhatIsHalfMadeIsMadeAgain) {
  for (const Kind &kind : kKinds)
    for (const size_t size : {0, 100'000}) {
      const std::string name = fresh();
      const int fd = ::shm_open(("/" + name).c_str(), O_CREAT | O_EXCL | O_RDWR, 0600);
      ASSERT_GE(fd, 0);
      if (size != 0) { ASSERT_TRUE(SHMSegment::resize(fd, size)); }
      ::close(fd);
      EXPECT_EQ(kind.make(name), std::error_code()) << kind.title << ' ' << size;
      EXPECT_EQ(kind.make(name), std::error_code()) << kind.title << ' ' << size;
      kind.unlink(name);
    }
}

TEST(ShmKilledMakers, WhatIsBeingMadeIsLeftAlone) {
  for (const Kind &kind : kKinds) {
    const std::string name = fresh();
    std::optional<shm::detail::MakerLock> lock(name);
    ASSERT_TRUE(lock->is_held());
    ASSERT_TRUE(SHMSegment::create(name, 100'000));
    EXPECT_NE(kind.make(name), std::error_code()) << kind.title;
    EXPECT_TRUE(SHMSegment::open(name)) << kind.title;
    lock.reset();
    EXPECT_EQ(kind.make(name), std::error_code()) << kind.title;
    kind.unlink(name);
  }
}

TEST(ShmKilledMakers, WhatSomebodyElseHasMadeIsLeftAlone) {
  for (const Kind &kind : kKinds) {
    const std::string name = fresh();
    const auto seg = SHMSegment::create(name, 100'000);
    ASSERT_TRUE(seg);
    *static_cast<uint64_t *>(seg->base()) = 42;
    EXPECT_NE(kind.make(name), std::error_code()) << kind.title;
    EXPECT_TRUE(SHMSegment::open(name)) << kind.title;
    kind.unlink(name);
  }
}

TEST(ShmKilledMakers, KilledAtAnyMoment) {
  std::mt19937 random(5); // NOLINT(cert-msc51-cpp)
  for (const Kind &kind : kKinds) {
    const std::string name = fresh();
    for (int round = 0; round < 60; ++round) {
      const pid_t p = ::fork();
      if (p == 0)
        for (;;) {
          kind.unlink(name);
          for (int i = 0; i < 3; ++i) (void)kind.make(name);
        }
      std::this_thread::sleep_for(std::chrono::microseconds(500 + random() % 1500));
      ::kill(p, SIGKILL);
      ASSERT_EQ(::waitpid(p, nullptr, 0), p);
      ASSERT_EQ(kind.make(name), std::error_code()) << kind.title << ' ' << round;
    }
    kind.unlink(name);
  }
}
