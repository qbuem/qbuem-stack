// What pictures cost: handing them on, changing them, compressing them, and the way from one process to another.

#include <qbuem/core/awaiters.hpp>
#include <qbuem/core/dispatcher.hpp>
#include <qbuem/pipeline/join.hpp>
#include <qbuem/video/filter.hpp>
#include <qbuem/video/record.hpp>
#include <qbuem/video/shared.hpp>
#include <qbuem/video/stream.hpp>
#include <qbuem/video/testing.hpp>
#ifdef WITH_FFMPEG
#include <qbuem/video/ffmpeg.hpp>
#endif

#include <qbuem/compat/print.hpp>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <random>
#include <string>
#include <thread>
#include <unistd.h>

using namespace qbuem;
using namespace std::chrono_literals;
using video::Format;
using video::Frame;
using video::Pixels;
using Clock = std::chrono::steady_clock;

namespace {

double us(Clock::duration d) { return std::chrono::duration<double, std::micro>(d).count(); }

/// The middle of many.
template <typename F>
void work(std::string_view what, int times, F f) {
  std::vector<double> all;
  for (int i = 0; i < times; ++i) {
    const auto begin = Clock::now();
    f();
    all.push_back(us(Clock::now() - begin));
  }
  std::ranges::sort(all);
  std::println("{:<46} {:>8.0f} us", what, all[all.size() / 2]);
}

/// The test picture with some noise, as a camera would have it.
Frame scene(Format f) {
  Frame p = video::picture(f);
  video::draw_pattern(p, 10);
  std::minstd_rand random(1);
  for (uint32_t y = 0; y < p.plane().rows; ++y)
    for (uint32_t x = 0; x < p.plane().row_bytes; ++x) p.edit().row(y)[x] = static_cast<uint8_t>(p.edit().row(y)[x] + random() % 6);
  return p;
}

Task<void> receive(video::Source &in, std::vector<double> &all, Dispatcher &d) {
  while (true) {
    auto next = in.next();
    const auto f = co_await next;
    if (!f) break;
    all.push_back(us(Clock::now() - f->taken));
  }
  d.stop();
}

} // namespace

int main() {
  { // 2 Mbps, 30 pictures a second, a key every 4 seconds; ten minutes of it
    const auto path = (std::filesystem::temp_directory_path() / ("bench-" + std::to_string(::getpid()) + ".mp4")).string();
    auto p = std::make_shared<std::vector<uint8_t>>(std::vector<uint8_t>{0, 0, 0, 1, 0x67, 0x64, 0, 0x1F, 0xAC, 0, 0, 0, 1, 0x68, 0xEE, 0x3C, 0x80, 0, 0, 0, 1, 0x65});
    p->resize(8333, 7);
    auto q = std::make_shared<std::vector<uint8_t>>(p->begin() + 17, p->end());
    (*q)[4] = 0x41;
    constexpr int kPictures = 18'000;
    std::vector<double> all;
    auto file = video::Mp4File::create(path, video::Codec::H264, 1280, 720);
    if (!file) return 1;
    for (int i = 0; i < kPictures; ++i) {
      const auto &one = i % 120 == 0 ? p : q;
      const auto begin = Clock::now();
      if (!(*file)->write(*one, 33'333us * i, i % 120 == 0, one)) return 1;
      all.push_back(us(Clock::now() - begin));
    }
    const auto begin = Clock::now();
    if (!(*file)->finish()) return 1;
    const double end = us(Clock::now() - begin);
    double sum = 0;
    for (const double t : all) sum += t;
    std::println("{:<46} {:>8.1f} us in the mean, {:.0f} us at most; finish(): {:.0f} us; {:.2f} % more than the pictures", "a picture of 8 KB into an MP4 file", sum / kPictures,
                 *std::ranges::max_element(all), end, (static_cast<double>((*file)->bytes()) / (8316.0 * kPictures) - 1) * 100);
    std::filesystem::remove(path);
  }
  {
    struct Part {
      uint64_t number;
      uint64_t value;
    };
    auto gather = make_gather<Part>(2, [](const Part &x) { return x.number; }, [](Part &a, const Part &b) { a.value += b.value; });
    constexpr uint64_t kTimes = 5'000'000;
    uint64_t sum = 0;
    const auto begin = Clock::now();
    for (uint64_t i = 0; i < kTimes; ++i) { // the second branch is eight items behind
      if (const auto r = gather({.number = i, .value = 1})) sum += r->value;
      if (i >= 8)
        if (const auto r = gather({.number = i - 8, .value = 1})) sum += r->value;
    }
    std::println("{:<46} {:>8.0f} ns", "two parts of an item, 8 open: Gather", us(Clock::now() - begin) * 1000 / kTimes);
    if (sum != 2 * (kTimes - 8)) return 1;
  }
  {
    const auto pool = *video::FramePool::make({.width = 1920, .height = 1080, .pixels = Pixels::Nv12}, 4);
    constexpr int kTimes = 5'000'000;
    const auto begin = Clock::now();
    for (int i = 0; i < kTimes; ++i) {
      const Frame a = pool.try_get();
      const Frame b = a;
      if (b.unique()) return 1;
    }
    std::println("{:<46} {:>8.0f} ns", "a picture from a pool, a second handle, and back", us(Clock::now() - begin) * 1000 / kTimes);
  }
  for (const auto [w, h] : {std::pair{640U, 480U}, std::pair{1920U, 1080U}}) {
    std::println("\n{} x {}, one thread:", w, h);
    const Frame nv12 = scene({.width = w, .height = h, .pixels = Pixels::Nv12});
    const auto to = [&](Pixels p) { return video::picture({.width = w, .height = h, .pixels = p}); };
    const int n = w > 1000 ? 60 : 200;
    Frame rgb = to(Pixels::Rgb);
    Frame yuyv = to(Pixels::Yuyv);
    Frame back = to(Pixels::Nv12);
    (void)video::convert(nv12, yuyv);
    work("nv12 to rgb", n, [&] { (void)video::convert(nv12, rgb); });
    work("yuyv to nv12", n, [&] { (void)video::convert(yuyv, back); });
    work("rgb to nv12", n, [&] { (void)video::convert(rgb, back); });
    Frame half = video::picture({.width = w / 2, .height = h / 2, .pixels = Pixels::Nv12});
    work("half the size", n, [&] { (void)video::resize(nv12, half); });
    video::ToTensor tensor({.width = 224, .height = 224});
    std::vector<float> input(tensor.size());
    work("input for a network, 3 x 224 x 224", n, [&] { (void)tensor(nv12, input); });
    video::Adjust adjust;
    (void)adjust.controls()->set("brightness", 0.1);
    work("brightness", n, [&] { (void)adjust(nv12); });
    video::Blur blur(2);
    work("blur, radius 2", n, [&] { (void)blur(nv12); });
    video::Motion motion;
    work("motion", n, [&] { (void)motion(nv12); });
    work("a line of 40 letters, size 2, and a frame", n, [&] {
      (void)video::draw_text(back, 10, 10, "0123456789012345678901234567890123456789");
      (void)video::draw_rect(back, {.x = 50, .y = 50, .width = 200, .height = 200}, {255, 0, 0});
    });
    std::vector<uint8_t> jpeg;
    work("JPEG, quality 80", n, [&] { (void)video::encode_jpeg(nv12, 80, jpeg); });
    Frame out = to(Pixels::I420);
    work("and back", n, [&] { (void)video::decode_jpeg(jpeg, out); });
    std::println("  {} KiB", jpeg.size() / 1024);
  }
#ifdef WITH_FFMPEG
  video::use_ffmpeg();
#endif
  std::println("\nLive encoders, 30 pictures a second and each one different:");
  for (const auto codec : {video::Codec::H264, video::Codec::H265, video::Codec::Vp8, video::Codec::Vp9, video::Codec::Av1})
    for (const Format f : {Format{.width = 640, .height = 360, .pixels = Pixels::Nv12}, Format{.width = 1280, .height = 720, .pixels = Pixels::Nv12},
                           Format{.width = 1920, .height = 1080, .pixels = Pixels::Nv12}}) {
      const double kbps = f.height == 360 ? 500 : f.height == 720 ? 2000 : 4000;
      auto encoder = video::make_encoder(codec, {.kbps = kbps});
      if (!encoder) continue;
      std::vector<Frame> all; // the ground goes past, with the same noise of a camera
      const Frame wide = scene({.width = f.width + 256, .height = f.height + 64, .pixels = Pixels::Nv12});
      for (uint32_t i = 0; i < 16; ++i) all.push_back(*wide.crop({.x = i * 8, .y = i * 2, .width = f.width, .height = f.height}));
      video::Packet packet;
      std::size_t bytes = 0;
      int n = 0;
      work(std::string(video::name_of(codec)) + ", " + std::to_string(f.height) + " lines", 90, [&] {
        Frame p = all[static_cast<std::size_t>(n % 32 < 16 ? n % 32 : 31 - n % 32)];
        p.taken = Clock::time_point(1h + n * 33'333us);
        if ((*encoder)->encode(p, packet) && ++n > 30) bytes += packet.bytes.size();
      });
      std::println("  {:.0f} kbps", static_cast<double>(bytes) * 8 / 1000 / 2);
    }
  std::println("\nThrough shared memory to another thread, one picture of 1920 x 1080 every 2 ms, from when it is there:");
  for (const bool busy : {false, true}) {
    const std::string name = "bench" + std::to_string(::getpid());
    auto out = video::SharedOutput::create(name, {.width = 1920, .height = 1080, .pixels = Pixels::Nv12});
    if (!out) return 1;
    const auto in = video::open("shm:" + name);
    if (!in) return 1;
    std::vector<double> all;
    std::thread sender([&] {
      for (int i = 0; i < 1000; ++i) {
        std::this_thread::sleep_for(2ms);
        Frame f = out->room();
        f.taken = Clock::now();
        (void)out->send(f);
      }
      const auto gone = std::move(*out);
    });
    Dispatcher d(1);
    if (busy) d.set_busy_poll(10ms);
    d.spawn(receive(**in, all, d));
    d.run();
    sender.join();
    std::ranges::sort(all);
    std::println("{:<46} p50 {:.1f} us, p99 {:.1f} us", busy ? "busy polling" : "sleeping meanwhile", all[all.size() / 2], all[all.size() * 99 / 100]);
  }
}
