// The whole web server, from the socket to files on the disk, and a client that sends anything. Answers begin as answers do, no
// file outside of the directory is ever sent, and when the client has said all, the server comes to an end with it.
#include <qbuem/qbuem_stack.hpp>

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <netinet/in.h>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <sys/time.h>
#include <thread>
#include <unistd.h>

using namespace qbuem;

namespace {

constexpr std::string_view kSecret = "TOP-SECRET";

void require(bool ok, int line = __builtin_LINE()) {
  if (ok) return;
  std::fprintf(stderr, "line %d, errno %d\n", line, errno);
  std::abort();
}

struct Server {
  std::filesystem::path root = std::filesystem::temp_directory_path() / ("qfa" + std::to_string(::getpid()));
  App app{1};
  std::thread thread;
  Server() {
    std::filesystem::create_directories(root / "public" / "sub");
    std::ofstream(root / "secret.txt") << kSecret;
    std::ofstream(root / "public" / "a.txt") << std::string(3000, 'a');
    std::ofstream(root / "public" / "sub" / "empty.html") << "";
    app.set_signal_handling(false);
    app.set_max_body_size(5000);
    app.set_timeouts({.idle = 500, .read = 500, .write = 500});
    app.serve_static("/s", (root / "public").string());
    app.get("/", [](const Request &, Response &r) { r.body("root"); });
    app.get("/u/:id", [](const Request &q, Response &r) { r.body(q.param("id")); });
    app.post("/echo", [](const Request &q, Response &r) { r.header("X-Form", q.form("a")).body(q.body()); });
    app.get("/later/:id", AsyncHandler([](const Request &q, Response &r) -> Task<void> {
              co_await yield();
              r.header("X-Query", q.query("q")).body(q.cookie("c"));
            }));
    thread = std::thread([this] { require(app.listen(0).has_value()); });
    while (app.port() == 0) std::this_thread::yield();
  }
  ~Server() {
    app.stop();
    thread.join();
    std::filesystem::remove_all(root);
  }
};

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
  static Server server;
  if (size == 0) return 0;
  const uint8_t how = *data++;
  --size;

  const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  require(fd >= 0);
  sockaddr_in to{};
  to.sin_family = AF_INET;
  to.sin_port = htons(server.app.port());
  to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  const linger now{.l_onoff = 1, .l_linger = 0}; // no port that waits
  ::setsockopt(fd, SOL_SOCKET, SO_LINGER, &now, sizeof(now));
  const timeval limit{.tv_sec = 4, .tv_usec = 0};
  ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof(limit));
#ifdef SO_NOSIGPIPE
  const int on = 1;
  ::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof(on));
  constexpr int kFlags = 0;
#else
  constexpr int kFlags = MSG_NOSIGNAL;
#endif
  if (::connect(fd, reinterpret_cast<const sockaddr *>(&to), sizeof(to)) != 0) { // libFuzzer has a signal of its own
    require(errno == EINTR);
    ::close(fd);
    return 0;
  }
  // In one piece or in two.
  const size_t first = (how & 1U) != 0 ? size / 2 : size;
  bool sent = ::send(fd, data, first, kFlags) == static_cast<ssize_t>(first);
  if (sent && first < size) {
    std::this_thread::yield();
    sent = ::send(fd, data + first, size - first, kFlags) == static_cast<ssize_t>(size - first);
  }
  if ((how & 6U) != 0) { // otherwise it goes away and leaves the answer
    ::shutdown(fd, SHUT_WR);
    std::string all;
    char part[4096];
    ssize_t n = 0;
    while ((n = ::recv(fd, part, sizeof(part), 0)) > 0 || (n < 0 && errno == EINTR)) all.append(part, static_cast<size_t>(std::max<ssize_t>(n, 0)));
    require(n == 0 || (errno != EAGAIN && errno != EWOULDBLOCK)); // it has not ended the connection
    const bool is_http2 = std::string_view(reinterpret_cast<const char *>(data), size).starts_with("PRI * HTTP/2.0");
    if (!all.empty() && !is_http2) require(all.starts_with("HTTP/1."));
    if (std::string_view(reinterpret_cast<const char *>(data), size).find(kSecret) == std::string_view::npos) require(!all.contains(kSecret));
  }
  ::close(fd);
  return 0;
}
