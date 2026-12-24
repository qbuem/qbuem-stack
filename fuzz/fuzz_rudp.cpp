// Reliable UDP: two ends, and a network that does what the input says: deliver, lose, repeat, mix
// up, or change bytes. Nothing may crash, and as long as nothing was changed, every message arrives
// once and in order.
#include <qbuem/net/rudp.hpp>

#include <cstdlib>
#include <vector>

using namespace qbuem;
using namespace std::chrono_literals;

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
  if (size < 2) return 0;
  const RudpConfig config{.max_payload = 16, .window = size_t{2} << (data[0] % 6U), .max_message = 300, .ordered = (data[0] & 128U) == 0};
  auto now = rudp::Clock::time_point{1h};
  rudp::Link ends[2] = {{config, 1, 2, true, now}, {config, 2, 1, false, now}};
  std::vector<std::vector<std::byte>> air[2];
  uint32_t sent[2] = {0, 0};
  uint32_t got[2] = {0, 0};
  bool honest = true;
  std::vector<std::byte> buffer(ends[0].max_datagram());
  for (size_t i = 1; i + 1 < size; i += 2) {
    const unsigned e = data[i] & 1U;
    const uint8_t x = data[i + 1];
    auto &to = air[1 - e];
    switch (data[i] >> 1U & 7U) {
    case 0:
      if (ends[e].can_send() && !ends[e].is_closing()) {
        std::vector<std::byte> m(4 + x % 200, std::byte{x});
        std::memcpy(m.data(), &sent[e], 4);
        ++sent[e];
        ends[e].send(m);
      }
      break;
    case 1:
    case 2:
      for (int k = 0; k < 8; ++k) {
        const size_t n = ends[e].next_datagram(buffer.data(), now);
        if (n == 0) break;
        to.emplace_back(buffer.begin(), buffer.begin() + static_cast<long>(n));
      }
      break;
    case 3:
    case 4: // deliver one, maybe keep it for another time
      if (!air[e].empty()) {
        const size_t at = x % air[e].size();
        const auto d = air[e][at];
        if ((x & 128U) == 0) air[e].erase(air[e].begin() + static_cast<long>(at));
        rudp::Header h;
        if (const size_t head = h.decode(d); head != 0) ends[e].receive(h, std::span(d).subspan(head), now);
      }
      break;
    case 5:
      now += std::chrono::milliseconds(x * 4);
      if (ends[e].deadline() <= now) ends[e].on_time(now);
      break;
    case 6:
      if (!air[e].empty() && i + 3 < size) {
        auto &d = air[e][x % air[e].size()];
        d[data[i + 2] % d.size()] ^= std::byte{data[i + 3]};
        honest = false;
      }
      break;
    default:
      if (x == 255) ends[e].close();
      else if (!air[e].empty()) air[e].pop_back();
    }
    for (; ends[e].front() != nullptr; ends[e].pop()) {
      uint32_t n = 0;
      if (honest) std::memcpy(&n, ends[e].front()->data(), 4);
      if (honest && config.ordered && n != got[e]) std::abort();
      if (honest && got[e] >= sent[1 - e]) std::abort();
      ++got[e];
    }
  }
  return 0;
}
