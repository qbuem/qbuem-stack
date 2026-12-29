// Channels, with whatever senders and receivers do, also when they are destroyed while they wait: what was taken by the
// channel arrives once, and nobody waits if there is something for him.
#include <qbuem/channel/async_channel.hpp>
#include <qbuem/channel/priority_channel.hpp>
#include <qbuem/channel/spsc_channel.hpp>
#include <qbuem/qbuem_stack.hpp>

#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <optional>
#include <vector>

using namespace qbuem;
using Clock = std::chrono::steady_clock;

namespace {
void require(bool ok, int line = __builtin_LINE()) {
  if (ok) return;
  std::fprintf(stderr, "line %d\n", line);
  std::abort();
}

enum class Fate : uint8_t { OnItsWay, Taken, Refused, Unknown, Arrived };

template <typename Channel, size_t kPeers>
struct World {
  using Item = std::unique_ptr<size_t>; // so that one that is lost or doubled is noticed by the sanitizer, too
  struct Peer {
    std::optional<Task<void>> task;
    bool waits = false;
    size_t item = 0;
  };
  Reactor &r;
  Channel channel;
  std::vector<Fate> fates;
  std::array<Peer, kPeers> senders;
  std::array<Peer, kPeers> receivers;

  World(Reactor &reactor, size_t capacity) : r(reactor), channel(capacity) {}

  void arrived(const Item &i) {
    require(i != nullptr && *i < fates.size());
    Fate &f = fates[*i];
    require(f == Fate::Taken || f == Fate::OnItsWay || f == Fate::Unknown);
    f = Fate::Arrived;
  }
  size_t make() {
    fates.push_back(Fate::OnItsWay);
    return fates.size() - 1;
  }
  void told(size_t item, bool taken) {
    Fate &f = fates[item];
    if (taken) require(f == Fate::OnItsWay || f == Fate::Arrived);
    else require(f == Fate::OnItsWay);
    if (f == Fate::OnItsWay) f = taken ? Fate::Taken : Fate::Refused;
  }
  static Task<void> send(World &w, Peer &me) {
    const bool ok = (co_await w.channel.send(std::make_unique<size_t>(me.item))).has_value();
    w.told(me.item, ok);
    require(ok || w.channel.is_closed());
    me.waits = false;
  }
  static Task<void> receive(World &w, Peer &me, std::optional<Clock::time_point> until) {
    std::optional<Item> i;
    if constexpr (requires { w.channel.recv_until(*until); }) {
      if (until) i = co_await w.channel.recv_until(*until);
      else i = co_await w.channel.recv();
    } else {
      i = co_await w.channel.recv();
    }
    if (i) w.arrived(*i);
    else require(w.channel.is_closed() || (until && Clock::now() >= *until));
    me.waits = false;
  }

  void settle() {
    for (int quiet = 0; quiet < 3;) quiet = r.poll(0).value_or(0) == 0 ? quiet + 1 : 0;
  }
  void check() {
    settle();
    for (const Peer &p : receivers) require(!p.waits || channel.size_approx() == 0);
    if constexpr (!std::is_same_v<Channel, PriorityChannel<Item>>)
      for (const Peer &p : senders) require(!p.waits || channel.size_approx() >= channel.capacity());
  }

  void run(const uint8_t *next, const uint8_t *end) {
    const auto byte = [&]() -> uint8_t { return next < end ? *next++ : 0; };
    while (next < end) {
      const uint8_t what = byte();
      Peer &s = senders[(what >> 4U) % kPeers];
      Peer &q = receivers[(what >> 4U) % kPeers];
      switch (what & 15U) {
      case 0:
      case 1:
      case 2:
        if (s.waits) break;
        s.item = make();
        s.waits = true;
        s.task.emplace(send(*this, s));
        s.task->start();
        break;
      case 3:
      case 4:
      case 5:
        if (q.waits) break;
        q.waits = true;
        q.task.emplace(receive(*this, q, std::nullopt));
        q.task->start();
        break;
      case 6:
        if (q.waits) break;
        q.waits = true;
        q.task.emplace(receive(*this, q, Clock::now() + std::chrono::microseconds(byte())));
        q.task->start();
        break;
      case 7:
      case 8: // gone while it waits, or when it has just been woken
        if (!s.waits) break;
        s.task.reset();
        s.waits = false;
        if (fates[s.item] == Fate::OnItsWay) fates[s.item] = Fate::Unknown;
        break;
      case 9:
      case 10:
        q.task.reset();
        q.waits = false;
        break;
      case 11: {
        if (kPeers == 1 && s.waits) break; // that is the only sender
        const size_t item = make();
        told(item, channel.try_send(std::make_unique<size_t>(item)));
        break;
      }
      case 12:
        if (kPeers == 1 && q.waits) break;
        if (auto i = channel.try_recv()) arrived(*i);
        break;
      case 13:
        if (byte() < 20) channel.close();
        break;
      case 14: check(); break;
      default: (void)r.poll(0);
      }
    }
    check();
    channel.close();
    settle();
    for (const Peer &p : senders) require(!p.waits);
    for (const Peer &p : receivers) require(!p.waits);
    while (auto i = channel.try_recv()) arrived(*i);
    for (const Fate f : fates) require(f == Fate::Arrived || f == Fate::Refused || f == Fate::Unknown);
  }
};
} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
  if (size < 2) return 0;
  static const std::array<std::unique_ptr<Reactor>, 2> reactors{make_reactor(ReactorKind::Default), make_reactor(ReactorKind::IoUring)}; // or twice the same
  Reactor *const reactor = reactors[size > 0 && (data[size - 1] & 1U) != 0 ? 1 : 0].get();
  if (Reactor::current() != reactor) Reactor::set_current(reactor);
  using Item = std::unique_ptr<size_t>;
  const size_t capacity = 1 + (data[0] >> 2U) % 5U;
  const auto go = [&]<typename W>(std::type_identity<W>) {
    W w(*reactor, capacity);
    w.run(data + 1, data + size);
  };
  switch (data[0] & 3U) {
  case 0: go(std::type_identity<World<SpscChannel<Item>, 1>>{}); break;
  case 1: go(std::type_identity<World<PriorityChannel<Item>, 4>>{}); break;
  default: go(std::type_identity<World<AsyncChannel<Item>, 4>>{});
  }
  return 0;
}
