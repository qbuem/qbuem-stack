// What another process has written into the memory of a SharedOutput or a SharedLiveOutput: no picture may lie outside of it, on
// either side, and nothing may go on for ever. Everything may be damaged here but the numbers of processes.
#include <qbuem/core/platform_reactor.hpp>
#include <qbuem/shm/shm_broadcast.hpp>
#include <qbuem/shm/shm_channel.hpp>
#include <qbuem/shm/shm_segment.hpp>
#include <qbuem/video/shared.hpp>
#include <qbuem/video/shared_live.hpp>
#include <qbuem/video/source.hpp>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <utility>
#include <vector>
#include <unistd.h>

using namespace qbuem;

namespace {
[[noreturn]] void wrong(int line) {
  std::fprintf(stderr, "line %d\n", line);
  std::abort();
}
uint64_t seen = 0;
void look_at(const video::Frame &f) {
  for (int i = 0; i < f.format().planes(); ++i) {
    const auto p = f.plane(static_cast<size_t>(i));
    for (uint32_t y = 0; y < p.rows; ++y) seen += static_cast<uint64_t>(p.row(y)[0]) + p.row(y)[p.row_bytes == 0 ? 0 : p.row_bytes - 1];
  }
}

struct Input {
  const uint8_t *data;
  size_t size;
  uint8_t next() {
    if (size == 0) return 0;
    --size;
    return *data++;
  }
  /// Up to 32 bytes, somewhere: often near the beginning. `spare`: where the numbers of processes are.
  void damage(const shm::SHMSegment &s, std::span<const std::pair<size_t, size_t>> spare) {
    size_t at = next() | static_cast<size_t>(next()) << 8U;
    if ((next() & 3U) == 0) at *= 16;
    at %= s.size();
    const size_t n = std::min<size_t>({next() % 33U, size, s.size() - at});
    for (size_t i = 0; i < n; ++i)
      if (std::ranges::none_of(spare, [&](const auto &p) { return at + i >= p.first && at + i < p.second; })) static_cast<uint8_t *>(s.base())[at + i] = data[i];
    data += n, size -= n;
  }
};

void pictures(Input &in, const std::string &name) {
  const video::Format format{.width = 10, .height = 6, .pixels = static_cast<video::Pixels>(in.next() % 7)};
  auto out = video::SharedOutput::create(name, format, 3);
  if (!out) wrong(__LINE__);
  auto from = video::open("shm:" + name, {.newest = (in.next() & 1U) != 0});
  if (!from) wrong(__LINE__);
  auto memory = shm::SHMSegment::open("qv." + name);
  if (!memory) wrong(__LINE__);
  constexpr std::array<std::pair<size_t, size_t>, 1> kWho{{{40, 40 + 2 * sizeof(shm::detail::User)}}};
  std::vector<video::Frame> kept;
  for (int steps = 0; in.size > 0 && steps < 40; ++steps) {
    switch (in.next() % 6) {
    case 0: in.damage(*memory, kWho); break;
    case 1:
      if (auto f = out->room()) {
        for (int i = 0; i < format.planes(); ++i)
          for (uint32_t y = 0; y < f.plane(static_cast<size_t>(i)).rows; ++y) std::memset(f.edit(static_cast<size_t>(i)).row(y), steps, f.plane(static_cast<size_t>(i)).row_bytes);
        (void)out->send(f);
      }
      break;
    case 2:
    case 3: {
      auto step = (*from)->next();
      if (step.await_ready())
        if (auto f = step.await_resume()) {
          look_at(*f);
          kept.push_back(std::move(*f));
        }
      break;
    }
    case 4:
      if (!kept.empty()) kept.erase(kept.begin());
      break;
    default: // one that comes later. There is one already, unless that has been damaged
      if (auto other = video::open("shm:" + name)) {
        auto step = (*other)->next();
        if (step.await_ready())
          if (const auto f = step.await_resume()) look_at(*f);
      }
      break;
    }
  }
}

void live(Input &in, const std::string &name, Reactor &reactor) {
  video::Live here({{.name = "a"}, {.name = "b"}});
  auto out = video::SharedLiveOutput::create(name, here, 16'384);
  if (!out) wrong(__LINE__);
  auto there = video::SharedLive::open(name);
  if (!there) wrong(__LINE__);
  std::array<Result<shm::SHMSegment>, 3> memory{shm::SHMSegment::open("ql." + name), shm::SHMSegment::open("qp." + name), shm::SHMSegment::open("qw." + name)};
  auto viewer = there->live().join();
  auto running = there->run();
  auto listening = out->run();
  (void)running.start();
  (void)listening.start();
  uint64_t number = 0;
  for (int steps = 0; in.size > 0 && steps < 40; ++steps) {
    switch (in.next() % 5) {
    case 0: in.damage(*memory[0], {}); break;
    case 1: { // the pieces: behind the list of those who read them
      constexpr std::array<std::pair<size_t, size_t>, 1> kWho{{{0, sizeof(shm::SHMBroadcastHeader)}}};
      in.damage(*memory[1], kWho);
      break;
    }
    case 2: {
      constexpr std::array<std::pair<size_t, size_t>, 1> kWho{{{0, sizeof(shm::SHMHeader)}}};
      in.damage(*memory[2], kWho);
      break;
    }
    case 3: {
      auto p = std::make_shared<video::Packet>();
      p->number = ++number;
      p->key = (in.next() & 1U) != 0;
      p->taken = video::Frame::Clock::now();
      p->bytes.assign(in.next() * 20U, static_cast<uint8_t>(steps));
      here.publish(in.next() % 2, std::move(p));
      break;
    }
    default: (void)reactor.poll(0); break;
    }
  }
  there->stop();
  out->stop();
  for (int i = 0; i < 3000 && !(running.await_ready() && listening.await_ready()); ++i) (void)reactor.poll(1);
  if (!running.await_ready() || !listening.await_ready()) wrong(__LINE__);
}

void clean(const std::string &name) {
  for (const char *p : {"qv.", "ql.", "qp."}) (void)shm::SHMSegment::unlink(p + name);
  for (const char *p : {"qn.", "qw."}) (void)shm::SHMChannel<int>::unlink(p + name);
}
} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
  static const std::string name = "f" + std::to_string(::getpid());
  static const bool cleans = std::atexit([] { clean(name); }) == 0;
  (void)cleans;
  static const std::unique_ptr<Reactor> reactor = make_reactor();
  if (Reactor::current() != reactor.get()) Reactor::set_current(reactor.get());
  Input in{data, size};
  if (in.next() % 3 != 0) pictures(in, name);
  else live(in, name, *reactor);
  clean(name);
  return 0;
}
