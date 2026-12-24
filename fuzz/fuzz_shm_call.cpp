// What another process has written into the memory of an SHMServer and its clients: no request and no
// answer may lie outside of it, and nothing may go on for ever.
#include <qbuem/core/reactor.hpp>
#include <qbuem/shm/shm_call.hpp>

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <string_view>
#include <vector>
#include <unistd.h>

using namespace qbuem;
using namespace qbuem::shm;

namespace {
constexpr SHMCallOptions kOptions{.calls = 3, .max_request = 40, .max_response = 56};

/// Looks at every byte, so that ASan sees them.
unsigned sum(std::string_view t) {
  unsigned n = 0;
  for (const char c : t) n += static_cast<unsigned char>(c);
  return n;
}
unsigned seen = 0;

Task<void> ask(SHMClient &client, std::string_view request) {
  if (const auto r = co_await client.call(request)) {
    if (r->size() > kOptions.max_response) std::abort();
    seen += sum(r->text());
  }
}
} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
  static const std::string name = "qfc" + std::to_string(::getpid());
  static const bool cleans = std::atexit([] { (void)SHMServer::unlink(name); }) == 0;
  (void)cleans;
  auto server = SHMServer::create(name, kOptions);
  if (!server) std::abort();
  auto client = SHMClient::open(name);
  if (!client) std::abort();
  auto seg = SHMSegment::open(name);
  if (!seg) std::abort();
  static const std::unique_ptr<Reactor> reactor = make_reactor();
  if (Reactor::current() != reactor.get()) Reactor::set_current(reactor.get());
  auto *memory = static_cast<std::byte *>(seg->base());

  // Each step: what to do, where, and bytes to write there. Not the pids: they decide only who is alive.
  const size_t from = offsetof(shm::detail::CallHeader, requested);
  size_t calls = 0;
  auto serves = (*server)->serve([&](std::string_view request) -> Result<std::string> {
    if (request.size() > kOptions.max_request) std::abort();
    if (++calls > 10'000) std::abort();
    seen += sum(request);
    return std::string(request) + "!";
  });
  (void)serves.resume(); // until there is nothing to do
  std::vector<Task<void>> asking; // destroyed while they wait if no answer has come
  for (int steps = 0; size >= 4 && steps < 30; ++steps) {
    const unsigned what = data[0] % 8;
    const size_t at = from + (data[1] | data[2] << 8U) % (seg->size() - from);
    const size_t n = std::min<size_t>({static_cast<size_t>(data[3]) % 49, size - 4, seg->size() - at});
    data += 4, size -= 4;
    if (what < 3) {
      std::memcpy(memory + at, data, n);
    } else if (what < 6) {
      asking.push_back(ask(**client, {reinterpret_cast<const char *>(data), n}));
      (void)asking.back().resume();
    } else if (what == 6) {
      (void)reactor->poll(0);
    } else if (!asking.empty()) {
      asking.erase(asking.begin());
    }
    data += n, size -= n;
  }
  asking.clear();
  (*server)->stop();
  for (int i = 0; i < 1000 && !serves.await_ready(); ++i) (void)reactor->poll(1);
  if (!serves.await_ready()) std::abort();
  client->reset();
  server->reset();
  (void)SHMServer::unlink(name);
  return 0;
}
