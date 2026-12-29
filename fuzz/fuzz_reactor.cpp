// What a reactor is asked to do, in any order, also by what it runs: everything runs once, nothing that was taken back
// runs, no timer comes too early, and an fd that is ready is reported.
#include <qbuem/qbuem_stack.hpp>

#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <memory>
#include <unistd.h>

using namespace qbuem;
using Clock = std::chrono::steady_clock;

namespace {
void require(bool ok, int line = __builtin_LINE()) {
  if (ok) return;
  std::fprintf(stderr, "line %d\n", line);
  std::abort();
}

struct World;
struct Item : Reactor::Soon {
  World *world = nullptr;
  bool is_there = false;
  Item() {
    run_ = [](Reactor::Soon *s) { static_cast<Item *>(s)->run(); };
  }
  void run();
};
struct Timer {
  int id = -1;
  Clock::time_point due;
};
struct Pipe {
  std::array<int, 2> fd{-1, -1};
  size_t in = 0;     // bytes that nobody has read
  bool waits = false;
  uint64_t ticket = 0;
};

struct World {
  Reactor &r;
  const uint8_t *next;
  const uint8_t *end;
  std::array<Item, 12> items;
  std::array<Timer, 8> timers;
  std::array<Pipe, 3> pipes;
  int posts = 0;
  int depth = 0;

  World(Reactor &reactor, const uint8_t *data, size_t size) : r(reactor), next(data), end(data + size) {
    for (Item &i : items) i.world = this;
    for (Pipe &p : pipes) {
      require(::pipe(p.fd.data()) == 0);
      ::fcntl(p.fd[0], F_SETFL, O_NONBLOCK);
      ::fcntl(p.fd[1], F_SETFL, O_NONBLOCK);
    }
  }
  World(const World &) = delete;
  World &operator=(const World &) = delete;
  ~World() {
    for (Pipe &p : pipes) {
      r.forget(p.fd[0]);
      ::close(p.fd[0]);
      ::close(p.fd[1]);
    }
  }
  uint8_t byte() { return next < end ? *next++ : 0; }

  void ready(Pipe &p) {
    require(p.waits);
    std::array<char, 4> b{};
    const ssize_t n = ::read(p.fd[0], b.data(), 1 + byte() % 4U);
    if (n < 0) return; // reported once too often is no error
    require(static_cast<size_t>(n) <= p.in);
    p.in -= static_cast<size_t>(n);
    if ((byte() & 1U) != 0) return; // stays registered. With what is left in it: see the end of step()
    (void)r.unregister_event(p.fd[0], EventType::Read);
    p.waits = false;
  }

  /// One thing, from outside or from a callback.
  void step() {
    const uint8_t what = byte();
    const uint8_t which = byte();
    Item &i = items[which % items.size()];
    Timer &t = timers[which % timers.size()];
    Pipe &p = pipes[which % pipes.size()];
    switch (what % 10) {
    case 0:
    case 1:
    case 2:
      if (i.is_there) break;
      i.is_there = true;
      if (what % 10 == 0) r.run_soon(&i);
      else if (what % 10 == 1) r.run_next_turn(&i);
      else r.run_soon_from_any(&i);
      break;
    case 3: // also what is not there
      r.cancel_soon(&i);
      i.is_there = false;
      break;
    case 4: {
      if (t.id >= 0) break;
      const std::chrono::microseconds delay(byte() * 4);
      t.due = Clock::now() + delay;
      const auto id = r.register_timer(delay, [this, &t](int) {
        require(t.id >= 0 && Clock::now() >= t.due);
        t.id = -1;
        inside();
      });
      require(id.has_value());
      t.id = *id;
      break;
    }
    case 5:
      if (t.id < 0) break;
      require(r.unregister_timer(t.id).has_value());
      t.id = -1;
      break;
    case 6:
      if (p.in < 1000 && ::write(p.fd[1], "x", 1) == 1) ++p.in;
      break;
    case 7: {
      const auto f = [this, &p](int) {
        ready(p);
        inside();
      };
      if ((which & 0x80U) != 0) {
        p.ticket = 0;
        require(r.register_event(p.fd[0], EventType::Read, f).has_value());
      } else {
        // Only somebody who has found it empty may wait with a ticket.
        std::array<char, 64> b{};
        for (ssize_t n = 0; (n = ::read(p.fd[0], b.data(), b.size())) > 0;) p.in -= static_cast<size_t>(n);
        require(r.wait_event(p.fd[0], EventType::Read, f, p.ticket).has_value());
      }
      p.waits = true;
      break;
    }
    case 8:
      (void)r.unregister_event(p.fd[0], EventType::Read);
      p.waits = false;
      break;
    default:
      ++posts;
      r.post([this] {
        --posts;
        inside();
      });
    }
  }
  void inside() {
    if (depth > 0) return;
    ++depth;
    for (int n = byte() % 4; n > 0; --n) step();
    --depth;
  }

  void run() {
    while (next < end) {
      step();
      if (byte() % 4 == 0) require(r.poll(0).has_value());
    }
    // From now on nothing new. All that is there has to come, and what is written now has to be seen.
    for (Pipe &p : pipes)
      if (p.waits && p.in < 1000 && ::write(p.fd[1], "x", 1) == 1) ++p.in;
    const auto left = [this] {
      if (posts != 0) return true;
      for (const Item &i : items)
        if (i.is_there) return true;
      for (const Timer &t : timers)
        if (t.id >= 0) return true;
      return false;
    };
    const auto until = Clock::now() + std::chrono::seconds(4);
    std::array<bool, 3> waited{};
    for (size_t k = 0; k < pipes.size(); ++k) waited[k] = pipes[k].waits;
    std::array<size_t, 3> before{};
    for (size_t k = 0; k < pipes.size(); ++k) before[k] = pipes[k].in;
    const auto unseen = [&] {
      for (size_t k = 0; k < pipes.size(); ++k)
        if (waited[k] && pipes[k].waits && pipes[k].in == before[k]) return true;
      return false;
    };
    while (left() || unseen()) {
      require(Clock::now() < until);
      require(r.poll(1).has_value());
    }
    for (int k = 0; k < 3; ++k) require(r.poll(0).has_value());
  }
};
void Item::run() {
  require(is_there);
  is_there = false;
  world->inside();
}
} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
  static const std::array<std::unique_ptr<Reactor>, 2> reactors{make_reactor(ReactorKind::Default), make_reactor(ReactorKind::IoUring)}; // or twice the same
  Reactor *const reactor = reactors[size > 0 && (data[size - 1] & 1U) != 0 ? 1 : 0].get();
  if (Reactor::current() != reactor) Reactor::set_current(reactor);
  World world(*reactor, data, size);
  world.run();
  return 0;
}
