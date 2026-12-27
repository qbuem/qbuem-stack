#pragma once
// For the tests of links: threads with a reactor, and what both ends report.

#include "quiet_port.hpp"
#include "test.hpp"

#include <qbuem/core/dispatcher.hpp>
#include <qbuem/msg/link.hpp>

#include <algorithm>
#include <chrono>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

namespace link_test {

using namespace qbuem;
using namespace std::chrono_literals;

struct Log {
  auto writer() {
    return [this](LinkChange c, std::string_view text) {
      const std::lock_guard lock(mu);
      all.emplace_back(c, std::string(text));
    };
  }
  int count(LinkChange c) {
    const std::lock_guard lock(mu);
    return static_cast<int>(std::ranges::count_if(all, [c](const auto &e) { return e.first == c; }));
  }
  bool has(LinkChange c, std::string_view text) {
    const std::lock_guard lock(mu);
    return std::ranges::any_of(all, [&](const auto &e) { return e.first == c && e.second.find(text) != std::string::npos; });
  }
  std::mutex mu;
  std::vector<std::pair<LinkChange, std::string>> all;
};

template <typename Pred>
bool eventually(Pred p) {
  for (const auto end = std::chrono::steady_clock::now() + 20s; std::chrono::steady_clock::now() < end;) {
    if (p()) return true;
    std::this_thread::sleep_for(200us);
  }
  return p();
}

/// One thread with a reactor.
struct Loop {
  ~Loop() { end(); }
  void end() {
    if (!t.joinable()) return;
    EXPECT_EQ(d.drain(20s), 0U);
    d.stop();
    t.join();
  }
  template <typename F>
  void run(F f) {
    const auto done = std::make_shared<std::promise<void>>();
    const auto all = [](F &g, std::shared_ptr<std::promise<void>> p) -> Task<void> {
      co_await g();
      p->set_value();
    };
    d.spawn_on(0, all(f, done));
    ASSERT_TRUE(done->get_future().wait_for(40s) == std::future_status::ready);
  }
  Dispatcher d{1};
  std::thread t{[this] { d.run(); }};
};

/// Nothing on this thread goes on for so long. Returns when that has begun.
inline void hold_up(Loop &loop, std::chrono::milliseconds time) {
  std::promise<void> began;
  auto has_begun = began.get_future();
  loop.d.spawn_on(0, [](std::promise<void> p, std::chrono::milliseconds t) -> Task<void> {
    p.set_value();
    std::this_thread::sleep_for(t);
    co_return;
  }(std::move(began), time));
  has_begun.wait();
}

inline std::string a_name() {
  static int n = 0;
  return "ql" + std::to_string(::getpid()) + "." + std::to_string(++n);
}
/// `tcp6`: the server is only at the IPv6 address of this machine, and the clients ask for `localhost`, which has two.
inline std::vector<std::string> link_kinds() {
  std::vector<std::string> all{"tcp", "unix", "shm"};
  if (Door::listen("tcp:[::1]:0")) all.emplace_back("tcp6");
  return all;
}
inline std::string place(const std::string &kind, const std::string &name) {
  if (kind == "tcp6") return "tcp:[::1]:" + std::to_string(quiet_port()); // so nobody is at the other address
  if (kind == "tcp") return "tcp:127.0.0.1:0";
  if (kind == "unix") return "unix:/tmp/" + name;
  return "shm:" + name;
}

/// Where clients find it.
inline std::string address_of(const Door &door, const std::string &where) {
  if (!where.starts_with("tcp")) return where;
  return (where.starts_with("tcp:[") ? "tcp:localhost:" : "tcp:127.0.0.1:") + std::to_string(door.port());
}

template <typename Api, typename Module>
struct ServerOf {
  explicit ServerOf(const std::string &where, LinkOptions o = {}, size_t capacity = 64) : box(capacity) {
    if (!o.on_change) o.on_change = log.writer();
    auto d = Door::listen(where, std::move(o));
    EXPECT_TRUE(d) << d.error().message();
    if (!d) return;
    door.emplace(std::move(*d));
    door->open("calc", box.address());
    address = address_of(*door, where);
    loop.d.spawn_on(0, box.serve(module));
    loop.d.spawn_on(0, door->serve());
  }
  ~ServerOf() { end(); }
  void end() {
    box.close();
    if (door) door->close();
    loop.end();
  }
  Log log;
  Module module;
  Inbox<Api> box;
  std::optional<Door> door;
  std::string address;
  Loop loop;
};
template <typename Api>
struct ClientOf {
  explicit ClientOf(const std::string &where, LinkOptions o = {}) {
    if (!o.on_change) o.on_change = log.writer();
    auto l = Link::to(where, std::move(o));
    EXPECT_TRUE(l) << l.error().message();
    link.emplace(std::move(*l));
    to = link->address<Api>("calc");
    loop.d.spawn_on(0, link->run());
  }
  ~ClientOf() {
    link->close();
    loop.end();
  }
  Result<void> ready(std::chrono::milliseconds limit = 20s) {
    Result<void> r;
    loop.run([&]() -> Task<void> { r = co_await link->ready(limit); });
    return r;
  }
  Log log;
  std::optional<Link> link;
  Address<Api> to;
  Loop loop;
};
inline bool is(const auto &r, std::errc e) { return !r && r.error() == e; }

} // namespace link_test
