// WebSocket frames: what is decoded, encoded again and decoded again is the same; unmasking is
// its own inverse; cut frames are never accepted.
#include <qbuem/server/websocket_handler.hpp>
#include <qbuem/server/ws_server.hpp>

#include <cstdint>
#include <cstdlib>
#include <span>
#include <vector>

static void require(bool ok) {
  if (!ok) std::abort();
}

// The definition, byte by byte.
static bool utf8_reference(std::span<const uint8_t> s) {
  for (size_t i = 0; i < s.size();) {
    const uint8_t c = s[i];
    const size_t n = c < 0x80 ? 1 : (c >> 5) == 6 ? 2 : (c >> 4) == 14 ? 3 : (c >> 3) == 30 ? 4 : 0;
    if (n == 0 || i + n > s.size()) return false;
    uint32_t cp = n == 1 ? c : c & (0x7FU >> n);
    for (size_t k = 1; k < n; ++k) {
      if ((s[i + k] & 0xC0) != 0x80) return false;
      cp = cp << 6 | (s[i + k] & 0x3FU);
    }
    constexpr uint32_t kLeast[] = {0, 0, 0x80, 0x800, 0x10000};
    if (cp < kLeast[n] || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) return false;
    i += n;
  }
  return true;
}

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
  using H = qbuem::WebSocketHandler;
  std::span<const uint8_t> in(data, size);
  require(qbuem::ws_is_valid_utf8(data, size) == utf8_reference(in));
  while (!in.empty()) {
    size_t used = 0;
    const auto f = H::decode_frame(in, used);
    if (!f) {
      require(used == 0);
      break;
    }
    require(used >= 2 + f->payload.size() && used <= in.size());
    size_t none = 0;
    require(!H::decode_frame(in.first(used - 1), none));
    for (const bool mask : {false, true}) {
      const std::vector<uint8_t> again = H::encode_frame(*f, mask);
      const auto g = H::decode_frame(again, none);
      require(g && none == again.size() && g->payload == f->payload && g->opcode == f->opcode && g->fin == f->fin &&
              g->masked == mask);
    }
    in = in.subspan(used);
  }
  return 0;
}
