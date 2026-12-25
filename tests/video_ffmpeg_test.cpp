// What FFmpeg adds: what goes in comes out again, for each codec.

#include <qbuem/core/awaiters.hpp>
#include <qbuem/core/dispatcher.hpp>
#include <qbuem/video/ffmpeg.hpp>
#include <qbuem/video/live.hpp>
#include <qbuem/video/record.hpp>
#include <qbuem/video/testing.hpp>

#include <gtest/gtest.h>

#include <arpa/inet.h>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <netinet/in.h>
#include <random>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

using namespace qbuem;
using namespace std::chrono_literals;
using video::Codec;
using video::Frame;
using video::Pixels;

#if defined(__has_feature)
#if __has_feature(address_sanitizer)
#define WITH_ASAN
#endif
#endif
#if defined(__SANITIZE_ADDRESS__) || defined(WITH_ASAN)
/// x265 3.5 loses 1.2 KB each time that it is closed, also without this library.
extern "C" const char *__lsan_default_suppressions() { return "leak:libx265\n"; } // NOLINT(bugprone-reserved-identifier)
#endif

namespace {

template <typename F>
void in_reactor(F f) {
  Dispatcher d(1);
  bool finished = false;
  d.spawn([](F &body, Dispatcher &dispatcher, bool &done) -> Task<void> {
    co_await body();
    done = true;
    dispatcher.stop();
  }(f, d, finished));
  d.run();
  EXPECT_TRUE(finished);
}

Frame drawn(uint64_t i, uint32_t w = 320, uint32_t h = 240) {
  Frame f = video::picture({.width = w, .height = h, .pixels = Pixels::Nv12}, 128, i);
  video::draw_pattern(f, i);
  f.taken = Frame::Clock::time_point(1h + 33'333us * i);
  return f;
}
double difference(const Frame &a, const Frame &b) {
  if (a.format() != b.format()) return 999;
  double sum = 0;
  for (uint32_t y = 0; y < a.height(); ++y)
    for (uint32_t x = 0; x < a.width(); ++x) sum += std::abs(int{a.plane().row(y)[x]} - int{b.plane().row(y)[x]});
  return sum / a.width() / a.height();
}

/// Packets as a file: as they are, or as IVF.
std::string file_of(Codec codec, const std::vector<video::Packet> &all) {
  std::string out;
  const auto put = [&](uint64_t v, int n) {
    for (int i = 0; i < n; ++i) out += static_cast<char>(v >> (8 * i));
  };
  const bool ivf = codec >= Codec::Vp8;
  if (ivf) {
    out = "DKIF";
    put(0, 2), put(32, 2);
    out += codec == Codec::Vp8 ? "VP80" : codec == Codec::Vp9 ? "VP90" : "AV01";
    put(320, 2), put(240, 2), put(30, 4), put(1, 4), put(all.size(), 4), put(0, 4);
  }
  for (std::size_t i = 0; i < all.size(); ++i) {
    if (ivf) put(all[i].bytes.size(), 4), put(i, 8);
    out.append(all[i].bytes.begin(), all[i].bytes.end());
  }
  return out;
}
struct Folder {
  std::filesystem::path path = std::filesystem::temp_directory_path() / ("qbuem_av_" + std::to_string(::getpid()));
  Folder() { std::filesystem::create_directories(path); }
  ~Folder() { std::filesystem::remove_all(path); }
  Folder(const Folder &) = delete;
  Folder &operator=(const Folder &) = delete;
  [[nodiscard]] std::string write(const std::string &name, const std::string &bytes) const {
    std::ofstream(path / name, std::ios::binary) << bytes;
    return (path / name).string();
  }
};

class VideoFfmpeg : public testing::TestWithParam<Codec> {
protected:
  void SetUp() override {
    video::use_ffmpeg();
    if (!video::ffmpeg_encoder(GetParam())) GTEST_SKIP() << "this FFmpeg has no encoder for it";
  }
};
INSTANTIATE_TEST_SUITE_P(All, VideoFfmpeg, testing::Values(Codec::H264, Codec::H265, Codec::Vp8, Codec::Vp9, Codec::Av1),
                         [](const auto &i) { return std::string(video::name_of(i.param)); });

} // namespace

TEST_P(VideoFfmpeg, ThereAndBack) {
  auto e = *video::ffmpeg_encoder(GetParam(), {.kbps = 2000});
  std::vector<video::Packet> all;
  for (uint64_t i = 0; i < 40; ++i) {
    if (i == 20) e->want_key();
    auto &p = all.emplace_back();
    const auto r = e->encode(drawn(i), p);
    ASSERT_TRUE(r) << i << ": " << r.error().message();
    EXPECT_EQ(p.key, i == 0 || i == 20) << i;
    if (p.key) EXPECT_FALSE(video::codec_text(GetParam(), p.bytes).empty());
    if (i == 0) std::printf("%s\n", video::codec_text(GetParam(), p.bytes).c_str());
  }
  const Folder folder;
  const bool plain = GetParam() < Codec::Vp8;
  // From the second key on it can be understood without what was before.
  for (const std::size_t from : {std::size_t{0}, std::size_t{20}}) {
    const auto path = folder.write("a." + std::string(plain ? video::name_of(GetParam()) : "ivf"), file_of(GetParam(), {all.begin() + static_cast<std::ptrdiff_t>(from), all.end()}));
    auto source = video::open(path, {.real_time = false});
    ASSERT_TRUE(source) << source.error().message();
    EXPECT_EQ((*source)->format(), (video::Format{.width = 320, .height = 240, .pixels = Pixels::Nv12}));
    in_reactor([&]() -> Task<void> {
      std::size_t n = from;
      while (true) {
        auto next = (*source)->next();
        const auto f = co_await next;
        if (!f) break;
        EXPECT_LT(difference(*f, drawn(n)), 4) << n;
        ++n;
      }
      EXPECT_EQ(n, 40U);
      EXPECT_FALSE((*source)->error());
    });
  }
}

// What a Recorder writes, read by FFmpeg: complete, and as it is when the program dies.
TEST_P(VideoFfmpeg, InAnMp4File) {
  auto e = *video::ffmpeg_encoder(GetParam(), {.kbps = 2000, .key_every = 1});
  const Folder folder;
  for (const bool complete : {true, false}) {
    std::string path = (folder.path / (complete ? "a.mp4" : "b.mp4")).string();
    auto file = video::Mp4File::create(path, GetParam(), 320, 240);
    ASSERT_TRUE(file);
    e->want_key();
    for (uint64_t i = 0; i < 90; ++i) {
      const auto p = std::make_shared<video::Packet>();
      ASSERT_TRUE(e->encode(drawn(i), *p));
      const auto r = (*file)->write(p->bytes, std::chrono::microseconds(33'333) * i, p->key, p);
      ASSERT_TRUE(r) << i << r.error().message();
    }
    if (complete) {
      ASSERT_TRUE((*file)->finish());
    } else {
      const std::string cut = (folder.path / "c.mp4").string();
      std::filesystem::copy_file(path, cut);
      path = cut;
    }
    auto source = video::open(path, {.real_time = false});
    ASSERT_TRUE(source) << complete << source.error().message();
    EXPECT_EQ((*source)->format(), (video::Format{.width = 320, .height = 240, .pixels = Pixels::Nv12}));
    in_reactor([&]() -> Task<void> {
      std::size_t n = 0;
      while (true) {
        auto next = (*source)->next();
        const auto f = co_await next;
        if (!f) break;
        EXPECT_LT(difference(*f, drawn(n)), 4) << n;
        ++n;
      }
      if (complete) EXPECT_EQ(n, 90U);
      else EXPECT_GE(n, 60U);
      EXPECT_FALSE((*source)->error());
    });
  }
}

TEST_P(VideoFfmpeg, KeepsToTheBitrate) {
  auto e = *video::ffmpeg_encoder(GetParam(), {.kbps = 3000});
  std::minstd_rand random(1);
  std::array<std::size_t, 2> bytes{};
  for (uint64_t i = 0; i < 150; ++i) {
    Frame f = drawn(i);
    for (uint32_t y = 0; y < 240; ++y)
      for (uint32_t x = 0; x < 320; ++x) f.edit().row(y)[x] = static_cast<uint8_t>(f.plane().row(y)[x] / 2 + random() % 32);
    if (i == 75) EXPECT_TRUE(e->controls().set("kbps", 600));
    video::Packet p;
    ASSERT_TRUE(e->encode(f, p)) << i;
    if (i % 75 >= 45) bytes[i / 75] += p.bytes.size(); // the last second of each
  }
  const auto kbps = [](std::size_t b) { return static_cast<double>(b) * 8 / 1000; };
  std::printf("%s: asked for 3000 and 600, got %.0f and %.0f kbps\n", std::string(video::name_of(GetParam())).c_str(), kbps(bytes[0]), kbps(bytes[1]));
  EXPECT_GT(kbps(bytes[0]), 1500);
  EXPECT_LT(kbps(bytes[0]), 4500);
  EXPECT_LT(kbps(bytes[1]), 1200);
}

TEST_P(VideoFfmpeg, OtherSizesAndPixels) {
  auto e = *video::ffmpeg_encoder(GetParam());
  video::Packet p;
  for (const auto &format : {video::Format{.width = 640, .height = 360, .pixels = Pixels::Bgra}, video::Format{.width = 321, .height = 241, .pixels = Pixels::Nv12},
                             video::Format{.width = 128, .height = 96, .pixels = Pixels::Gray}}) {
    const auto r = e->encode(video::picture(format), p);
    EXPECT_TRUE(r) << format.width << ' ' << (r ? "" : r.error().message());
    EXPECT_TRUE(p.key);
  }
  EXPECT_FALSE(e->encode(Frame(), p));
}

// Large ones have more threads, and must not come later for that.
TEST_P(VideoFfmpeg, EachOneAtOnce) {
  for (const uint32_t height : {720U, 1080U}) {
    auto e = *video::ffmpeg_encoder(GetParam());
    for (uint64_t i = 0; i < 6; ++i) {
      video::Packet p;
      const auto r = e->encode(drawn(i, height * 16 / 9, height), p);
      ASSERT_TRUE(r) << height << ' ' << i << ' ' << r.error().message();
      EXPECT_EQ(p.key, i == 0);
    }
  }
}

// The whole way: profiles, an encoder for each, a viewer.
TEST_P(VideoFfmpeg, Live) {
  OffloadPool threads(2);
  auto profiles = video::usual_profiles(GetParam());
  ASSERT_EQ(profiles.size(), 4U);
  video::Live live(std::move(profiles));
  video::LiveEncoder encoder(live, threads);
  auto v = *live.join({.codecs = {GetParam()}});
  in_reactor([&]() -> Task<void> {
    for (uint64_t i = 0; i < 10; ++i) {
      // The picture before has come, but its thread may need a moment more until it takes another one.
      std::optional<video::LiveMessage> m;
      for (int attempt = 0; !m && attempt < 50; ++attempt) {
        encoder(drawn(i));
        auto next = v.next_for(200ms);
        m = co_await next;
      }
      EXPECT_TRUE(m);
      if (!m) break;
      EXPECT_EQ(m->codec(), GetParam());
      EXPECT_EQ(m->key(), i == 0);
    }
  });
  EXPECT_FALSE(encoder.error());
}

TEST(VideoFfmpegOpen, WhatIsNotThere) {
  video::use_ffmpeg();
  video::use_ffmpeg();
  EXPECT_EQ(video::open("/none.mkv").error(), std::errc::no_such_file_or_directory);
  const Folder folder;
  EXPECT_FALSE(video::open(folder.write("junk.mkv", std::string(5000, 'x'))));
  EXPECT_FALSE(video::open(folder.write("empty.webm", "")));
  EXPECT_FALSE(video::open("ffmpeg:/dev/null"));
  EXPECT_FALSE(video::open("rtsp://127.0.0.1:1/x"));
  EXPECT_EQ(video::ffmpeg_encoder(Codec::H264, {.name = "none"}).error(), std::errc::not_supported);
  EXPECT_EQ(video::ffmpeg_encoder(Codec::Jpeg).error(), std::errc::not_supported);
  EXPECT_TRUE(video::open("pattern:")) << "the others are as before";
}

namespace {
/// Gives the same bytes to who comes, and then says nothing more until it is destroyed.
class SilentServer {
public:
  explicit SilentServer(std::string bytes) : fd_(::socket(AF_INET, SOCK_STREAM, 0)) {
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    EXPECT_EQ(::bind(fd_, reinterpret_cast<sockaddr *>(&a), sizeof(a)), 0);
    socklen_t n = sizeof(a);
    ::getsockname(fd_, reinterpret_cast<sockaddr *>(&a), &n);
    port_ = ntohs(a.sin_port);
    ::listen(fd_, 4);
    thread_ = std::thread([this, all = std::move(bytes)] {
      const int c = ::accept(fd_, nullptr, nullptr);
      if (c < 0) return;
      std::array<char, 4096> request{};
      (void)::recv(c, request.data(), request.size(), 0);
      const std::string answer = "HTTP/1.1 200 OK\r\nContent-Type: application/octet-stream\r\n\r\n" + all;
      (void)::send(c, answer.data(), answer.size(), 0);
      while (!stop_) std::this_thread::sleep_for(5ms);
      ::close(c);
    });
  }
  ~SilentServer() {
    stop_ = true;
    ::shutdown(fd_, SHUT_RDWR);
    thread_.join();
    ::close(fd_);
  }
  SilentServer(const SilentServer &) = delete;
  SilentServer &operator=(const SilentServer &) = delete;
  [[nodiscard]] std::string url() const { return "http://127.0.0.1:" + std::to_string(port_) + "/a.ivf"; }

private:
  int fd_;
  uint16_t port_ = 0;
  std::atomic<bool> stop_{false};
  std::thread thread_;
};
std::string some_video() {
  auto e = video::ffmpeg_encoder(Codec::Vp8);
  if (!e) return {};
  std::vector<video::Packet> all(120);
  for (uint64_t i = 0; i < all.size(); ++i) EXPECT_TRUE((*e)->encode(drawn(i), all[i]));
  return file_of(Codec::Vp8, all);
}
} // namespace

TEST(VideoFfmpegOpen, ANetworkThatFallsSilent) {
  video::use_ffmpeg();
  const auto bytes = some_video();
  if (bytes.empty()) GTEST_SKIP();
  const SilentServer server(bytes);
  auto source = video::open(server.url(), {.stall = 700ms});
  ASSERT_TRUE(source) << source.error().message();
  in_reactor([&]() -> Task<void> {
    int n = 0;
    while (true) {
      auto next = (*source)->next();
      if (!co_await next) break;
      ++n;
    }
    EXPECT_GT(n, 0);
    EXPECT_EQ((*source)->error(), std::errc::timed_out);
  });
}

TEST(VideoFfmpegOpen, StopWhileItWaits) {
  video::use_ffmpeg();
  const auto bytes = some_video();
  if (bytes.empty()) GTEST_SKIP();
  const SilentServer server(bytes);
  auto source = video::open(server.url(), {.stall = 60s});
  ASSERT_TRUE(source);
  const auto begin = std::chrono::steady_clock::now();
  in_reactor([&]() -> Task<void> {
    auto next = (*source)->next();
    EXPECT_TRUE(co_await next);
    co_await sleep(100ms);
    (*source)->stop();
  });
  source->reset();
  EXPECT_LT(std::chrono::steady_clock::now() - begin, 5s);
}

TEST(VideoFfmpegOpen, Again) {
  video::use_ffmpeg();
  const auto bytes = some_video();
  if (bytes.empty()) GTEST_SKIP();
  const Folder folder;
  auto source = video::open(folder.write("a.ivf", bytes), {.real_time = false, .loop = true});
  ASSERT_TRUE(source);
  in_reactor([&]() -> Task<void> {
    for (uint64_t i = 0; i < 300; ++i) {
      auto next = (*source)->next();
      const auto f = co_await next;
      EXPECT_TRUE(f);
      if (!f) break;
      if (i % 20 == 0) EXPECT_LT(difference(*f, drawn(i % 120)), 6) << i;
    }
  });
}
