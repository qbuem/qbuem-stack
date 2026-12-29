// What another process has written into the memory of an SHMChannel and of an SHMPublisher: no message may lie outside of it,
// and nothing may go on for ever. What the messages say is worth nothing then, of course.
#include <qbuem/core/platform_reactor.hpp>
#include <qbuem/shm/shm_broadcast.hpp>
#include <qbuem/shm/shm_channel.hpp>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>
#include <unistd.h>

using namespace qbuem;
using namespace qbuem::shm;

namespace {
struct Item {
  std::array<uint64_t, 10> n;
};
uint64_t seen = 0;
void look_at(const Item &i) {
  for (const uint64_t n : i.n) seen += n; // so that ASan sees every byte
}

template <typename Source>
Task<void> receive(Source &from, int most) {
  while (most-- > 0) {
    const auto v = co_await from.recv();
    if (!v) co_return;
    if constexpr (std::is_same_v<Source, SHMSubscriber<Item>>) look_at(*v);
    else look_at(**v);
  }
}
Task<void> send(SHMChannel<Item> &to) {
  const Item i{};
  (void)co_await to.send(i);
}
} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
  static const std::string name = "qfr" + std::to_string(::getpid());
  static const bool cleans = std::atexit([] {
    (void)SHMChannel<Item>::unlink(name + "c");
    (void)SHMPublisher<Item>::unlink(name + "b");
  }) == 0;
  (void)cleans;
  static const std::unique_ptr<Reactor> reactor = make_reactor();
  if (Reactor::current() != reactor.get()) Reactor::set_current(reactor.get());

  auto a = SHMChannel<Item>::create(name + "c", 4);
  auto b = SHMChannel<Item>::open(name + "c");
  auto out = SHMPublisher<Item>::create(name + "b", 4);
  auto in = SHMSubscriber<Item>::open(name + "b", From::Oldest);
  auto channel = SHMSegment::open(name + "c");
  auto ring = SHMSegment::open(name + "b");
  if (!a || !b || !out || !in || !channel || !ring) std::abort();

  std::vector<Task<void>> waiting; // destroyed while they wait if nothing has come
  std::array<Item, 6> some{};
  for (int steps = 0; size >= 4 && steps < 60; ++steps) {
    const unsigned what = data[0] % 16;
    const SHMSegment &where = (data[0] & 0x80U) != 0 ? *channel : *ring;
    // Not the first words: they are read by open() alone, which does not believe them. And not who uses it, but for the end of the list.
    const size_t ring_at = &where == &*channel ? sizeof(SHMHeader) : sizeof(SHMBroadcastHeader);
    const size_t head_at = &where == &*channel ? offsetof(SHMHeader, closed) : offsetof(SHMBroadcastHeader, tail);
    const size_t head_end = &where == &*channel ? offsetof(SHMHeader, users) : offsetof(SHMBroadcastHeader, subscribers);
    const size_t choice = data[1] | data[2] << 8U;
    const size_t at = what % 2 == 0 ? ring_at + choice % (where.size() - ring_at) : head_at + choice % (head_end - head_at);
    const size_t n = std::min<size_t>({static_cast<size_t>(data[3]) % 33, size - 4, where.size() - at});
    data += 4, size -= 4;
    switch (what) {
    case 0: case 1: case 2: case 3:
      std::memcpy(static_cast<std::byte *>(where.base()) + at, data, n);
      data += n, size -= n;
      break;
    case 4: seen += (*a)->try_send(some[0]) ? 1 : 0; break;
    case 5: seen += (*b)->send_batch(some); break;
    case 6: if (const auto v = (*b)->try_recv()) look_at(**v); break;
    case 7: seen += (*a)->try_recv_batch(some); break;
    case 8: (*out)->publish(some[1]); break;
    case 9: if (const auto v = (*in)->try_recv()) look_at(*v); break;
    case 10: if (const auto v = (*in)->try_recv_latest()) look_at(*v); break;
    case 11: waiting.push_back(receive(**b, 5)); (void)waiting.back().resume(); break;
    case 12: waiting.push_back(send(**a)); (void)waiting.back().resume(); break;
    case 13: (void)reactor->poll(0); break;
    case 14: if (!waiting.empty()) waiting.erase(waiting.begin()); break;
    default:
      if ((choice & 1U) != 0) { // one that comes later, and one that finds a ring from before
        if (const auto c = SHMChannel<Item>::open_or_create(name + "c", 4); c && (*c)->try_recv()) ++seen;
      } else if (const auto s = SHMSubscriber<Item>::open(name + "b", From::Oldest); s && (*s)->try_recv()) {
        ++seen;
      }
      break;
    }
    seen += (*a)->size_approx() + (*in)->lost();
  }
  { // it receives what there is, and ends
    auto last = receive(**in, 100);
    (void)last.resume();
    (*in)->stop();
    for (int i = 0; i < 2000 && !last.await_ready(); ++i) (void)reactor->poll(1);
    if (!last.await_ready()) std::abort();
  }
  waiting.clear();
  a->reset();
  b->reset();
  in->reset();
  out->reset();
  (void)SHMChannel<Item>::unlink(name + "c");
  (void)SHMPublisher<Item>::unlink(name + "b");
  return 0;
}
