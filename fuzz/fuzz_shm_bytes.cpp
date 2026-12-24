// What another process has written into the memory of an SHMReceiver, or SHMSender: every message must
// lie inside of it, and nothing may go on for ever.
#include <qbuem/shm/shm_byte_channel.hpp>

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unistd.h>

using namespace qbuem::shm;

namespace {
constexpr size_t kCapacity = 256;

/// Everybody has the memory at another address, but always at the beginning of a page.
bool inside(const std::byte *p, size_t n) {
  static const auto page = static_cast<uintptr_t>(::sysconf(_SC_PAGESIZE));
  const uintptr_t at = reinterpret_cast<uintptr_t>(p) % page;
  return at >= detail::ByteRing::kRing && at + n <= detail::ByteRing::kRing + kCapacity;
}
} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
  static const std::string name = "qfz" + std::to_string(::getpid());
  static SHMSender::Ptr first = [] {
    std::atexit([] { (void)SHMSender::unlink(name); });
    auto s = SHMSender::create(name, kCapacity);
    if (!s) std::abort();
    return std::move(*s);
  }();
  static SHMSegment seg = std::move(*SHMSegment::open(name));
  if (size < 16) return 0;
  auto &h = *static_cast<SHMBytesHeader *>(seg.base());
  auto *ring = static_cast<std::byte *>(seg.base()) + detail::ByteRing::kRing;
  uint64_t at[2];
  std::memcpy(at, data, sizeof at);
  h.head = at[0];
  h.tail = at[1];
  std::memset(ring, 0, kCapacity);
  std::memcpy(ring, data + 16, std::min(size - 16, kCapacity));

  auto in = SHMReceiver::open(name);
  if (!in) std::abort();
  for (int i = 0; i < 40; ++i) {
    const auto m = (*in)->try_recv();
    if (!m) break;
    if (!inside(m->bytes().data(), m->size())) std::abort();
  }
  in->reset();

  // Another sender takes over what is there.
  first.reset();
  auto out = SHMSender::create(name, kCapacity);
  if (!out) std::abort();
  for (size_t i = 0; i < 8; ++i)
    if (const auto room = (*out)->prepare(size * i % 120)) {
      if (!inside(room->data(), room->size())) std::abort();
      std::ranges::fill(*room, std::byte{1});
      (*out)->commit(room->size());
    }
  first = std::move(*out);
  return 0;
}
