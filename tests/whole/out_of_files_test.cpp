/**
 * @file out_of_files_test.cpp
 * @brief A process has all the files that it may have, for a while and not only for one call. Whatever is asked for then ends soon, and
 * afterwards all is as before: nothing hangs, no connection is given up for ever, and no file stays open.
 */

#include "msg_link_test.hpp"

#include <qbuem/http/fetch.hpp>
#include <qbuem/msg/blob.hpp>
#include <qbuem/qbuem_stack.hpp>
#include <qbuem/shm/shm_broadcast.hpp>
#include <qbuem/shm/shm_call.hpp>
#include <qbuem/shm/shm_channel.hpp>

#include <algorithm>
#include <cstdio>
#include <fcntl.h>
#include <functional>
#include <sys/resource.h>
#include <unistd.h>
#include <vector>

using namespace link_test;

namespace files {
struct Turn { // a picture there and another one back
  using Answer = Blob;
  Blob picture;
};
struct Add {
  using Answer = int64_t;
  int64_t a = 0;
};
using Api = Protocol<Turn, Add>;
} // namespace files

namespace {

struct Server {
  static Result<Blob> on(files::Turn &m) {
    std::vector<std::byte> back(m.picture.bytes().begin(), m.picture.bytes().end());
    for (std::byte &b : back) b ^= std::byte{0xFF};
    return Blob(std::move(back));
  }
  static int64_t on(files::Add &m) { return m.a + 1; }
};

int open_files() {
  int n = 0;
  for (int fd = 0; fd < 4096; ++fd) n += ::fcntl(fd, F_GETFD) >= 0 ? 1 : 0;
  return n;
}

/// This process can open `more` files, and then none.
class Few {
public:
  explicit Few(int more) {
    EXPECT_EQ(::getrlimit(RLIMIT_NOFILE, &before_), 0);
    std::vector<int> taken;
    for (int i = 0; i <= more; ++i) taken.push_back(::dup(1));
    rlimit now = before_;
    now.rlim_cur = static_cast<rlim_t>(taken.back()); // the numbers must be below that, and the smallest that is free is taken
    for (const int fd : taken) ::close(fd);
    EXPECT_EQ(::setrlimit(RLIMIT_NOFILE, &now), 0);
  }
  Few(const Few &) = delete;
  Few &operator=(const Few &) = delete;
  ~Few() { EXPECT_EQ(::setrlimit(RLIMIT_NOFILE, &before_), 0); }

private:
  rlimit before_{};
};

/// `once` gives whether all went well. With each number of files from none to enough: it may say no, but not wait for nothing.
void with_few_files(const char *what, Loop &loop, const std::function<Task<bool>()> &once) {
  const auto round = [&] {
    bool well = false;
    const auto begin = std::chrono::steady_clock::now();
    loop.run([&]() -> Task<void> { well = co_await once(); });
    EXPECT_LT(std::chrono::steady_clock::now() - begin, 7s) << what << ": waited for nothing";
    return well;
  };
  ASSERT_TRUE(round()) << what;
  ASSERT_TRUE(round()) << what;
  int enough = 0;
  int failed = 0;
  const int before = open_files();
  for (int more = 0; enough < 3; ++more) {
    ASSERT_LT(more, 200) << what << " never goes well";
    bool well = false;
    {
      const Few few(more);
      well = round() && round();
    }
    enough = well ? enough + 1 : 0;
    failed += well ? 0 : 1;
    ASSERT_TRUE(eventually([&] { return round(); })) << what << ": not as before after there were only " << more << " files";
  }
  int after = 0;
  EXPECT_TRUE(eventually([&] {
    BlobPool::for_copies().trim(); // the other thread may have given a block back after the last one
    return (after = open_files()) <= before;
  })) << what << ": " << before << " files were open, and now " << after;
  std::printf("             %s: did not go well with %d numbers of files, %d open before and %d after\n", what, failed, before, after);
}

class OutOfFilesOnALink : public testing::TestWithParam<std::string> {};
} // namespace
INSTANTIATE_TEST_SUITE_P(Kinds, OutOfFilesOnALink, testing::Values("tcp", "unix", "shm"));

TEST_P(OutOfFilesOnALink, OneThatIsThere) {
  ServerOf<files::Api, Server> server(place(GetParam(), a_name()));
  ClientOf<files::Api> client(server.address);
  ASSERT_TRUE(client.ready());
  size_t size = 20'000;
  int with_only_a_little = 0;
  with_few_files(GetParam().c_str(), client.loop, [&]() -> Task<bool> {
    size += 40'000; // each time blocks of another size
    if (size > 2'000'000) size = 20'000;
    const auto sum = co_await client.to.ask(files::Add{1}, 5s);
    with_only_a_little += sum ? 0 : 1; // that needs no file
    const auto r = co_await client.to.ask(files::Turn{Blob(std::vector<std::byte>(size, std::byte{1}))}, 5s);
    BlobPool::for_copies().trim(); // the next one needs new blocks as well
    if (!r) co_return false;
    EXPECT_TRUE(r->size() == size && std::ranges::all_of(r->bytes(), [](std::byte b) { return b == std::byte{0xFE}; }));
    co_return true;
  });
  EXPECT_EQ(with_only_a_little, 0) << "a question without large data has failed";
}

TEST_P(OutOfFilesOnALink, ANewOneEachTime) {
  ServerOf<files::Api, Server> server(place(GetParam(), a_name()));
  Loop other;
  const std::string name = GetParam() + ", new";
  with_few_files(name.c_str(), other, [&]() -> Task<bool> {
    auto made = Link::to(server.address);
    if (!made) co_return false;
    Link link = std::move(*made);
    const auto to = link.address<files::Api>("calc");
    TaskGroup running;
    running.spawn([](Link &l) -> Task<Result<void>> {
      co_await l.run();
      co_return Result<void>{};
    }(link));
    bool well = false;
    if (co_await link.ready(300ms)) {
      const auto r = co_await to.ask(files::Turn{Blob(std::vector<std::byte>(100'000, std::byte{1}))}, 5s);
      well = r && r->size() == 100'000;
    }
    link.close();
    (void)co_await running.join();
    co_return well;
  });
}

TEST(OutOfFiles, WebServerAndClient) {
  App app(1);
  app.set_signal_handling(false);
  app.get("/hello", [](const Request &, Response &r) { r.body("hello"); });
  std::thread serving([&] { EXPECT_TRUE(app.listen(0)); });
  ASSERT_TRUE(eventually([&] { return app.port() != 0; }));
  {
    Loop loop;
    FetchClient client;
    const std::string url = "http://127.0.0.1:" + std::to_string(app.port()) + "/hello";
    with_few_files("web", loop, [&]() -> Task<bool> {
      const auto r = co_await client.request(url).timeout(300ms).send();
      client.clear_pool(); // the next one has to connect as well
      co_return r && r->status() == 200 && r->body() == "hello";
    });
  }
  app.stop();
  serving.join();
}

TEST(OutOfFiles, SharedMemory) {
  Loop loop;
  int n = 0;
  with_few_files("shared memory", loop, [&]() -> Task<bool> {
    const std::string name = "oof" + std::to_string(::getpid()) + "." + std::to_string(++n);
    bool well = false;
    {
      auto channel = shm::SHMChannel<int>::create(name, 16);
      auto other = shm::SHMChannel<int>::open(name);
      if (channel && other && co_await (*channel)->send(5)) {
        const auto v = co_await (*other)->recv();
        well = v && **v == 5;
      }
    }
    (void)shm::SHMChannel<int>::unlink(name);
    co_return well;
  });
}

/// One who waits needs a file to be woken. Without it, it looks by itself.
TEST(OutOfFiles, WaitingInSharedMemory) {
  const std::string name = "oow" + std::to_string(::getpid());
  auto channel = shm::SHMChannel<int>::create(name, 16);
  ASSERT_TRUE(channel);
  auto other = shm::SHMChannel<int>::open(name);
  ASSERT_TRUE(other);
  Loop loop; // end before the channels: one who has sent may still be waking the other
  Loop there;
  int n = 0;
  with_few_files("waiting in shared memory", loop, [&]() -> Task<bool> {
    const int mine = ++n;
    there.d.spawn([](shm::SHMChannel<int> &c, int v) -> Task<void> {
      co_await sleep(5);
      (void)co_await c.send(v);
    }(**channel, mine));
    const auto v = co_await with_timeout((*other)->recv(), 5s);
    EXPECT_TRUE(v && *v && ***v == mine);
    co_return v && *v && ***v == mine;
  });
  (void)shm::SHMChannel<int>::unlink(name);
}
