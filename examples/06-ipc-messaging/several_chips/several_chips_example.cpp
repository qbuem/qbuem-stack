/**
 * @file several_chips_example.cpp
 * @brief Work for the CPUs of several chips, one of which fails.
 *
 * Two processes stand for two boards that are connected by a network. Each has the same module, which looks for the brightest place
 * of a picture with all fast CPUs that it may use (`Team`). The third program sends them pictures:
 *
 *   Spread        one address for both. Whoever will be ready first gets the next picture
 *   repeatable    a picture that was with a chip when it failed goes to the other one
 *   RemoteClock   the times that a chip has written into its answer, as times of this program
 *   keep_order    several pictures at once in a pipeline, and the results in the order of the pictures
 *
 * On real boards only the text of the address is another one. The program checks what it shows and ends with 1 if something is wrong.
 */
#include <qbuem/core/awaiters.hpp>
#include <qbuem/core/dispatcher.hpp>
#include <qbuem/core/team.hpp>
#include <qbuem/msg.hpp>
#include <qbuem/pipeline/static_pipeline.hpp>

#include <array>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <future>
#include <iostream>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

using namespace qbuem;
using namespace std::chrono_literals;

constexpr size_t kSide = 1024;

namespace vision {
struct Found {
  int32_t picture, chip;
  uint32_t place;
  int64_t done_at; // by the clock of the chip
};
struct Find {
  using Answer = Found;
  static constexpr bool repeatable = true; // twice does no harm
  int32_t number;
  Blob picture;
};
using Api = Protocol<Find>;
} // namespace vision

// ---- A chip -----------------------------------------------------------------------------------

class Finder {
public:
  Finder(int32_t chip, Team &team) : chip_(chip), team_(&team) {}
  Task<Result<vision::Found>> on(vision::Find &m) {
    struct Best {
      std::byte value{};
      uint32_t place = 0;
    };
    const auto pixels = m.picture.bytes();
    const Best best = co_await team_->run([&] { // this thread goes on with the network
      return team_->reduce(pixels.size(), Best{}, [&](size_t from, size_t to) {
        Best b;
        for (size_t i = from; i < to; ++i) if (pixels[i] > b.value) b = {pixels[i], static_cast<uint32_t>(i)};
        return b;
      }, [](Best a, Best b) { return b.value > a.value ? b : a; });
    });
    co_return vision::Found{m.number, chip_, best.place, std::chrono::nanoseconds(std::chrono::steady_clock::now().time_since_epoch()).count()};
  }

private:
  int32_t chip_;
  Team *team_;
};

/// Never returns. Tells its port first.
[[noreturn]] void chip(int32_t number, int tell) {
  auto door = Door::listen("tcp:127.0.0.1:0");
  const uint16_t port = door ? door->port() : 0;
  if (::write(tell, &port, sizeof(port)) != sizeof(port) || port == 0) ::_exit(1);
  Team team({.threads = 2});
  Finder finder(number, team);
  ClockModule clock;
  Inbox<vision::Api> pictures(16);
  Inbox<ClockApi> questions;
  door->open("vision", pictures.address());
  door->open("clock", questions.address());
  Dispatcher threads(1);
  threads.spawn(pictures.serve(finder, 4));
  threads.spawn(questions.serve(clock));
  threads.spawn(door->serve());
  threads.run(); // until it is killed
  ::_exit(0);
}

struct Chip {
  explicit Chip(int32_t number) {
    std::array<int, 2> ends{};
    if (::pipe(ends.data()) != 0) return;
    pid = ::fork();
    if (pid == 0) chip(number, ends[1]);
    ::close(ends[1]);
    if (::read(ends[0], &port, sizeof(port)) != sizeof(port)) port = 0;
    ::close(ends[0]);
  }
  void kill() {
    if (pid <= 0) return;
    ::kill(pid, SIGKILL);
    ::waitpid(pid, nullptr, 0);
    pid = -1;
  }
  ~Chip() { kill(); }
  Chip(const Chip &) = delete;
  Chip &operator=(const Chip &) = delete;
  [[nodiscard]] std::string address() const { return "tcp:127.0.0.1:" + std::to_string(port); }
  pid_t pid = -1;
  uint16_t port = 0;
};

// ---- What happens -----------------------------------------------------------------------------

int failed = 0;
void check(std::string_view what, bool ok) {
  std::cout << (ok ? "ok   " : "FAIL ") << what << '\n';
  failed += ok ? 0 : 1;
}

uint32_t place_of(int32_t picture) { return static_cast<uint32_t>(picture) * 7919U % (kSide * kSide); }

int main() {
  for (const CpuGroup &g : cpu_groups())
    std::cout << "     " << g.count << (g.kind == CpuKind::Fast ? " fast" : " slow") << " CPUs share " << (g.cache >> 20U) << " MB\n";

  Chip front(0), rear(1); // before this program has threads
  check("two chips are there", front.port != 0 && rear.port != 0);
  if (failed != 0) return 1;

  Dispatcher threads(1);
  std::thread running([&] { threads.run(); });
  auto to_front = Link::to(front.address());
  auto to_rear = Link::to(rear.address());
  threads.spawn(to_front->run());
  threads.spawn(to_rear->run());

  Spread<vision::Api> spread;
  const auto front_vision = to_front->address<vision::Api>("vision");
  spread.add("front", front_vision);
  spread.add("rear", to_rear->address<vision::Api>("vision"));
  const RemoteClock front_time;
  std::stop_source stop;
  threads.spawn(front_time.run(to_front->address<ClockApi>("clock"), stop.get_token()));
  std::promise<bool> ready;
  threads.spawn([](const Link &a, const Link &b, std::promise<bool> &p) -> Task<void> {
    const auto first = co_await a.ready(10s);
    const auto second = co_await b.ready(10s);
    co_await sleep(50ms); // some answers of the clock
    p.set_value(first && second);
  }(*to_front, *to_rear, ready));
  check("both are connected", ready.get_future().get());

  // One picture, and when it was done.
  std::vector<std::byte> pixels(kSide * kSide, std::byte{10});
  pixels[place_of(1)] = std::byte{200};
  const auto asked = std::chrono::steady_clock::now();
  const auto one = front_vision.ask_blocking(vision::Find{.number = 1, .picture = Blob::copy_of(pixels)}, 5s);
  const auto answered = std::chrono::steady_clock::now();
  check("the front chip finds the place", one && one->place == place_of(1));
  const auto when = front_time.here(one ? one->done_at : 0);
  check("clock: it was done between question and answer", when && when->time + when->within >= asked && when->time - when->within <= answered);
  if (when) std::cout << "     its clock is known to " << std::chrono::duration<double, std::micro>(when->within).count() << " us\n";

  // Many, four at a time. One chip fails in the middle.
  std::vector<vision::Found> found;
  struct Keep {
    std::vector<vision::Found> *to;
    static Result<void> init() { return {}; }
    Task<Result<void>> sink(const vision::Found &f) {
      to->push_back(f);
      co_return Result<void>{};
    }
  };
  std::atomic<int> errors{0};
  auto line = PipelineBuilder<int32_t>()
                  .add<vision::Found>([to = spread.address()](int32_t n) -> Task<Result<vision::Found>> {
                    std::vector<std::byte> p(kSide * kSide, std::byte{10});
                    p[place_of(n)] = std::byte{200};
                    co_return co_await to.ask(vision::Find{.number = n, .picture = Blob::copy_of(p)}, 10s);
                  }, {.min_workers = 4, .channel_cap = 4, .keep_order = true, .on_error = [&](std::error_code, const Context &) { ++errors; }})
                  .with_sink(Keep{&found})
                  .build();
  check("the pipeline starts", line.start(threads).has_value());
  std::promise<void> done;
  threads.spawn([](auto &to, Chip &fails, std::promise<void> &d) -> Task<void> {
    for (int32_t i = 0; i < 200; ++i) {
      (void)co_await to.push(i);
      if (i == 100) ::kill(fails.pid, SIGKILL);
    }
    co_await to.drain();
    d.set_value();
  }(line, rear, done));
  done.get_future().wait();

  bool in_order = found.size() == 200;
  bool right = in_order;
  std::array<int, 2> by{};
  for (size_t i = 0; i < found.size(); ++i) {
    in_order = in_order && found[i].picture == static_cast<int32_t>(i);
    right = right && found[i].place == place_of(found[i].picture);
    ++by[static_cast<size_t>(found[i].chip)];
  }
  check("200 pictures, no error, although a chip has failed", found.size() == 200 && errors == 0);
  check("all in order", in_order);
  check("all right", right);
  check("both have worked", by[0] > 0 && by[1] > 0);
  std::cout << "     front " << by[0] << ", rear " << by[1] << '\n';
  for (const SpreadMember &m : spread.members())
    std::cout << "     " << m.name << ": " << m.answered << " answered, " << m.lost << " lost, usually " << std::chrono::duration<double, std::milli>(m.usual).count() << " ms\n";

  stop.request_stop();
  to_front->close();
  to_rear->close();
  check("all coroutines have ended", threads.drain(5s) == 0);
  running.join();
  return failed == 0 ? 0 : 1;
}
