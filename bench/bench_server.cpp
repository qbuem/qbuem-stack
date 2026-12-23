/**
 * @file bench/bench_server.cpp
 * @brief HTTP/1.1 over the loopback device: an App with one thread, and one thread with plain sockets.
 *
 *   bench_server [uring] [busy]      busy: the server looks for work for 1 ms before it sleeps
 *
 * In a round the client sends a request on every connection and then reads all answers. With one
 * connection the time of a round is the latency of a request, both system calls of the client included.
 */
#include <qbuem/compat/print.hpp>
#include <qbuem/qbuem_stack.hpp>

#include <algorithm>
#include <arpa/inet.h>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <new>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {
std::atomic<uint64_t> g_allocations{0};
} // namespace

void *operator new(size_t n) {
  g_allocations.fetch_add(1, std::memory_order_relaxed);
  if (void *p = std::malloc(n)) return p;
  throw std::bad_alloc();
}
void operator delete(void *p) noexcept { std::free(p); }
void operator delete(void *p, size_t) noexcept { std::free(p); }

using namespace qbuem;
using Clock = std::chrono::steady_clock;

namespace {

int connect_to(uint16_t port) {
  const int s = socket(AF_INET, SOCK_STREAM, 0);
  sockaddr_in a{};
  a.sin_family = AF_INET;
  a.sin_port = htons(port);
  a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  if (s < 0 || connect(s, reinterpret_cast<const sockaddr *>(&a), sizeof a) != 0) {
    std::perror("connect");
    std::exit(1);
  }
  const int on = 1;
  setsockopt(s, IPPROTO_TCP, TCP_NODELAY, &on, sizeof on);
  return s;
}

/// All answers of a path have the same size.
size_t size_of_answer(int s, std::string_view request) {
  std::string got(4096, '\0');
  if (write(s, request.data(), request.size()) < 0) std::exit(1);
  size_t n = 0;
  while (true) {
    const ssize_t r = read(s, got.data() + n, got.size() - n);
    if (r <= 0) std::exit(1);
    n += static_cast<size_t>(r);
    const std::string_view text(got.data(), n);
    const size_t end = text.find("\r\n\r\n");
    const size_t length = text.find("Content-Length: ");
    if (end != std::string_view::npos && length < end &&
        n == end + 4 + static_cast<size_t>(std::atoi(got.c_str() + length + 16)))
      return n;
  }
}

void measure(uint16_t port, std::string_view path, size_t connections, int rounds) {
  const std::string request = "GET " + std::string(path) +
                              " HTTP/1.1\r\nHost: localhost\r\nUser-Agent: bench/1.0\r\nAccept: */*\r\n"
                              "Accept-Encoding: gzip, deflate\r\n\r\n";
  std::vector<int> sockets;
  for (size_t i = 0; i < connections; ++i) sockets.push_back(connect_to(port));
  const size_t size = size_of_answer(sockets[0], request);

  std::vector<double> us;
  us.reserve(static_cast<size_t>(rounds));
  uint64_t allocations = 0;
  auto start = Clock::now();
  for (int i = -rounds / 10; i < rounds; ++i) {
    if (i == 0) {
      allocations = g_allocations;
      start = Clock::now();
    }
    const auto before = Clock::now();
    for (const int s : sockets)
      if (write(s, request.data(), request.size()) < 0) std::exit(1);
    char buffer[4096];
    for (const int s : sockets)
      for (size_t n = 0; n < size;) {
        const ssize_t r = read(s, buffer, std::min(sizeof buffer, size - n));
        if (r <= 0) std::exit(1);
        n += static_cast<size_t>(r);
      }
    if (i >= 0) us.push_back(std::chrono::duration<double, std::micro>(Clock::now() - before).count());
  }
  const double seconds = std::chrono::duration<double>(Clock::now() - start).count();
  const double requests = static_cast<double>(rounds) * static_cast<double>(connections);
  allocations = g_allocations - allocations;
  for (const int s : sockets) close(s);

  std::sort(us.begin(), us.end());
  const auto at = [&](double q) { return us[static_cast<size_t>(q * static_cast<double>(us.size() - 1))]; };
  std::println("  {:<8} {:4} connections: round p50 {:7.1f} us, p99 {:7.1f}, p99.9 {:7.1f} | {:8.0f} requests/s | "
               "{:.2f} allocations/request",
               path, connections, at(0.5), at(0.99), at(0.999), requests / seconds,
               static_cast<double>(allocations) / requests);
}

} // namespace

int main(int argc, char **argv) {
  const auto has = [&](std::string_view word) { return std::find(argv + 1, argv + argc, word) != argv + argc; };
  App app(1, has("uring") ? ReactorKind::IoUring : ReactorKind::Default);
  if (has("busy")) app.set_busy_poll(std::chrono::milliseconds(1));
  app.get("/", [](const Request &, Response &res) { res.header("Content-Type", "text/plain").body("hello"); });
  app.get("/u/:id", [](const Request &req, Response &res) { res.body("user " + std::string(req.param("id"))); });
  app.get("/co", [](const Request &, Response &res) -> Task<void> {
    res.body("hello");
    co_return;
  });
  std::thread server([&] {
    if (!app.listen(0)) std::exit(1);
  });
  while (app.port() == 0) std::this_thread::sleep_for(std::chrono::milliseconds(1));

  std::println("HTTP/1.1, loopback, one server thread, one client thread");
  for (const char *path : {"/", "/u/42", "/co"}) {
    measure(app.port(), path, 1, 40'000);
    measure(app.port(), path, 64, 2'000);
  }
  app.stop(0);
  server.join();
}
