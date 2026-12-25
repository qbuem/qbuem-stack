// What has to be right with the system below: serial lines, checkpoints on the disk, and threads that go first.

#include "faults.hpp"

#include <qbuem/core/awaiters.hpp>
#include <qbuem/core/cancel.hpp>
#include <qbuem/core/dispatcher.hpp>
#include <qbuem/core/thread.hpp>
#include <qbuem/io/serial_port.hpp>
#include <qbuem/pipeline/file_checkpoint.hpp>

#include <array>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <sys/resource.h>
#include <thread>
#include <vector>

using namespace qbuem;
using namespace std::chrono_literals;
using faults::Fault;

namespace {

template <typename F>
void in_reactor(F f) {
  Dispatcher d(1);
  bool finished = false;
  d.spawn([](F &body, Dispatcher &dispatcher, bool &done) -> Task<void> {
    co_await body(dispatcher);
    done = true;
    dispatcher.stop();
  }(f, d, finished));
  d.run();
  EXPECT_TRUE(finished);
}

/// The other end of a line: a terminal of the system.
struct Device {
  int fd = ::posix_openpt(O_RDWR | O_NOCTTY);
  std::string path;
  Device() {
    if (::grantpt(fd) == 0 && ::unlockpt(fd) == 0) path = ::ptsname(fd);
  }
  Device(const Device &) = delete;
  Device &operator=(const Device &) = delete;
  ~Device() { pull_out(); }
  void pull_out() {
    if (fd >= 0) ::close(std::exchange(fd, -1));
  }
  void send(std::string_view s) const { EXPECT_EQ(::write(fd, s.data(), s.size()), static_cast<ssize_t>(s.size())); }
};

struct Directory {
  std::string path = testing::TempDir() + "qd" + std::to_string(::getpid()) + "." + std::to_string(++count);
  Directory() = default;
  Directory(const Directory &) = delete;
  Directory &operator=(const Directory &) = delete;
  ~Directory() { std::filesystem::remove_all(path); }
  static inline int count = 0;
};
std::error_code system_error(int e) { return {e, std::system_category()}; }

} // namespace

TEST(SerialPort, BytesAsTheyAre) {
  in_reactor([](Dispatcher &) -> Task<void> {
    const Device device;
    auto port = SerialPort::open(device.path, {.baud = 9600});
    if (!port) {
      ADD_FAILURE() << port.error().message();
      co_return;
    }
    EXPECT_TRUE(port->is_open());
    // What a terminal would change or act on: ends of lines, ^C, ^D, ^S, ^Z, and zero.
    std::string all("a\r\nb\n\x03\x04\x13\x11\x1a\x7f\0\xff", 14);
    device.send(all);
    std::string got;
    std::array<std::byte, 64> buf{};
    while (got.size() < all.size()) {
      const auto n = co_await with_timeout(port->read(buf), 5s);
      if (!n) {
        ADD_FAILURE();
        co_return;
      }
      got.append(reinterpret_cast<const char *>(buf.data()), *n);
    }
    EXPECT_EQ(got, all);
    EXPECT_FALSE((co_await with_timeout(port->read(buf), 5ms)).has_value()) << "there is nothing more, and that is no end";

    EXPECT_TRUE(co_await port->write(std::as_bytes(std::span(all))));
    std::string there(all.size(), ' ');
    EXPECT_EQ(::read(device.fd, there.data(), there.size()), static_cast<ssize_t>(all.size()));
    EXPECT_EQ(there, all);
  });
}

TEST(SerialPort, WritesMoreThanFits) {
  in_reactor([](Dispatcher &) -> Task<void> {
    const Device device;
    auto port = SerialPort::open(device.path);
    const std::string all(200'000, 'x');
    std::size_t got = 0;
    std::jthread reader([&] {
      std::array<char, 1024> buf{};
      while (got < all.size()) {
        const ssize_t n = ::read(device.fd, buf.data(), buf.size());
        if (n <= 0) return;
        got += static_cast<std::size_t>(n);
      }
    });
    EXPECT_TRUE(co_await port->write(std::as_bytes(std::span(all))));
    reader.join();
    EXPECT_EQ(got, all.size());
  });
}

TEST(SerialPort, PulledOut) {
  in_reactor([](Dispatcher &) -> Task<void> {
    Device device;
    auto port = SerialPort::open(device.path);
    std::jthread later([&] {
      std::this_thread::sleep_for(5ms);
      device.pull_out();
    });
    std::array<std::byte, 8> buf{};
    const auto n = co_await with_timeout(port->read(buf), 5s);
    EXPECT_TRUE(n ? *n == 0 : n.error() == std::errc::io_error) << "it does not wait for ever";
    EXPECT_FALSE(co_await port->write(buf));
  });
}

TEST(SerialPort, Settings) {
  const Device device;
  using Parity = SerialOptions::Parity;
  struct Case {
    SerialOptions o;
    tcflag_t on;
    tcflag_t off;
  };
  for (const Case &c : std::vector<Case>{{{.stop_bits = 2, .parity = Parity::Odd}, CSTOPB | PARENB | PARODD, 0},
                                         {{.parity = Parity::Even}, PARENB, PARODD | CSTOPB},
                                         {{.baud = 230400, .hardware_flow_control = true}, CRTSCTS, PARENB}}) {
    auto port = SerialPort::open(device.path, c.o);
    ASSERT_TRUE(port) << "also after another one";
    termios t{};
    ASSERT_EQ(::tcgetattr(port->fd(), &t), 0);
#ifdef __linux__ // a terminal without a line has no parity there
    const tcflag_t known = ~static_cast<tcflag_t>(PARENB);
#else
    const tcflag_t known = ~static_cast<tcflag_t>(0);
#endif
    EXPECT_EQ(t.c_cflag & c.on & known, c.on & known);
    EXPECT_EQ(t.c_cflag & c.off, 0U);
    if (c.o.baud == 230400) EXPECT_EQ(::cfgetospeed(&t), static_cast<speed_t>(B230400));
  }
}

TEST(SerialPort, Refused) {
  const Device device;
  for (const SerialOptions &o : std::vector<SerialOptions>{{.baud = 12345}, {.data_bits = 4}, {.data_bits = 9}, {.stop_bits = 0}, {.stop_bits = 3}})
    EXPECT_EQ(SerialPort::open(device.path, o).error(), std::errc::invalid_argument);
  EXPECT_EQ(SerialPort::open("/dev/there-is-no-such-line").error(), std::errc::no_such_file_or_directory);
  EXPECT_EQ(SerialPort::open("/dev/null").error().category(), std::system_category()) << "no serial line";
  const Fault f("tcflush", EIO);
  EXPECT_EQ(SerialPort::open(device.path).error(), system_error(EIO));
}

TEST(SerialPort, Moves) {
  const Device a;
  const Device b;
  SerialPort p;
  EXPECT_FALSE(p.is_open());
  p = std::move(*SerialPort::open(a.path));
  const int first = p.fd();
  p = std::move(*SerialPort::open(b.path));
  EXPECT_TRUE(p.is_open());
  EXPECT_NE(p.fd(), first);
  SerialPort &same = p;
  p = std::move(same);
  EXPECT_TRUE(p.is_open());
  const SerialPort q(std::move(p));
  EXPECT_TRUE(q.is_open());
}

// ── Checkpoints ──────────────────────────────────────────────────────────────

TEST(FileCheckpoint, IsStillThere) {
  const Directory dir;
  in_reactor([&](Dispatcher &) -> Task<void> {
    for (const bool sync : {true, false}) {
      const auto before = std::chrono::system_clock::now() - 1s;
      {
        FileCheckpointStore store(dir.path, sync);
        EXPECT_TRUE(co_await store.save("a", 1, "{}"));
        EXPECT_TRUE(co_await store.save("a", 77, "{\"n\":\n 1}"));
        EXPECT_TRUE(co_await store.save("A", 5, "")); // for macOS that would be the same file
        EXPECT_TRUE(co_await store.save("../b/\xff", UINT64_MAX, std::string(20'000, 'x')));
      }
      FileCheckpointStore store(dir.path);
      const auto a = co_await store.load("a");
      EXPECT_TRUE(a.has_value());
      if (a) {
        EXPECT_EQ(a->offset, 77U);
        EXPECT_EQ(a->metadata_json, "{\"n\":\n 1}");
        EXPECT_GT(a->saved_at, before);
        EXPECT_LE(a->saved_at, std::chrono::system_clock::now());
      }
      const auto capital = co_await store.load("A");
      EXPECT_EQ(capital->offset, 5U);
      EXPECT_EQ(capital->metadata_json, "");
      const auto odd = co_await store.load("../b/\xff");
      EXPECT_EQ(odd->offset, UINT64_MAX);
      EXPECT_EQ(odd->metadata_json.size(), 20'000U);
      EXPECT_EQ((co_await store.load("c")).error(), std::errc::no_such_file_or_directory);
    }
    std::size_t files = 0;
    for ([[maybe_unused]] const auto &f : std::filesystem::directory_iterator(dir.path)) ++files;
    EXPECT_EQ(files, 3U) << "and nothing beside them";
  });
}

TEST(FileCheckpoint, WithoutAReactor) {
  const Directory dir;
  FileCheckpointStore store(dir.path, false);
  auto saved = store.save("a", 3, "x");
  while (!saved.start()) std::this_thread::sleep_for(1ms);
  SUCCEED();
}

TEST(FileCheckpoint, DamagedOnesAreRefused) {
  const Directory dir;
  in_reactor([&](Dispatcher &) -> Task<void> {
    FileCheckpointStore store(dir.path);
    EXPECT_TRUE(co_await store.save("a", 1234, "{\"some\":\"thing\"}"));
    const std::string path = dir.path + "/a.checkpoint";
    std::string good;
    {
      std::ifstream in(path, std::ios::binary);
      good.assign(std::istreambuf_iterator<char>(in), {});
    }
    const auto put = [&](const std::string &s) { std::ofstream(path, std::ios::binary | std::ios::trunc) << s; };
    for (std::size_t n = 0; n < good.size(); ++n) {
      put(good.substr(0, n));
      const auto r = co_await store.load("a");
      EXPECT_FALSE(r.has_value()) << n;
      if (!r) EXPECT_EQ(r.error(), std::errc::bad_message);
      std::string other = good;
      other[n] = static_cast<char>(other[n] ^ 1);
      put(other);
      EXPECT_FALSE((co_await store.load("a")).has_value()) << n;
    }
    // The sum is right, and what it is of makes no sense.
    const auto with_sum = [](const std::string &rest) {
      uint64_t h = 0xCBF2'9CE4'8422'2325;
      for (const char c : rest) h = (h ^ static_cast<unsigned char>(c)) * 0x100'0000'01B3;
      return "qbuem-checkpoint 1\n" + std::to_string(h) + "\n" + rest;
    };
    for (const char *rest : {"", "x 1\n", "1\n", "1 x\n", "1 2", "99999999999999999999999 1\n"}) {
      put(with_sum(rest));
      EXPECT_FALSE((co_await store.load("a")).has_value()) << rest;
    }
    put(with_sum("8 9\nhello"));
    EXPECT_EQ((co_await store.load("a"))->metadata_json, "hello");
    EXPECT_TRUE(co_await store.save("a", 2, "")) << "it can be replaced";
    EXPECT_EQ((co_await store.load("a"))->offset, 2U);
  });
}

TEST(FileCheckpoint, WhenTheDiskFails) {
  const Directory dir;
  in_reactor([&](Dispatcher &) -> Task<void> {
    FileCheckpointStore store(dir.path);
    EXPECT_TRUE(co_await store.save("a", 1, "one"));
    const auto still_one = [&]() -> Task<void> {
      EXPECT_EQ((co_await store.load("a"))->offset, 1U);
      EXPECT_FALSE(std::filesystem::exists(dir.path + "/a.checkpoint.new")) << "nothing is left";
    };
    for (const char *call : {"rename", "close"}) {
      const Fault f(call, EIO);
      EXPECT_EQ((co_await store.save("a", 2, "two")).error(), system_error(EIO)) << call;
      co_await still_one();
    }
#ifdef __APPLE__
    const Fault no_full_sync("fcntl", ENOTSUP, 0, 1000);
#endif
    {
      const Fault f("fsync", EIO);
      EXPECT_EQ((co_await store.save("a", 2, "two")).error(), system_error(EIO));
      co_await still_one();
    }
    {
      const Fault f("fsync", EIO, 1); // of the directory
      EXPECT_EQ((co_await store.save("a", 3, "three")).error(), system_error(EIO));
    }
    EXPECT_TRUE(co_await store.save("a", 4, "four"));
    EXPECT_EQ((co_await store.load("a"))->offset, 4U);

    FileCheckpointStore nowhere(dir.path + "/no/such/place");
    EXPECT_EQ((co_await nowhere.save("a", 1, "")).error(), std::errc::no_such_file_or_directory);
    EXPECT_EQ((co_await store.save(std::string(400, 'n'), 1, "")).error(), std::errc::filename_too_long);
    std::filesystem::create_directory(dir.path + "/d.checkpoint");
    EXPECT_EQ((co_await store.load("d")).error(), std::errc::is_a_directory);
  });
}

/// The last one that was called for wins, and there is always a whole one.
TEST(FileCheckpoint, AtTheSameTime) {
  const Directory dir;
  in_reactor([&](Dispatcher &d) -> Task<void> {
    const auto store = std::make_shared<FileCheckpointStore>(dir.path, false);
    EXPECT_TRUE(co_await store->save("a", 0, ""));
    int open = 0;
    for (uint64_t i = 1; i <= 200; ++i) {
      ++open;
      d.spawn_on(0, [](std::shared_ptr<FileCheckpointStore> s, uint64_t n, int &left) -> Task<void> {
        EXPECT_TRUE(co_await s->save("a", n, std::string(n * 50, 'x')));
        --left;
      }(store, i, open));
      if (i % 10 == 0) {
        const auto r = co_await store->load("a");
        EXPECT_TRUE(r.has_value());
        if (r) EXPECT_EQ(r->metadata_json.size(), r->offset * 50);
      }
    }
    while (open > 0) co_await sleep(1);
    EXPECT_EQ((co_await store->load("a"))->offset, 200U);
  });
}

TEST(FileCheckpoint, WithAPipeline) {
  const Directory dir;
  in_reactor([&](Dispatcher &d) -> Task<void> {
    const auto add = [](CheckpointedPipeline<int> &cp) { cp.pipeline().add_stage("same", [](int i) -> Result<int> { return i; }); };
    {
      CheckpointedPipeline<int> cp("numbers", std::make_shared<FileCheckpointStore>(dir.path));
      add(cp);
      EXPECT_FALSE(co_await cp.resume_from_checkpoint()) << "there is none yet";
      cp.pipeline().start(d);
      const auto out = cp.pipeline().output();
      for (int i = 0; i < 5; ++i) {
        EXPECT_TRUE(co_await cp.push_counted(i));
        EXPECT_TRUE((co_await out->recv()).has_value());
      }
      EXPECT_TRUE(co_await cp.save_checkpoint("{\"at\":5}"));
      cp.pipeline().stop();
    }
    CheckpointedPipeline<int> cp("numbers", std::make_shared<FileCheckpointStore>(dir.path));
    add(cp);
    EXPECT_TRUE(co_await cp.resume_from_checkpoint());
    EXPECT_EQ(cp.items_processed(), 5U);
  });
}

// ── Threads that go first ────────────────────────────────────────────────────

TEST(RealTime, AThread) {
  std::jthread([] {
    const std::error_code e = Thread::set_current_realtime({});
#ifdef __APPLE__
    EXPECT_FALSE(e) << e.message();
    EXPECT_EQ(Thread::set_current_realtime({.work = 0ns, .within = 0ns}), std::errc::invalid_argument);
#else
    // Only with a right that a test may not have.
    if (e) {
      EXPECT_EQ(e, std::errc::operation_not_permitted);
      return;
    }
    int policy = 0;
    sched_param p{};
    EXPECT_EQ(::pthread_getschedparam(::pthread_self(), &policy, &p), 0);
    EXPECT_EQ(p.sched_priority, 10);
    std::jthread([] { EXPECT_EQ(::sched_getscheduler(0), SCHED_OTHER) << "not handed on"; }).join();
    EXPECT_EQ(Thread::set_current_realtime({.priority = 1000}), std::errc::invalid_argument);
#endif
  }).join();
}

TEST(RealTime, ADispatcher) {
  for (const bool possible : {true, false}) {
    Dispatcher d(2);
#ifdef __APPLE__
    d.set_realtime(possible ? RealTime{} : RealTime{.work = 0ns, .within = 0ns});
#else
    d.set_realtime(possible ? RealTime{} : RealTime{.priority = 1000});
#endif
    EXPECT_FALSE(d.realtime_error());
    bool done = false;
    d.spawn([](Dispatcher &dispatcher, bool &ok) -> Task<void> {
      co_await sleep(1);
      ok = true;
      dispatcher.stop();
    }(d, done));
    d.run();
    EXPECT_TRUE(done) << "it runs in any case";
    if (!possible) EXPECT_TRUE(d.realtime_error());
#ifdef __APPLE__
    else EXPECT_FALSE(d.realtime_error());
#endif
  }
}
