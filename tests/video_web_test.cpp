// Control and stream over HTTP.

#include <qbuem/video/testing.hpp>
#include <qbuem/video/web.hpp>

#include <gtest/gtest.h>

#include <arpa/inet.h>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

using namespace qbuem;
using namespace std::chrono_literals;

namespace {

/// Sends a request and reads until the other side closes, or `enough` says so.
template <typename F>
std::string exchange(int port, const std::string &request, F enough) {
  const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  sockaddr_in a{};
  a.sin_family = AF_INET;
  a.sin_port = htons(static_cast<uint16_t>(port));
  a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  const timeval limit{.tv_sec = 20, .tv_usec = 0};
  (void)::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof(limit));
  std::string all;
  if (::connect(fd, reinterpret_cast<sockaddr *>(&a), sizeof(a)) == 0 &&
      ::send(fd, request.data(), request.size(), 0) == static_cast<ssize_t>(request.size())) {
    std::array<char, 65536> part{};
    for (ssize_t n = 0; !enough(all) && (n = ::recv(fd, part.data(), part.size(), 0)) > 0;) all.append(part.data(), static_cast<size_t>(n));
  }
  ::close(fd);
  return all;
}
std::string ask(int port, const std::string &method, const std::string &path, const std::string &body = {}) {
  return exchange(port, method + " " + path + " HTTP/1.1\r\nHost: x\r\nConnection: close\r\nContent-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body,
             [](const std::string &) { return false; });
}

} // namespace

TEST(VideoWeb, ControlsStreamAndSnapshot) {
  video::FakeSource camera;
  video::Panel panel;
  panel.add("camera", camera.controls());
  video::Broadcast live;
  App app(1);
  video::serve(app, "/video", panel, &live);
  std::thread server([&] { EXPECT_TRUE(app.listen(0)); });
  while (app.port() == 0) std::this_thread::sleep_for(1ms);
  const int port = app.port();

  EXPECT_NE(ask(port, "GET", "/video/controls").find(R"("name":"camera.exposure")"), std::string::npos);
  EXPECT_TRUE(ask(port, "PUT", "/video/controls/camera.exposure", "42\n").starts_with("HTTP/1.1 204"));
  EXPECT_EQ(camera.controls().get("exposure"), 42);
  EXPECT_TRUE(ask(port, "PUT", "/video/controls/camera.exposure", "4200").starts_with("HTTP/1.1 400"));
  EXPECT_TRUE(ask(port, "PUT", "/video/controls/camera.exposure", "").starts_with("HTTP/1.1 400"));
  EXPECT_TRUE(ask(port, "PUT", "/video/controls/camera.nothing", "1").starts_with("HTTP/1.1 404"));
  EXPECT_FALSE(ask(port, "POST", "/video/controls/camera.exposure", "7").starts_with("HTTP/1.1 2"));
  EXPECT_EQ(camera.controls().get("exposure"), 42);

  std::atomic<bool> over{false};
  std::thread pictures([&] {
    while (!over) {
      const auto p = std::make_shared<video::Packet>();
      p->bytes = {0xFF, 0xD8, 'q', 'b', 0xFF, 0xD9};
      live.publish(p);
      std::this_thread::sleep_for(2ms);
    }
  });
  const std::string one = ask(port, "GET", "/video/snapshot");
  EXPECT_TRUE(one.starts_with("HTTP/1.1 200"));
  EXPECT_TRUE(one.ends_with("\xFF\xD8qb\xFF\xD9"));
  const auto count = [](const std::string &s) {
    int n = 0;
    for (std::size_t at = 0; (at = s.find("\xFF\xD8qb\xFF\xD9", at)) != std::string::npos; ++at) ++n;
    return n;
  };
  const std::string many = exchange(port, "GET /video/stream HTTP/1.1\r\nHost: x\r\n\r\n", [&](const std::string &s) { return count(s) >= 5; });
  EXPECT_GE(count(many), 5);
  EXPECT_NE(many.find("multipart/x-mixed-replace; boundary=picture"), std::string::npos);
  EXPECT_NE(many.find("--picture\r\nContent-Type: image/jpeg\r\nContent-Length: 6\r\n\r\n"), std::string::npos);
  for (int i = 0; i < 5000 && live.viewers() != 0; ++i) std::this_thread::sleep_for(1ms);
  EXPECT_EQ(live.viewers(), 0U) << "who has gone does not look any more";
  over = true;
  pictures.join();
  live.close();
  EXPECT_TRUE(ask(port, "GET", "/video/snapshot").starts_with("HTTP/1.1 503"));
  app.stop();
  server.join();
}
