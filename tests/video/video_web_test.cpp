// Control and stream over HTTP.

#include "test.hpp"

#include <qbuem/video/testing.hpp>
#include <qbuem/video/web.hpp>
#include <qbuem/video/web_live.hpp>

#include <arpa/inet.h>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

using namespace qbuem;
using namespace std::chrono_literals;

namespace {

/// With a time limit a signal ends it on Linux, in spite of SA_RESTART.
ssize_t receive(int fd, char *to, std::size_t n) {
  while (true)
    if (const ssize_t r = ::recv(fd, to, n, 0); r >= 0 || errno != EINTR) return r;
}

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
    for (ssize_t n = 0; !enough(all) && (n = receive(fd, part.data(), part.size())) > 0;) all.append(part.data(), static_cast<size_t>(n));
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

namespace {

/// A browser that has opened a WebSocket.
class Player {
public:
  Player(int port, const std::string &path) : fd_(::socket(AF_INET, SOCK_STREAM, 0)) {
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(static_cast<uint16_t>(port));
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    const timeval limit{.tv_sec = 20, .tv_usec = 0};
    (void)::setsockopt(fd_, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof(limit));
    EXPECT_EQ(::connect(fd_, reinterpret_cast<sockaddr *>(&a), sizeof(a)), 0);
    const std::string hello = "GET " + path + " HTTP/1.1\r\nHost: x\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Version: 13\r\n"
                                              "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n\r\n";
    (void)::send(fd_, hello.data(), hello.size(), 0);
    std::string head;
    while (!head.ends_with("\r\n\r\n")) {
      const auto c = bytes(1);
      if (c.empty()) break;
      head += c;
    }
    EXPECT_TRUE(head.starts_with("HTTP/1.1 101")) << head;
  }
  ~Player() { ::close(fd_); }
  Player(const Player &) = delete;
  Player &operator=(const Player &) = delete;

  void say(const std::string &text) const { // with a mask of zeros
    std::string f{'\x81', static_cast<char>(0x80 | text.size()), 0, 0, 0, 0};
    f += text;
    (void)::send(fd_, f.data(), f.size(), 0);
  }
  /// The kind (1 text, 2 binary, 8 close, 0 nothing) and what is in it.
  std::pair<int, std::string> hear() const {
    const auto head = bytes(2);
    if (head.size() < 2) return {0, ""};
    std::size_t n = static_cast<uint8_t>(head[1]) & 0x7FU;
    if (n >= 126) {
      const auto more = bytes(n == 126 ? 2 : 8);
      n = 0;
      for (const char c : more) n = n << 8U | static_cast<uint8_t>(c);
    }
    return {head[0] & 0x0F, bytes(n)};
  }

private:
  [[nodiscard]] std::string bytes(std::size_t n) const {
    std::string s(n, 0);
    std::size_t have = 0;
    while (have < n) {
      const auto r = receive(fd_, s.data() + have, n - have);
      if (r <= 0) return {};
      have += static_cast<std::size_t>(r);
    }
    return s;
  }
  int fd_;
};

} // namespace

// The usual order in main(): the App ends first, with viewers that wait for the next picture.
TEST(VideoWeb, TheAppMayEndBeforeLive) {
  video::Live live({{.name = "a", .codec = video::Codec::H264}, {.name = "j", .codec = video::Codec::Jpeg}});
  video::Broadcast broadcast;
  video::Panel panel;
  std::vector<std::unique_ptr<Player>> players;
  std::thread stream;
  {
    App app(2);
    video::serve_live(app, "/live", live);
    video::serve(app, "/video", panel, &broadcast);
    std::thread server([&] { EXPECT_TRUE(app.listen(0)); });
    while (app.port() == 0) std::this_thread::sleep_for(1ms);
    for (int i = 0; i < 6; ++i) {
      players.push_back(std::make_unique<Player>(app.port(), "/live/ws"));
      players.back()->say("join codecs=h264");
    }
    stream = std::thread([port = app.port()] {
      (void)exchange(port, "GET /live/mjpeg HTTP/1.1\r\nHost: x\r\n\r\n", [](const std::string &) { return false; });
      (void)port;
    });
    for (int i = 0; i < 5000 && live.viewers() < 7; ++i) std::this_thread::sleep_for(1ms);
    EXPECT_EQ(live.viewers(), 7U);
    app.stop();
    server.join();
  }
  stream.join();
  EXPECT_EQ(live.viewers(), 0U);
  live.close();
}

TEST(VideoWeb, LiveForPlayers) {
  using video::Codec;
  video::Live live({{.name = "big", .codec = Codec::H264, .height = 720, .most_viewers = 1},
                    {.name = "small", .codec = Codec::H264, .height = 360, .most_viewers = 1},
                    {.name = "still", .codec = Codec::Jpeg, .height = 480, .most_viewers = 1}});
  App app(2);
  video::serve_live(app, "/live", live);
  std::thread server([&] { EXPECT_TRUE(app.listen(0)); });
  while (app.port() == 0) std::this_thread::sleep_for(1ms);
  const int port = app.port();
  std::atomic<bool> over{false};
  std::thread camera([&] {
    while (!over) {
      for (std::size_t i = 0; i < 3; ++i) {
        if (!live.is_wanted(i)) continue;
        const auto p = std::make_shared<video::Packet>();
        p->key = i == 2 || live.take_key_wish(i);
        p->bytes = {0, 0, 0, 1, 0x67, 0x64, 0, 0x28, static_cast<uint8_t>(i)};
        p->taken = video::Frame::Clock::now();
        live.publish(i, p);
      }
      std::this_thread::sleep_for(2ms);
    }
  });

  EXPECT_NE(ask(port, "GET", "/live/").find("VideoDecoder"), std::string::npos);
  EXPECT_NE(ask(port, "GET", "/live/profiles").find(R"("name":"big","codec":"h264","height":720)"), std::string::npos);
  EXPECT_TRUE(ask(port, "GET", "/live/mjpeg?profile=big").starts_with("HTTP/1.1 415"));
  EXPECT_TRUE(ask(port, "GET", "/live/mjpeg?profile=none").starts_with("HTTP/1.1 404"));
  const auto shown = exchange(port, "GET /live/mjpeg HTTP/1.1\r\nHost: x\r\n\r\n", [](const std::string &all) { return all.size() > 3000; });
  EXPECT_NE(shown.find("Content-Length: 9\r\n"), std::string::npos) << "without the header of the messages";

  const auto ack = [](const std::string &message) {
    uint64_t n = 0;
    for (std::size_t i = 0; i < 8; ++i) n |= uint64_t{static_cast<uint8_t>(message.at(8 + i))} << (8 * i);
    return "ack " + std::to_string(n);
  };
  {
    const Player chooses(port, "/live/ws");
    chooses.say("join profile=auto height=700 codecs=av1,h264");
    EXPECT_EQ(chooses.hear(), std::pair(1, std::string("profile big avc1.640028")));
  }
  for (int i = 0; i < 5000 && live.viewers() > 0; ++i) std::this_thread::sleep_for(1ms);
  {
    const Player a(port, "/live/ws"); // not automatic: on a busy machine it would get the small one
    a.say("join profile=big codecs=av1,h264");
    EXPECT_EQ(a.hear(), std::pair(1, std::string("profile big avc1.640028")));
    for (int i = 0; i < 200; ++i) {
      const auto [kind, m] = a.hear();
      ASSERT_EQ(kind, 2);
      EXPECT_EQ(m.size(), video::LiveMessage::kHeader + 9);
      EXPECT_EQ(m.back(), 0);
      a.say(ack(m));
    }
    a.say("profile small");
    while (true) {
      const auto [kind, m] = a.hear();
      ASSERT_NE(kind, 0);
      if (kind == 1) {
        EXPECT_EQ(m, "profile small avc1.640028");
        break;
      }
      a.say(ack(m));
    }
    const Player b(port, "/live/ws");
    b.say("join codecs=h264");
    EXPECT_EQ(b.hear().second, "profile big avc1.640028");
    const Player c(port, "/live/ws");
    c.say("join codecs=h264");
    EXPECT_TRUE(c.hear().second.starts_with("error "));
    const auto end = c.hear();
    EXPECT_EQ(end.first, 8) << "no room";
    EXPECT_EQ(end.second.substr(0, 2), (std::string{'\x03', '\xF5'})) << "1013: try again later";
    for (const char *bad : {"hello", "join codecs=h266", "profile big"}) {
      const Player d(port, "/live/ws");
      d.say(bad);
      EXPECT_EQ(d.hear().first, 8) << bad;
    }
    // One that never answers is not sent more than fits in its patience.
    const Player e(port, "/live/ws");
    e.say("join profile=still");
    EXPECT_EQ(e.hear().second, "profile still jpeg");
    std::this_thread::sleep_for(1s);
    e.say("ack 1");
    EXPECT_LT(live.numbers(2).viewers, 2U);
  }
  // Those that have left give their places back, also if there are no pictures.
  over = true;
  camera.join();
  for (int i = 0; i < 5000 && live.viewers() > 0; ++i) std::this_thread::sleep_for(1ms);
  EXPECT_EQ(live.viewers(), 0U);
  app.stop();
  server.join();
}
