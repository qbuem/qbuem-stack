// Pictures: memory, formats, filters, JPEG, files, streams, and those from another process. No camera is needed.

#include "test.hpp"

#include <qbuem/core/awaiters.hpp>
#include <qbuem/core/dispatcher.hpp>
#include <qbuem/pipeline/static_pipeline.hpp>
#include <qbuem/shm/shm_segment.hpp>
#include <qbuem/video/filter.hpp>
#include <qbuem/video/shared.hpp>
#include <qbuem/video/stream.hpp>
#include <qbuem/video/testing.hpp>
#include <qbuem/video/v4l2.hpp>

#include <cmath>
#include <csignal>
#include <cstdio>
#include <fcntl.h>
#include <filesystem>
#include <format>
#include <fstream>
#include <random>
#include <sys/stat.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

using namespace qbuem;
using namespace std::chrono_literals;
using video::Format;
using video::Frame;
using video::FramePool;
using video::Options;
using video::Pixels;
using Clock = std::chrono::steady_clock;

namespace {

constexpr std::array kRaw{Pixels::Gray, Pixels::I420, Pixels::Nv12, Pixels::Yuyv, Pixels::Rgb, Pixels::Bgra};

/// Runs it to the end in a reactor of its own.
template <typename F>
void in_reactor(F f) {
  Dispatcher d(1);
  bool finished = false;
  std::exception_ptr error;
  const auto main = [](F &body, Dispatcher &dispatcher, bool &done, std::exception_ptr &e) -> Task<void> {
    try {
      co_await body();
      done = true;
    } catch (...) {
      e = std::current_exception();
    }
    dispatcher.stop();
  };
  d.spawn(main(f, d, finished, error));
  d.run();
  if (error) std::rethrow_exception(error);
  EXPECT_TRUE(finished);
}

/// Something with edges, slopes and colours.
Frame scene(Format f, uint32_t seed = 1) {
  Frame rgb = video::picture({.width = f.width, .height = f.height, .pixels = Pixels::Rgb}, 0);
  std::minstd_rand random(seed);
  for (uint32_t y = 0; y < f.height; ++y) {
    uint8_t *row = rgb.edit().row(y);
    for (uint32_t x = 0; x < f.width; ++x) {
      row[3 * x] = static_cast<uint8_t>(x * 255 / f.width);
      row[3 * x + 1] = static_cast<uint8_t>(y * 255 / f.height);
      row[3 * x + 2] = static_cast<uint8_t>((x / 16 + y / 16) % 2 == 0 ? 200 : 60);
    }
  }
  if (f.pixels == Pixels::Rgb) return rgb;
  Frame out = video::picture(f, 0);
  EXPECT_TRUE(video::convert(rgb, out));
  return out;
}

double psnr(const Frame &a, const Frame &b, std::size_t plane = 0) {
  double sum = 0;
  std::size_t n = 0;
  const auto p = a.plane(plane);
  const auto q = b.plane(plane);
  EXPECT_EQ(p.row_bytes, q.row_bytes);
  EXPECT_EQ(p.rows, q.rows);
  for (uint32_t y = 0; y < p.rows; ++y)
    for (uint32_t x = 0; x < p.row_bytes; ++x, ++n) {
      const double d = double(p.row(y)[x]) - q.row(y)[x];
      sum += d * d;
    }
  return sum == 0 ? 100 : 10 * std::log10(255.0 * 255.0 * static_cast<double>(n) / sum);
}

std::string temporary(const std::string &name) {
  return (std::filesystem::temp_directory_path() / ("qbuem_video_" + std::to_string(::getpid()) + "_" + name)).string();
}
struct File {
  std::string path;
  File(const std::string &name, std::string_view content) : path(temporary(name)) {
    std::ofstream(path, std::ios::binary) << content;
  }
  ~File() { std::filesystem::remove(path); }
};

std::string y4m(int frames, uint32_t w = 32, uint32_t h = 16, const std::string &more = " F25:1 C420") {
  std::string s = "YUV4MPEG2 W" + std::to_string(w) + " H" + std::to_string(h) + more + "\n";
  for (int i = 0; i < frames; ++i) s += "FRAME\n" + std::string(Format{w, h, Pixels::I420}.bytes(), static_cast<char>(i));
  return s;
}

} // namespace

// ─── Formats and frames ───────────────────────────────────────────────────────

TEST(VideoFormat, Sizes) {
  EXPECT_EQ((Format{4, 2, Pixels::Gray}.bytes()), 8U);
  EXPECT_EQ((Format{4, 2, Pixels::I420}.bytes()), 12U);
  EXPECT_EQ((Format{5, 3, Pixels::Nv12}.bytes()), 15U + 2 * 3 * 2);
  EXPECT_EQ((Format{4, 2, Pixels::Yuyv}.bytes()), 16U);
  EXPECT_FALSE((Format{5, 2, Pixels::Yuyv}.valid()));
  EXPECT_FALSE((Format{0, 2, Pixels::Gray}.valid()));
  EXPECT_FALSE((Format{20000, 2, Pixels::Gray}.valid()));
  for (const Pixels p : kRaw) EXPECT_EQ(video::pixels_of(video::name_of(p)), p);
  EXPECT_FALSE(video::pixels_of("purple"));
}

TEST(VideoFormat, PlanesWithGaps) { // as cameras and other systems have them
  std::array<uint8_t, 1000> memory{};
  const auto p = video::planes_at(memory.data(), {.width = 15, .height = 7, .pixels = Pixels::I420}, 20);
  EXPECT_EQ(p[1].data - p[0].data, 140);
  EXPECT_EQ(p[2].data - p[1].data, 40);
  EXPECT_EQ(p[2].stride, 10U);
  EXPECT_EQ(p[2].row_bytes, 8U);
  EXPECT_EQ(p[2].rows, 4U);
  EXPECT_EQ(FramePool::make({.width = 15, .height = 7, .pixels = Pixels::I420}, 5)->count(), 5U);
}
TEST(VideoFormat, PlanesFillTheMemoryExactly) {
  for (const Pixels p : kRaw)
    for (const uint32_t w : {2U, 6U, 7U, 64U})
      for (const uint32_t h : {1U, 2U, 5U}) {
        const Format f{w, h, p};
        if (!f.valid()) continue;
        const auto planes = video::planes_at(nullptr, f);
        std::size_t end = 0;
        for (int i = 0; i < f.planes(); ++i) {
          const auto &q = planes[static_cast<std::size_t>(i)];
          EXPECT_EQ(reinterpret_cast<uintptr_t>(q.data), end);
          end += q.stride * q.rows;
        }
        EXPECT_EQ(end, f.bytes()) << video::name_of(p) << ' ' << w << 'x' << h;
      }
}

TEST(VideoFrame, ComesBackWhenTheLastHandleIsGone) {
  auto pool = FramePool::make({.width = 16, .height = 16, .pixels = Pixels::Gray}, 2);
  ASSERT_TRUE(pool);
  Frame a = pool->try_get();
  Frame b = pool->try_get();
  EXPECT_TRUE(a && b);
  EXPECT_NE(pool->index_of(a), pool->index_of(b));
  EXPECT_FALSE(pool->try_get());
  EXPECT_TRUE(a.unique());
  Frame c = a;
  EXPECT_FALSE(a.unique());
  EXPECT_EQ(c.plane().data, a.plane().data);
  a.reset();
  EXPECT_FALSE(pool->try_get());
  const Frame d = std::move(c);
  EXPECT_FALSE(c); // NOLINT(bugprone-use-after-move)
  EXPECT_EQ(pool->free(), 0U);
  b = Frame();
  EXPECT_EQ(pool->free(), 1U);
  EXPECT_EQ(pool->index_of(Frame()), -1);
}

TEST(VideoFrame, MemoryOutlivesThePool) {
  Frame f;
  {
    auto pool = FramePool::make({.width = 100, .height = 100, .pixels = Pixels::Bgra}, 3);
    f = pool->try_get();
  }
  std::memset(f.edit().data, 7, 40'000);
  EXPECT_EQ(f.plane().row(99)[399], 7);
}

TEST(VideoFrame, PoolRefusesNonsense) {
  const Format f{.width = 16, .height = 16, .pixels = Pixels::Gray};
  EXPECT_FALSE(FramePool::make(f, 0));
  EXPECT_FALSE(FramePool::make(f, 65));
  EXPECT_FALSE(FramePool::make({}, 1));
  std::vector<std::byte> small(100);
  EXPECT_FALSE(FramePool::over(f, small, 1));
  EXPECT_TRUE(FramePool::make(f, 64));
}

TEST(VideoFrame, GetWaitsAndCloseEndsIt) {
  auto pool = FramePool::make({.width = 16, .height = 16, .pixels = Pixels::Gray}, 1);
  Frame f = pool->get();
  std::atomic<int> got{0};
  std::thread t([&] {
    while (pool->get()) ++got;
  });
  std::this_thread::sleep_for(10ms);
  EXPECT_EQ(got, 0);
  f.reset();
  while (got < 100) std::this_thread::yield();
  pool->close();
  t.join();
}

TEST(VideoFrame, ManyThreadsNeverShareAPicture) {
  auto pool = FramePool::make({.width = 8, .height = 8, .pixels = Pixels::Gray}, 5);
  std::array<std::atomic<int>, 5> users{};
  std::atomic<int> wrong{0};
  std::vector<std::thread> threads;
  for (int t = 0; t < 4; ++t)
    threads.emplace_back([&, t] {
      for (int i = 0; i < 5000; ++i) {
        const Frame f = t % 2 == 0 ? pool->get() : pool->try_get();
        if (!f) continue;
        const auto n = static_cast<std::size_t>(pool->index_of(f));
        if (users[n].fetch_add(1) != 0) ++wrong;
        const Frame other = f;
        users[n].fetch_sub(1);
      }
    });
  for (auto &t : threads) t.join();
  EXPECT_EQ(wrong, 0);
  EXPECT_EQ(pool->free(), 5U);
}

TEST(VideoFrame, CropIsAPartOfTheSameMemory) {
  for (const Pixels p : kRaw) {
    const Frame whole = scene({.width = 64, .height = 48, .pixels = p});
    const auto part = whole.crop({.x = 10, .y = 6, .width = 20, .height = 12});
    ASSERT_TRUE(part) << video::name_of(p);
    EXPECT_EQ(part->width(), 20U);
    EXPECT_EQ(part->height(), 12U);
    const std::size_t each = whole.plane().row_bytes / 64;
    EXPECT_EQ(part->plane().row(3), whole.plane().row(9) + 10 * each);
    // The same as if it had been converted first.
    Frame a = video::picture({.width = 20, .height = 12, .pixels = Pixels::Rgb});
    Frame b = video::picture({.width = 64, .height = 48, .pixels = Pixels::Rgb});
    ASSERT_TRUE(video::convert(*part, a));
    ASSERT_TRUE(video::convert(whole, b));
    EXPECT_EQ(psnr(a, *b.crop({.x = 10, .y = 6, .width = 20, .height = 12})), 100) << video::name_of(p);
  }
  const Frame f = video::picture({.width = 64, .height = 48, .pixels = Pixels::Nv12});
  EXPECT_FALSE(f.crop({.x = 60, .y = 0, .width = 5, .height = 5}));
  EXPECT_FALSE(f.crop({.x = 0, .y = 0, .width = 0, .height = 5}));
  EXPECT_FALSE(f.crop({.x = 1, .y = 0, .width = 0xFFFFFFFF, .height = 5}));
  EXPECT_FALSE(Frame().crop({.x = 0, .y = 0, .width = 1, .height = 1}));
  EXPECT_TRUE(f.crop({.x = 63, .y = 47, .width = 1, .height = 1}));
}

// ─── Controls ─────────────────────────────────────────────────────────────────

TEST(VideoControl, ChecksWhatItIsGiven) {
  std::atomic<double> gain;
  std::atomic<double> mode;
  int pressed = 0;
  video::ControlSet set;
  set.add({.name = "gain", .min = 0, .max = 2, .preset = 1}, gain)
      .add({.name = "mode", .kind = video::Control::Kind::Choice, .choices = {"slow", "", "fast"}}, mode)
      .add({.name = "reset", .kind = video::Control::Kind::Button}, {}, [&](double) -> Result<void> { ++pressed; return {}; })
      .add({.name = "heat"}, [] { return Result<double>(42); });
  video::Panel panel;
  panel.add("cam", set);
  EXPECT_EQ(gain, 1);
  EXPECT_TRUE(panel.set("cam.gain", "1.5"));
  EXPECT_EQ(panel.get("cam.gain"), 1.5);
  EXPECT_TRUE(panel.set("cam.mode", "fast"));
  EXPECT_EQ(mode, 2);
  EXPECT_TRUE(panel.set("cam.reset", ""));
  EXPECT_EQ(pressed, 1);
  EXPECT_EQ(panel.set("cam.gain", "2.5").error(), std::errc::result_out_of_range);
  EXPECT_EQ(panel.set("cam.mode", "7").error(), std::errc::result_out_of_range);
  EXPECT_EQ(panel.set("cam.mode", "0.5").error(), std::errc::invalid_argument);
  for (const char *bad : {"", "nan", "inf", "0x1", "1e999", "1 ", " 1", "one", "--1"}) EXPECT_FALSE(panel.set("cam.gain", bad)) << bad;
  EXPECT_EQ(panel.set("cam.heat", "1").error(), std::errc::operation_not_permitted);
  EXPECT_EQ(panel.set("cam.heat", 1).error(), std::errc::operation_not_permitted);
  for (const char *none : {"gain", "cam", "cam.", "cam.x", "camgain", "", "."}) EXPECT_EQ(panel.set(none, "1").error(), std::errc::no_such_file_or_directory) << none;
  EXPECT_EQ(gain, 1.5);
}

TEST(VideoControl, PanelAsJsonAndConsole) {
  std::atomic<double> v;
  std::atomic<double> t;
  video::ControlSet set;
  set.add({.name = "a", .kind = video::Control::Kind::Integer, .min = -5, .max = 5, .preset = 2}, v)
      .add({.name = "b", .kind = video::Control::Kind::Toggle}, t)
      .add({.name = "c", .kind = video::Control::Kind::Choice, .choices = {"x\"y", "z"}, .read_only = true}, [] { return Result<double>(1); });
  video::Panel panel;
  panel.add("p", set);
  EXPECT_EQ(panel.json(), R"([{"name":"p.a","kind":"integer","value":2,"preset":2,"min":-5,"max":5},{"name":"p.b","kind":"toggle","value":0,"preset":0},)"
                          R"({"name":"p.c","kind":"choice","value":1,"preset":0,"choices":["x\"y","z"],"read_only":true}])");
  EXPECT_EQ(panel.command("set p.b on\n"), "p.b = on  [on, off]\n");
  EXPECT_EQ(panel.command("  get   p.a "), "p.a = 2  [-5 to 5, at first 2]\n");
  EXPECT_NE(panel.command("set p.a 9").find("error"), std::string::npos);
  EXPECT_NE(panel.command("get nothing").find("no control"), std::string::npos);
  EXPECT_NE(panel.command("list").find("p.c = z"), std::string::npos);
  EXPECT_NE(panel.command("what").find("set NAME VALUE"), std::string::npos);
  EXPECT_EQ(panel.command(""), "");
  panel.remove("p");
  EXPECT_EQ(panel.json(), "[]");
}

// ─── Functions and filters ────────────────────────────────────────────────────

TEST(VideoConvert, ThereAndBack) {
  for (const uint32_t w : {64U, 33U})
    for (const uint32_t h : {48U, 17U}) {
      const Frame original = scene({.width = w, .height = h, .pixels = Pixels::Rgb});
      for (const Pixels p : kRaw) {
        const Format f{w, h, p};
        if (!f.valid()) continue;
        Frame there = video::picture(f);
        Frame back = video::picture(original.format());
        ASSERT_TRUE(video::convert(original, there));
        ASSERT_TRUE(video::convert(there, back));
        if (p != Pixels::Gray) EXPECT_GT(psnr(original, back), p == Pixels::Bgra ? 99 : 24) << video::name_of(p) << w << 'x' << h;
      }
    }
}

TEST(VideoConvert, KnownColours) {
  struct Case { std::array<uint8_t, 3> rgb; std::array<int, 3> yuv; };
  for (const Case &c : {Case{{255, 0, 0}, {76, 85, 255}}, Case{{0, 255, 0}, {150, 44, 21}}, Case{{0, 0, 255}, {29, 255, 107}}, Case{{255, 255, 255}, {255, 128, 128}}, Case{{0, 0, 0}, {0, 128, 128}}}) {
    Frame rgb = video::picture({.width = 4, .height = 4, .pixels = Pixels::Rgb});
    for (uint32_t y = 0; y < 4; ++y)
      for (uint32_t x = 0; x < 4; ++x) std::copy(c.rgb.begin(), c.rgb.end(), rgb.edit().row(y) + 3 * x);
    Frame yuv = video::picture({.width = 4, .height = 4, .pixels = Pixels::I420});
    ASSERT_TRUE(video::convert(rgb, yuv));
    EXPECT_TRUE(yuv.full_range);
    for (std::size_t i = 0; i < 3; ++i) EXPECT_NEAR(yuv.plane(i).data[0], c.yuv[i], 1) << i;
    ASSERT_TRUE(video::convert(yuv, rgb));
    for (std::size_t i = 0; i < 3; ++i) EXPECT_NEAR(rgb.plane().data[i], c.rgb[i], 2) << i;
  }
  // As cameras send it: 16 is black, and 235 is white.
  Frame nv12 = video::picture({.width = 2, .height = 2, .pixels = Pixels::Nv12});
  Frame bgra = video::picture({.width = 2, .height = 2, .pixels = Pixels::Bgra});
  for (const auto [in, out] : {std::pair{16, 0}, std::pair{235, 255}}) {
    std::memset(nv12.edit().data, in, 4);
    ASSERT_TRUE(video::convert(nv12, bgra));
    EXPECT_NEAR(bgra.plane().data[1], out, 1);
    EXPECT_EQ(bgra.plane().data[3], 255);
  }
}

TEST(VideoResize, KeepsTheMeanAndTheSlope) {
  for (const Pixels p : {Pixels::Gray, Pixels::I420, Pixels::Nv12, Pixels::Rgb, Pixels::Bgra}) {
    const Frame in = scene({.width = 120, .height = 90, .pixels = p});
    for (const auto [w, h] : {std::pair{60U, 45U}, std::pair{37U, 29U}, std::pair{240U, 180U}, std::pair{1U, 1U}, std::pair{240U, 30U}, std::pair{120U, 90U}}) {
      Frame out = video::picture({.width = w, .height = h, .pixels = p});
      ASSERT_TRUE(video::resize(in, out));
      const auto mean = [](const Frame &f) {
        double s = 0;
        for (uint32_t y = 0; y < f.plane().rows; ++y)
          for (uint32_t x = 0; x < f.plane().row_bytes; ++x) s += f.plane().row(y)[x];
        return s / f.plane().row_bytes / f.plane().rows;
      };
      EXPECT_NEAR(mean(in), mean(out), 3) << video::name_of(p) << ' ' << w << 'x' << h;
    }
  }
  Frame a = video::picture({.width = 4, .height = 4, .pixels = Pixels::Yuyv});
  Frame b = video::picture({.width = 2, .height = 2, .pixels = Pixels::Yuyv});
  EXPECT_FALSE(video::resize(a, b));
}

TEST(VideoFilter, Flip) {
  video::Flip flip(true, true);
  const Frame in = scene({.width = 34, .height = 18, .pixels = Pixels::Nv12});
  auto once = flip(in);
  ASSERT_TRUE(once);
  EXPECT_EQ(once->plane().row(0)[0], in.plane().row(17)[33]);
  EXPECT_EQ(once->plane(1).row(0)[1], in.plane(1).row(8)[33]);
  const auto twice = flip(*once);
  EXPECT_EQ(psnr(in, *twice), 100);
  EXPECT_EQ(psnr(in, *twice, 1), 100);
  EXPECT_TRUE(flip.controls()->set("mirror", 0));
  EXPECT_TRUE(flip.controls()->set("upside_down", 0));
  EXPECT_EQ(flip(in)->plane().data, in.plane().data) << "nothing to do, nothing copied";
}

TEST(VideoFilter, AdjustChangesInPlaceOnlyWhatNobodyElseHas) {
  video::Adjust adjust;
  Frame mine = video::picture({.width = 8, .height = 8, .pixels = Pixels::Nv12}, 100);
  const uint8_t *memory = mine.plane().data;
  ASSERT_TRUE(adjust.controls()->set("brightness", 0.2));
  const Frame kept = mine;
  auto copy = adjust(mine);
  EXPECT_NE(copy->plane().data, memory);
  EXPECT_EQ(kept.plane().data[0], 100);
  EXPECT_NEAR(copy->plane().data[0], 100 + 0.2 * 219, 1);
  copy->reset();
  Frame alone = video::picture({.width = 8, .height = 8, .pixels = Pixels::Gray}, 100);
  memory = alone.plane().data;
  EXPECT_EQ(adjust(std::move(alone))->plane().data, memory);
}

TEST(VideoFilter, BlurOfAPointIsASquare) {
  video::Blur blur(1);
  Frame in = video::picture({.width = 9, .height = 9, .pixels = Pixels::Gray}, 0);
  in.edit().row(4)[4] = 90;
  const auto out = blur(in);
  for (uint32_t y = 0; y < 9; ++y)
    for (uint32_t x = 0; x < 9; ++x) EXPECT_EQ(out->plane().row(y)[x], x >= 3 && x <= 5 && y >= 3 && y <= 5 ? 10 : 0) << x << ',' << y;
  ASSERT_TRUE(blur.controls()->set("radius", 32)); // larger than the picture
  const Frame flat = video::picture({.width = 5, .height = 3, .pixels = Pixels::Rgb}, 77);
  const auto same = blur(flat);
  EXPECT_EQ(same->plane().row(2)[14], 77);
}

TEST(VideoFilter, ChainWithSwitchesOnAPanel) {
  video::Chain chain;
  chain.add<video::Resize>("size", 32, 24).add<video::Adjust>("light").add<video::Convert>("rgb", Pixels::Rgb);
  video::Panel panel;
  panel.add("picture", *chain.controls());
  const Frame in = scene({.width = 64, .height = 48, .pixels = Pixels::Yuyv});
  auto out = chain(in);
  ASSERT_TRUE(out);
  EXPECT_EQ(out->format(), (Format{32, 24, Pixels::Rgb}));
  ASSERT_TRUE(panel.set("picture.size.on", "off"));
  EXPECT_EQ(chain(in)->width(), 64U);
  ASSERT_TRUE(panel.set("picture.light.brightness", "1"));
  ASSERT_TRUE(panel.set("picture.light.saturation", "0"));
  EXPECT_EQ(chain(in)->plane().data[0], 255);
  EXPECT_EQ(chain(in)->number, in.number);
}

TEST(VideoFilter, SaysWhenItsPicturesAreAllInUse) {
  video::Convert convert(Pixels::Gray);
  const Frame in = scene({.width = 16, .height = 16, .pixels = Pixels::Rgb});
  std::vector<Frame> kept;
  for (;;) {
    auto f = convert(in);
    if (!f) {
      EXPECT_EQ(f.error(), std::errc::no_buffer_space);
      break;
    }
    kept.push_back(std::move(*f));
    ASSERT_LT(kept.size(), 100U);
  }
  kept.pop_back();
  EXPECT_TRUE(convert(in));
}

TEST(VideoFilter, Tensor) {
  Frame in = video::picture({.width = 8, .height = 8, .pixels = Pixels::Rgb}, 0);
  for (uint32_t y = 0; y < 8; ++y)
    for (uint32_t x = 0; x < 8; ++x) in.edit().row(y)[3 * x] = 255; // red
  video::ToTensor planar({.width = 4, .height = 2, .mean = {0.5F, 0.5F, 0.5F}, .deviation = {0.5F, 0.5F, 0.5F}});
  std::vector<float> t(planar.size());
  ASSERT_EQ(t.size(), 24U);
  ASSERT_TRUE(planar(in, t));
  EXPECT_FLOAT_EQ(t[0], 1);
  EXPECT_FLOAT_EQ(t[7], 1);
  EXPECT_FLOAT_EQ(t[8], -1);
  video::ToTensor mixed({.width = 4, .height = 2, .planar = false});
  ASSERT_TRUE(mixed(in, t));
  EXPECT_FLOAT_EQ(t[0], 1);
  EXPECT_FLOAT_EQ(t[1], 0);
  EXPECT_FLOAT_EQ(t[3], 1);
  video::ToTensor gray({.width = 4, .height = 2, .gray = true});
  EXPECT_FALSE(gray(in, t));
  ASSERT_TRUE(gray(video::picture({.width = 8, .height = 8, .pixels = Pixels::Nv12}, 235), std::span(t).first(8)));
  EXPECT_FLOAT_EQ(t[0], 1) << "235 is white";
}

TEST(VideoFilter, TensorOfBytes) {
  Frame in = video::picture({.width = 8, .height = 8, .pixels = Pixels::Rgb}, 0);
  for (uint32_t y = 0; y < 8; ++y)
    for (uint32_t x = 0; x < 8; ++x) in.edit().row(y)[3 * x] = 200; // red
  video::ToTensor bgr({.width = 4, .height = 2, .bgr = true});
  std::vector<uint8_t> four(32, 7);
  ASSERT_TRUE(bgr(in, four));
  EXPECT_EQ((std::vector<uint8_t>(four.begin(), four.begin() + 5)), (std::vector<uint8_t>{0, 0, 200, 255, 0}));
  std::vector<uint8_t> planar(24);
  ASSERT_TRUE(bgr(in, planar));
  EXPECT_EQ(planar[0], 0);
  EXPECT_EQ(planar[16], 200);
  EXPECT_FALSE(bgr(in, std::span(four).first(30)));
  EXPECT_FALSE(bgr({}, planar));
  // The numbers of a colour go with it.
  video::ToTensor turned({.width = 4, .height = 2, .mean = {0.5F, 0, 0}, .bgr = true});
  std::vector<float> t(24);
  ASSERT_TRUE(turned(in, t));
  EXPECT_NEAR(t[16], 200 / 255.F - 0.5F, 1e-6);
  EXPECT_FLOAT_EQ(t[0], 0);
}

TEST(VideoFilter, TensorOfTheSameShape) {
  const Format wide{.width = 80, .height = 40, .pixels = Pixels::Rgb};
  Frame in = video::picture(wide, 0);
  for (uint32_t y = 0; y < 40; ++y) std::memset(in.edit().row(y), 255, 240);
  for (const bool planar : {true, false}) {
    video::ToTensor to({.width = 20, .height = 20, .planar = planar, .keep_shape = true});
    std::vector<float> t(to.size());
    ASSERT_TRUE(to(in, t));
    for (std::size_t y = 0; y < 20; ++y)
      for (std::size_t x = 0; x < 20; ++x)
        for (std::size_t c = 0; c < 3; ++c) ASSERT_NEAR(t[planar ? c * 400 + y * 20 + x : (y * 20 + x) * 3 + c], y >= 5 && y < 15 ? 1 : 114 / 255.F, 0.01) << y;
    EXPECT_EQ(to.back(wide, 0, 0.25, 1, 0.5), (video::Rect{0, 0, 80, 40}));
    EXPECT_EQ(to.back(wide, 0.5, 0.5, 0.25, 0.125), (video::Rect{40, 20, 20, 10}));
    EXPECT_EQ(to.back(wide, -3, 0, 9, 9), (video::Rect{0, 0, 80, 40})); // clipped
    EXPECT_EQ(to.back(wide, NAN, 0, NAN, 9).width, 0U);
    // Another shape with the same object.
    const Format tall{.width = 10, .height = 40, .pixels = Pixels::Rgb};
    Frame other = video::picture(tall, 0);
    for (uint32_t y = 0; y < 40; ++y) std::memset(other.edit().row(y), 255, 30);
    ASSERT_TRUE(to(other, t));
    EXPECT_NEAR(t[0], 114 / 255.F, 0.01);
    EXPECT_EQ(to.back(tall, 0.375, 0, 0.25, 1).height, 40U);
  }
  const video::ToTensor stretched({.width = 20, .height = 20});
  EXPECT_EQ(stretched.back(wide, 0.5, 0.5, 0.5, 0.5), (video::Rect{40, 20, 40, 20}));
}

TEST(VideoFilter, OnesThatNeedPlanes) {
  // Where the colours are half as many as the pixels, side by side, planes are made first.
  for (const Pixels p : {Pixels::Yuyv, Pixels::Rgb}) {
    const Frame in = scene({.width = 34, .height = 18, .pixels = p});
    const auto flipped = video::Flip(true)(in);
    ASSERT_TRUE(flipped);
    const auto blurred = video::Blur(1)(in);
    ASSERT_TRUE(blurred);
    EXPECT_EQ(blurred->pixels(), p == Pixels::Yuyv ? Pixels::Nv12 : p);
    EXPECT_EQ(blurred->width(), 34U);
  }
  const Frame in = scene({.width = 34, .height = 18, .pixels = Pixels::I420});
  const auto blurred = video::Blur(2)(in);
  ASSERT_TRUE(blurred);
  EXPECT_EQ(psnr(in, *blurred, 1), 100) << "only the brightness";
  EXPECT_FALSE(video::Flip(true)({}));
  EXPECT_FALSE(video::Blur(1)({}));
}
TEST(VideoFilter, Crop) {
  const Frame in = scene({.width = 34, .height = 18, .pixels = Pixels::Gray});
  const auto part = video::Crop({.x = 10, .y = 4, .width = 8, .height = 6})(in);
  ASSERT_TRUE(part);
  EXPECT_EQ(part->plane().data, in.plane().row(4) + 10);
  EXPECT_FALSE(video::Crop({.x = 30, .y = 4, .width = 8, .height = 6})(in));
  video::Motion motion;
  EXPECT_TRUE(motion.controls().set("threshold", 0.2));
}

TEST(VideoFilter, MotionFindsWhatMoves) {
  video::Motion motion;
  const Format f{.width = 320, .height = 240, .pixels = Pixels::Nv12};
  Frame a = video::picture(f);
  video::draw_pattern(a, 0);
  EXPECT_EQ(motion(a)->share, 0);
  EXPECT_EQ(motion(a)->share, 0);
  video::draw_pattern(a, 30);
  const auto seen = motion(a);
  EXPECT_GT(seen->share, 0.01);
  EXPECT_LT(seen->share, 0.1);
  const auto r = video::pattern_square(f, 30);
  EXPECT_LE(seen->where.x, r.x + 8);
  EXPECT_GE(seen->where.x + seen->where.width + 8, r.x + r.width);
}

TEST(VideoDraw, StaysInsideThePicture) {
  for (const Pixels p : {Pixels::Gray, Pixels::I420, Pixels::Nv12, Pixels::Rgb, Pixels::Bgra}) {
    Frame f = video::picture({.width = 33, .height = 21, .pixels = p}, 50);
    f.full_range = true;
    for (const video::Rect r : {video::Rect{4, 4, 10, 10}, video::Rect{30, 18, 100, 100}, video::Rect{100, 100, 5, 5}, video::Rect{0, 0, 0xFFFFFFFF, 0xFFFFFFFF}, video::Rect{0, 0, 0, 0}})
      ASSERT_TRUE(video::draw_rect(f, r, {255, 255, 255}));
    EXPECT_EQ(f.plane().row(4)[(f.plane().row_bytes / 33) * 6], 255);
    const Frame other = f;
    EXPECT_FALSE(video::draw_rect(f, {1, 1, 2, 2}, {0, 0, 0}));
  }
}

// ─── JPEG ─────────────────────────────────────────────────────────────────────

TEST(VideoDraw, AFullOne) {
  Frame f = video::picture({.width = 16, .height = 16, .pixels = Pixels::Rgb}, 0);
  ASSERT_TRUE(video::fill_rect(f, {.x = 12, .y = 2, .width = 100, .height = 3}, {1, 2, 3}));
  int n = 0;
  for (uint32_t y = 0; y < 16; ++y)
    for (uint32_t x = 0; x < 16; ++x) n += f.plane().row(y)[3 * x] == 1 && f.plane().row(y)[3 * x + 2] == 3 ? 1 : 0;
  EXPECT_EQ(n, 12);
  Frame none;
  EXPECT_FALSE(video::fill_rect(none, {.width = 1, .height = 1}, {}));
}

TEST(VideoJpeg, LooksTheSameAfterwards) {
  for (const Pixels p : kRaw)
    for (const auto [w, h] : {std::pair{128U, 96U}, std::pair{34U, 18U}, std::pair{33U, 17U}, std::pair{1U, 1U}, std::pair{16U, 1U}, std::pair{2U, 40U}}) {
      const Format f{w, h, p};
      if (!f.valid()) continue;
      const Frame in = scene(f);
      std::vector<uint8_t> jpeg;
      ASSERT_TRUE(video::encode_jpeg(in, 95, jpeg));
      const auto format = video::jpeg_format(jpeg);
      ASSERT_TRUE(format);
      EXPECT_EQ(*format, (Format{w, h, p == Pixels::Gray ? Pixels::Gray : Pixels::I420}));
      Frame out = video::picture(*format);
      ASSERT_TRUE(video::decode_jpeg(jpeg, out));
      Frame expected = video::picture(*format);
      ASSERT_TRUE(video::convert(in, expected));
      for (std::size_t i = 0; i < static_cast<std::size_t>(format->planes()); ++i)
        EXPECT_GT(psnr(expected, out, i), i == 0 ? 36 : 30) << video::name_of(p) << ' ' << w << 'x' << h << " plane " << i;
    }
}

TEST(VideoJpeg, LessQualityIsLess) {
  const Frame in = scene({.width = 320, .height = 240, .pixels = Pixels::Nv12});
  std::size_t last = 0;
  for (const int q : {1, 10, 50, 90, 100}) {
    std::vector<uint8_t> jpeg;
    ASSERT_TRUE(video::encode_jpeg(in, q, jpeg));
    EXPECT_GT(jpeg.size(), last);
    last = jpeg.size();
    Frame out = video::picture({.width = 320, .height = 240, .pixels = Pixels::I420});
    EXPECT_TRUE(video::decode_jpeg(jpeg, out));
  }
  std::vector<uint8_t> none;
  EXPECT_FALSE(video::encode_jpeg(in, 0, none));
  EXPECT_FALSE(video::encode_jpeg(in, 101, none));
  EXPECT_FALSE(video::encode_jpeg(Frame(), 50, none));
}

TEST(VideoJpeg, NoiseAtFullQuality) { // the longest codes there are
  std::minstd_rand random(3);
  Frame in = video::picture({.width = 64, .height = 64, .pixels = Pixels::I420});
  in.full_range = true;
  for (std::size_t i = 0; i < 3; ++i)
    for (uint32_t y = 0; y < in.plane(i).rows; ++y)
      for (uint32_t x = 0; x < in.plane(i).row_bytes; ++x) in.edit(i).row(y)[x] = random() % 2 != 0 ? 255 : 0;
  std::vector<uint8_t> jpeg;
  ASSERT_TRUE(video::encode_jpeg(in, 100, jpeg));
  Frame out = video::picture(in.format());
  ASSERT_TRUE(video::decode_jpeg(jpeg, out));
  EXPECT_GT(psnr(in, out), 40);
}

TEST(VideoJpeg, CamerasLeaveOutTheTables) {
  const Frame in = scene({.width = 64, .height = 32, .pixels = Pixels::Nv12});
  std::vector<uint8_t> jpeg;
  ASSERT_TRUE(video::encode_jpeg(in, 80, jpeg));
  std::vector<uint8_t> without;
  for (std::size_t i = 0; i < jpeg.size();) {
    if (i >= 2 && jpeg[i] == 0xFF && jpeg[i + 1] == 0xC4) {
      i += 2 + (std::size_t{jpeg[i + 2]} << 8U | jpeg[i + 3]);
      continue;
    }
    without.push_back(jpeg[i++]);
    if (jpeg[i - 1] == 0xDA && jpeg[i - 2] == 0xFF) { // the pixels
      without.insert(without.end(), jpeg.begin() + static_cast<std::ptrdiff_t>(i), jpeg.end());
      break;
    }
  }
  ASSERT_LT(without.size() + 400, jpeg.size());
  Frame a = video::picture({.width = 64, .height = 32, .pixels = Pixels::I420});
  Frame b = video::picture(a.format());
  ASSERT_TRUE(video::decode_jpeg(jpeg, a));
  ASSERT_TRUE(video::decode_jpeg(without, b));
  EXPECT_EQ(psnr(a, b), 100);
}

/// 33 x 17, red until x = 16 and then blue, from another program: colours of every size, a restart after each unit, no tables.
TEST(VideoJpeg, RestartsAndColoursOfEverySize) {
  const auto bytes_of = [](std::string_view hex) {
    std::vector<uint8_t> b;
    for (std::size_t i = 0; i < hex.size(); i += 2) b.push_back(static_cast<uint8_t>(std::stoi(std::string(hex.substr(i, 2)), nullptr, 16)));
    return b;
  };
  const std::string head =
      "ffd8ffdb004300100b0c0e0c0a100e0d0e1211101318281a181616183123251d283a333d3c3933383740485c4e404457453738506d51575f62676867"
      "3e4d71797064785c656763ffdb0043011112121815182f1a1a2f63423842636363636363636363636363636363636363636363636363636363636363"
      "6363636363636363636363636363636363636363";
  const std::array<std::string, 3> rest{
      // 4:4:4
      "ffc00011080011002103011100021101031101ffdd00040001ffda000c03010002110311003f00a55c87d09fffd0a55c87d09fffd1c5afa1323fffd2"
      "c5afa1323fffd3c5afa1323fffd4a55c87d09fffd5a55c87d09fffd6c5afa1323fffd7c5afa1323fffd0c5afa1323fffd1a55c87d09fffd2a55c87d0"
      "9fffd3c5afa1323fffd4c5afa1323fffd5c5afa1323fffd9",
      // 4:2:2
      "ffc00011080011002103012100021101031101ffdd00040001ffda000c03010002110311003f00a545721f427fffd0c5a2be84c8ffd1c5a2be84c8ff"
      "d2a545721f427fffd3c5a2be84c8ffd4c5a2be84c8ffd5a545721f427fffd6c5a2be84c8ffd7c5a2be84c8ffd9",
      // 4:2:0
      "ffc00011080011002103012200021101031101ffdd00040001ffda000c03010002110311003f00a545145721f427ffd0c5a28a2be84c8fffd1c5a28a"
      "2be84c8fffd2a545145721f427ffd3c5a28a2be84c8fffd4c5a28a2be84c8fffd9"};
  for (const auto &r : rest) {
    const auto jpeg = bytes_of(head + r);
    const auto format = video::jpeg_format(jpeg);
    ASSERT_TRUE(format);
    EXPECT_EQ(*format, (Format{33, 17, Pixels::I420}));
    Frame out = video::picture(*format);
    ASSERT_TRUE(video::decode_jpeg(jpeg, out));
    for (const uint32_t y : {0U, 7U, 16U}) {
      EXPECT_NEAR(out.plane(0).row(y)[3], 102, 6) << y;
      EXPECT_NEAR(out.plane(0).row(y)[32], 76, 6) << y;
      EXPECT_NEAR(out.plane(1).row(y / 2)[1], 104, 6) << y;
      EXPECT_NEAR(out.plane(1).row(y / 2)[16], 198, 6) << y;
      EXPECT_NEAR(out.plane(2).row(y / 2)[1], 198, 6) << y;
      EXPECT_NEAR(out.plane(2).row(y / 2)[16], 117, 6) << y;
    }
    // The first restart has the wrong number, or is not there.
    auto wrong = jpeg;
    for (std::size_t i = 0; i + 1 < wrong.size(); ++i)
      if (wrong[i] == 0xFF && wrong[i + 1] == 0xD0) wrong[i + 1] = 0xD3;
    EXPECT_FALSE(video::decode_jpeg(wrong, out));
  }
}

TEST(VideoJpeg, AsAFrame) {
  struct Kept final : video::Buffer {
    std::vector<uint8_t> bytes;
    void release() noexcept override {}
  } kept;
  const Frame in = scene({.width = 48, .height = 32, .pixels = Pixels::Nv12});
  ASSERT_TRUE(video::encode_jpeg(in, 90, kept.bytes));
  const auto frame = [&] {
    std::array<video::Plane, Frame::kPlanes> planes{};
    planes[0] = {.data = kept.bytes.data(), .stride = 0, .row_bytes = static_cast<uint32_t>(kept.bytes.size()), .rows = 1};
    Frame f(kept, {.width = 48, .height = 32, .pixels = Pixels::Jpeg}, planes);
    f.number = 7;
    return f;
  };
  std::vector<uint8_t> out;
  ASSERT_TRUE(video::encode_jpeg(frame(), 10, out));
  EXPECT_EQ(out, kept.bytes) << "it is one already";
  for (const Pixels p : {Pixels::I420, Pixels::Nv12}) {
    video::Convert convert(p);
    const auto f = convert(frame());
    ASSERT_TRUE(f);
    EXPECT_EQ(f->pixels(), p);
    EXPECT_EQ(f->number, 7U);
    EXPECT_GT(psnr(in, *f), 30);
  }
  // All that need planes take it, too.
  EXPECT_TRUE(video::Flip(true)(frame()));
  EXPECT_TRUE(video::Blur(1)(frame()));
  video::Convert same(Pixels::I420);
  std::vector<Frame> all;
  for (auto f = same(frame()); f; f = same(frame())) all.push_back(std::move(*f));
  EXPECT_EQ(all.size(), 8U);
  EXPECT_EQ(same(frame()).error(), std::errc::no_buffer_space);
  all.clear();
  kept.bytes.resize(kept.bytes.size() / 2);
  EXPECT_FALSE(same(frame()));
  kept.bytes.assign(20, 0);
  EXPECT_FALSE(same(frame()));
  EXPECT_FALSE(video::Flip(true)(frame()));
  EXPECT_FALSE(video::Blur(1)(frame()));
}

TEST(VideoJpeg, DamagedOnesAreErrors) {
  const Frame in = scene({.width = 48, .height = 32, .pixels = Pixels::Nv12});
  std::vector<uint8_t> jpeg;
  ASSERT_TRUE(video::encode_jpeg(in, 80, jpeg));
  Frame out = video::picture({.width = 48, .height = 32, .pixels = Pixels::I420});
  for (std::size_t n = 0; n + 8 < jpeg.size(); ++n) EXPECT_FALSE(video::decode_jpeg(std::span(jpeg).first(n), out)) << n;
  std::minstd_rand random(5);
  for (int i = 0; i < 3000; ++i) { // whatever happens, it must not read or write where it should not
    auto broken = jpeg;
    for (int k = 0; k < 4; ++k) broken[random() % broken.size()] = static_cast<uint8_t>(random());
    (void)video::decode_jpeg(broken, out);
  }
  Frame other = video::picture({.width = 32, .height = 32, .pixels = Pixels::I420});
  EXPECT_FALSE(video::decode_jpeg(jpeg, other));
  auto progressive = jpeg;
  for (std::size_t i = 0; i + 1 < progressive.size(); ++i)
    if (progressive[i] == 0xFF && progressive[i + 1] == 0xC0) progressive[i + 1] = 0xC2;
  EXPECT_EQ(video::decode_jpeg(progressive, out).error(), std::errc::not_supported);
}

// ─── Files ────────────────────────────────────────────────────────────────────

TEST(VideoFile, Y4mGivesEachPictureOnce) {
  const File file("a.y4m", y4m(5));
  const auto s = video::open(file.path, {.real_time = false});
  ASSERT_TRUE(s);
  EXPECT_EQ((*s)->format(), (Format{32, 16, Pixels::I420}));
  in_reactor([&]() -> Task<void> {
    for (int i = 0; i < 5; ++i) {
      auto next = (*s)->next();
      const auto f = co_await next;
      EXPECT_TRUE(f);
      if (!f) co_return;
      EXPECT_EQ(f->number, static_cast<uint64_t>(i));
      EXPECT_EQ(f->plane().data[0], i);
      EXPECT_EQ(f->plane(2).row(7)[15], i);
    }
    auto next = (*s)->next();
    EXPECT_FALSE(co_await next);
    EXPECT_FALSE((*s)->error());
  });
  EXPECT_EQ((*s)->stats().frames, 5U);
}

TEST(VideoFile, AtItsOwnPace) {
  const File file("b.y4m", y4m(100));
  const auto time = std::make_shared<video::ManualClock>();
  const auto s = video::open(file.path, {.time = time});
  ASSERT_TRUE(s);
  std::atomic<int> got{0};
  const auto wait_for = [&](int n) {
    for (const auto until = Clock::now() + 20s; got < n && Clock::now() < until;) std::this_thread::sleep_for(1ms);
    std::this_thread::sleep_for(5ms);
    EXPECT_EQ(got, n);
  };
  std::thread hand([&] { // 25 a second
    wait_for(1);
    time->advance(39ms);
    wait_for(1);
    time->advance(1ms);
    wait_for(2);
    EXPECT_TRUE((*s)->controls().set("speed", 2));
    time->advance(40ms);
    wait_for(3); // the time of the third was fixed before
    time->advance(20ms);
    wait_for(4);
    EXPECT_TRUE((*s)->controls().set("paused", 1));
    time->advance(20ms); // it is waiting for the fifth already
    wait_for(5);
    time->advance(10s);
    wait_for(5);
    EXPECT_TRUE((*s)->controls().set("paused", 0));
    time->advance(10ms); // what was missed does not come in a rush
    wait_for(6);
    (*s)->stop();
  });
  in_reactor([&]() -> Task<void> {
    for (;;) {
      auto next = (*s)->next();
      const auto f = co_await next;
      if (!f) break;
      ++got;
    }
  });
  hand.join();
}

TEST(VideoFile, LeavesOutWhatIsTooLate) {
  const File file("late.y4m", y4m(60)); // 25 a second, and each has its number in it
  const auto time = std::make_shared<video::ManualClock>();
  const auto see = [&](const Options &o, std::vector<std::chrono::milliseconds> busy) {
    const auto s = *video::open(file.path, o);
    std::vector<uint64_t> numbers;
    in_reactor([&]() -> Task<void> {
      for (const auto ms : busy) {
        auto next = s->next();
        const auto f = co_await next;
        if (!f) break;
        EXPECT_EQ(f->plane().data[0], f->number % 60) << "the number is that of the picture";
        numbers.push_back(f->number);
        time->advance(ms);
      }
    });
    EXPECT_FALSE(s->error());
    EXPECT_EQ(s->stats().frames, numbers.size());
    EXPECT_EQ(s->stats().dropped, numbers.back() + 1 - numbers.size());
    return numbers;
  };
  using All = std::vector<uint64_t>;
  EXPECT_EQ(see({.time = time}, {40ms, 200ms, 40ms, 40ms, 40ms}), (All{0, 1, 2, 3, 4})) << "without it none is left out";
  EXPECT_EQ(see({.time = time, .skip_late = true}, {40ms, 40ms, 40ms}), (All{0, 1, 2})) << "in time";
  EXPECT_EQ(see({.time = time, .skip_late = true}, {79ms, 41ms, 200ms, 40ms, 40ms}), (All{0, 1, 3, 8, 9}));
  EXPECT_EQ(see({.time = time, .skip_late = true}, {1h, 40ms, 40ms}), (All{0, 1, 2})) << "the computer has slept";
  EXPECT_EQ(see({.loop = true, .time = time, .skip_late = true}, {1s, 1s, 1s, 1s}), (All{0, 25, 50, 75})) << "also over the end";
  EXPECT_EQ(see({.time = time, .skip_late = true}, {1s, 1s, 1s, 1s}), (All{0, 25, 50})) << "the end comes while it leaves out";
  EXPECT_EQ(see({.real_time = false, .time = time, .skip_late = true}, {1s, 1s}), (All{0, 1})) << "then there is no late";
}

TEST(VideoFile, SoManyTimes) {
  const File file("times.y4m", y4m(3));
  const auto plays = [&](const std::string &path, const Options &o, double loop = -1) {
    const auto s = *video::open(path, o);
    if (loop >= 0) EXPECT_TRUE(s->controls().set("loop", loop));
    int n = 0;
    in_reactor([&]() -> Task<void> {
      while (n < 50) {
        auto next = s->next();
        const auto f = co_await next;
        if (!f) break;
        EXPECT_EQ(f->plane().data[0], n % 3);
        ++n;
      }
    });
    EXPECT_FALSE(s->error());
    return n;
  };
  EXPECT_EQ(plays(file.path, {.real_time = false}), 3);
  EXPECT_EQ(plays(file.path, {.real_time = false, .times = 1}), 3);
  EXPECT_EQ(plays(file.path, {.real_time = false, .times = 4}), 12);
  EXPECT_EQ(plays(file.path, {.real_time = false, .loop = true, .times = 2}), 6) << "the number says more";
  EXPECT_EQ(plays(file.path, {.real_time = false, .times = 2}, 1), 50) << "changed while it runs";
  const File empty("none.y4m", y4m(0));
  EXPECT_EQ(plays(empty.path, {.real_time = false, .times = 1'000'000'000}), 0);
}

TEST(VideoFile, APauseIsNotLate) {
  const File file("pause.y4m", y4m(20));
  const auto s = *video::open(file.path, {.skip_late = true});
  in_reactor([&]() -> Task<void> {
    for (uint64_t i = 0; i < 3; ++i) {
      auto next = s->next();
      const auto f = co_await next;
      EXPECT_EQ(f->number, i);
      if (i == 2) break;
      EXPECT_TRUE(s->controls().set("paused", 1));
      std::thread later([&] {
        std::this_thread::sleep_for(300ms);
        EXPECT_TRUE(s->controls().set("paused", 0));
      });
      auto after = s->next();
      const auto g = co_await after;
      later.join();
      EXPECT_EQ(g->number, ++i);
    }
  });
  EXPECT_EQ(s->stats().dropped, 0U);
}

TEST(VideoFile, LoopAndTheEnd) {
  const File file("c.y4m", y4m(3));
  const auto s = video::open(file.path, {.real_time = false, .loop = true});
  ASSERT_TRUE(s);
  in_reactor([&]() -> Task<void> {
    for (int i = 0; i < 10; ++i) {
      auto next = (*s)->next();
      const auto f = co_await next;
      EXPECT_EQ(f->plane().data[0], i % 3);
      EXPECT_EQ(f->number, static_cast<uint64_t>(i));
    }
    EXPECT_TRUE((*s)->controls().set("loop", 0));
    int rest = 0;
    for (;; ++rest) {
      auto next = (*s)->next();
      const auto f = co_await next;
      if (!f) break;
    }
    EXPECT_EQ(rest, 2);
  });
  const File empty("d.y4m", y4m(0));
  const auto e = video::open(empty.path, {.loop = true});
  in_reactor([&]() -> Task<void> {
    auto next = (*e)->next();
    EXPECT_FALSE(co_await next);
  });
}

TEST(VideoFile, BadFiles) {
  const auto opened = [](std::string_view content, const std::string &name = "x.y4m") {
    const File file(name, content);
    const auto s = video::open(file.path);
    return s ? std::error_code() : s.error();
  };
  EXPECT_EQ(opened(""), std::errc::illegal_byte_sequence);
  EXPECT_EQ(opened("RIFF....\n"), std::errc::illegal_byte_sequence);
  EXPECT_TRUE(opened("YUV4MPEG2 W0 H4\n"));
  EXPECT_TRUE(opened("YUV4MPEG2 W99999999999 H4\n"));
  EXPECT_TRUE(opened("YUV4MPEG2 W-4 H4\n"));
  EXPECT_TRUE(opened("YUV4MPEG2 H4\n"));
  EXPECT_TRUE(opened(std::string("YUV4MPEG2 ") + std::string(5000, 'X')));
  EXPECT_EQ(opened("YUV4MPEG2 W4 H4 C444\n"), std::errc::not_supported);
  EXPECT_FALSE(opened("YUV4MPEG2 W4 H4 F0:0 Ip A1:1 Cmono XFOO\n"));
  EXPECT_TRUE(opened("not a jpeg", "x.mjpeg"));
  EXPECT_TRUE(opened("not a jpeg", "x.jpg"));
  EXPECT_EQ(video::open("/nowhere/x.y4m").error(), std::errc::no_such_file_or_directory);
  EXPECT_EQ(video::open("x.avi").error(), std::errc::not_supported);
  EXPECT_EQ(video::open("").error(), std::errc::not_supported);

  std::string cut = y4m(3);
  cut.resize(cut.size() - 10);
  const File file("cut.y4m", cut);
  const auto s = video::open(file.path, {.real_time = false});
  in_reactor([&]() -> Task<void> {
    int n = 0;
    for (;; ++n) {
      auto next = (*s)->next();
      const auto f = co_await next;
      if (!f) break;
    }
    EXPECT_EQ(n, 2);
    EXPECT_EQ((*s)->error(), std::errc::bad_message);
  });
}

TEST(VideoFile, Mjpeg) {
  std::string all = "rubbish";
  for (int i = 0; i < 4; ++i) {
    std::vector<uint8_t> jpeg;
    ASSERT_TRUE(video::encode_jpeg(video::picture({.width = 40, .height = 24, .pixels = Pixels::Gray}, static_cast<uint8_t>(50 * i + 16)), 90, jpeg));
    // With a small picture inside, as cameras do it.
    std::vector<uint8_t> small;
    ASSERT_TRUE(video::encode_jpeg(video::picture({.width = 8, .height = 8, .pixels = Pixels::Gray}, 1), 50, small));
    const std::size_t n = small.size() + 2;
    const std::vector<uint8_t> app{0xFF, 0xE1, static_cast<uint8_t>(n >> 8U), static_cast<uint8_t>(n)};
    jpeg.insert(jpeg.begin() + 2, small.begin(), small.end());
    jpeg.insert(jpeg.begin() + 2, app.begin(), app.end());
    all.append(jpeg.begin(), jpeg.end());
  }
  const File file("a.mjpeg", all);
  const auto s = video::open(file.path, {.real_time = false});
  ASSERT_TRUE(s) << s.error().message();
  EXPECT_EQ((*s)->format(), (Format{40, 24, Pixels::Gray}));
  in_reactor([&]() -> Task<void> {
    int n = 0;
    for (;; ++n) {
      auto next = (*s)->next();
      const auto f = co_await next;
      if (!f) break;
      EXPECT_NEAR(f->plane().row(5)[5], n * 50 * 255 / 219, 2);
    }
    EXPECT_EQ(n, 4);
    EXPECT_FALSE((*s)->error());
  });
}

TEST(VideoFile, LargeOnesAgainAndAgain) {
  std::vector<uint8_t> jpeg;
  ASSERT_TRUE(video::encode_jpeg(video::picture({.width = 40, .height = 24, .pixels = Pixels::Gray}, 100), 90, jpeg));
  const File one("l.jpg", std::string(jpeg.begin(), jpeg.end()));
  const File large("l.y4m", y4m(2, 640, 480)); // more than is read ahead
  for (const auto &path : {one.path, large.path}) {
    const auto s = video::open(path, {.real_time = false, .loop = true});
    ASSERT_TRUE(s) << s.error().message();
    EXPECT_EQ((*s)->name(), path);
    EXPECT_TRUE((*s)->start());
    in_reactor([&]() -> Task<void> {
      for (uint64_t i = 0; i < 5; ++i) {
        auto next = (*s)->next();
        const auto f = co_await next;
        EXPECT_TRUE(f);
        if (f && path == large.path) EXPECT_EQ(f->plane().row(479)[639], i % 2);
      }
    });
  }
  const File cut("m.y4m", y4m(1, 640, 480).substr(0, 200'000));
  const auto s = video::open(cut.path, {.real_time = false});
  in_reactor([&]() -> Task<void> {
    auto next = (*s)->next();
    EXPECT_FALSE(co_await next);
    EXPECT_EQ((*s)->error(), std::errc::bad_message);
  });
  // What can be opened but not read.
  EXPECT_EQ(video::read_y4m(::open("/tmp", O_RDONLY | O_CLOEXEC)).error(), std::errc::is_a_directory);
}

TEST(VideoFile, StopEndsAPipeWhereNothingComes) {
  std::array<int, 2> pipe{};
  ASSERT_EQ(::pipe(pipe.data()), 0);
  const std::string begin = y4m(1);
  ASSERT_EQ(::write(pipe[1], begin.data(), begin.size()), static_cast<ssize_t>(begin.size()));
  auto reader = video::read_y4m(pipe[0]);
  ASSERT_TRUE(reader);
  const auto s = video::play("pipe", std::move(*reader));
  std::thread stopper;
  in_reactor([&]() -> Task<void> {
    auto first = (*s)->next();
    EXPECT_TRUE(co_await first);
    stopper = std::thread([&] {
      std::this_thread::sleep_for(30ms);
      (*s)->stop();
    });
    auto second = (*s)->next();
    EXPECT_FALSE(co_await second);
    EXPECT_FALSE((*s)->error());
  });
  stopper.join();
  ::close(pipe[1]);
}

TEST(VideoFile, SlowReaderLosesNothing) { // all pictures of the source in use: it has to wait
  const File file("e.y4m", y4m(20));
  const auto s = video::open(file.path, {.buffers = 2, .real_time = false});
  in_reactor([&]() -> Task<void> {
    std::vector<Frame> kept;
    int n = 0;
    for (;; ++n) {
      auto next = (*s)->next();
      auto f = co_await next;
      if (!f) break;
      EXPECT_EQ(f->plane().data[0], n);
      kept.push_back(std::move(*f));
      if (kept.size() == 2) kept.erase(kept.begin());
    }
    EXPECT_EQ(n, 20);
  });
}

TEST(VideoSource, PatternAndOwnOpeners) {
  const auto s = video::open("pattern:", {.width = 64, .height = 48, .pixels = Pixels::Gray, .real_time = false});
  ASSERT_TRUE(s);
  in_reactor([&]() -> Task<void> {
    for (uint64_t i = 0; i < 40; ++i) {
      auto next = (*s)->next();
      const auto f = co_await next;
      const auto r = video::pattern_square(f->format(), i);
      EXPECT_EQ(f->plane().row(r.y + 1)[r.x + 1], 235);
      EXPECT_LE(r.x + r.width, 64U);
      EXPECT_LE(r.y + r.height, 48U);
    }
  });
  video::add_opener([](const std::string &what, const Options &) -> std::optional<Result<video::SourcePtr>> {
    if (what != "mine:") return std::nullopt;
    return std::make_shared<video::FakeSource>();
  });
  EXPECT_EQ((*video::open("mine:"))->name(), "fake");
  (void)video::cameras(); // none is as good as some
  EXPECT_NEAR((*video::open("pattern:", {.fps = 12}))->fps(), 12, 1e-9);
  EXPECT_NEAR((*video::open("pattern:"))->fps(), 30, 1e-9);
}

TEST(VideoSource, ModesOfWhatIsNoCamera) {
  const auto text = [](const std::string &what) {
    const auto all = video::modes(what);
    return !all ? all.error().message() : all->size() != 1 ? "not one" : std::format("{}", all->front());
  };
  EXPECT_EQ(text("pattern:"), "640x480 nv12 30 fps");
  const File file("modes.y4m", y4m(3));
  const auto s = *video::open(file.path);
  const auto one = video::modes(file.path)->at(0);
  EXPECT_EQ(one.format, s->format());
  EXPECT_EQ(one.rates, std::vector<double>{25});
  EXPECT_EQ((*video::open(file.path, one.options()))->format(), one.format);

  // What has been added comes first, also in the place of the camera.
  const auto on = std::make_shared<bool>(true); // it stays there for the other tests
  const auto fake = std::make_shared<video::FakeSource>();
  video::add_opener([on, fake](const std::string &what, const Options &) -> std::optional<Result<video::SourcePtr>> {
    if (!*on || (what != "camera:" && what != "broken:" && what != "vague:")) return std::nullopt;
    if (what == "broken:") return std::unexpected(std::make_error_code(std::errc::host_unreachable));
    if (what == "vague:") return std::make_shared<video::FakeSource>(Format{});
    return fake;
  });
  EXPECT_EQ(text("camera:"), "64x48 nv12");
  fake->set_fps(29.97);
  EXPECT_EQ(text("camera:"), "64x48 nv12 29.97 fps");
  EXPECT_EQ(fake->starts(), 0);
  EXPECT_EQ(video::modes("broken:").error(), std::errc::host_unreachable);
  EXPECT_TRUE(video::modes("vague:")->empty()) << "does not know it yet";
  *on = false;

  EXPECT_EQ(video::modes("/nowhere.y4m").error(), std::errc::no_such_file_or_directory);
  EXPECT_FALSE(video::modes("shm:nobody_sends_this"));
  const std::string pipe = file.path + ".pipe.y4m";
  ASSERT_EQ(::mkfifo(pipe.c_str(), 0600), 0);
  for (const std::string &no : {std::string("-"), pipe, std::string("what.txt"), std::string()}) EXPECT_EQ(video::modes(no).error(), std::errc::not_supported) << no;
  ::unlink(pipe.c_str());
}

TEST(VideoSource, AModeAsText) {
  EXPECT_EQ(std::format("{}", video::Mode{.format = {1280, 720, Pixels::Nv12}, .min_fps = 15, .max_fps = 30}), "1280x720 nv12 15-30 fps");
  EXPECT_EQ(std::format("{}", video::Mode{.format = {640, 480, Pixels::Yuyv}, .min_fps = 5, .max_fps = 30, .rates = {30, 29.97, 5}}), "640x480 yuyv 30, 29.97, 5 fps");
  EXPECT_EQ(std::format("{}", video::Mode{.format = {640, 480, Pixels::Gray}}), "640x480 gray");
  EXPECT_EQ(std::format("[{:>14}]", Format{640, 480, Pixels::Gray}), "[  640x480 gray]");
}

TEST(VideoSource, WhetherAModeHasThatRate) {
  const video::Mode range{.min_fps = 15, .max_fps = 30};
  EXPECT_TRUE(range.has(15) && range.has(24.5) && range.has(30));
  EXPECT_FALSE(range.has(10) || range.has(31));
  const video::Mode list{.min_fps = 5, .max_fps = 29.97, .rates = {29.97, 15, 5}};
  EXPECT_TRUE(list.has(30) && list.has(15));
  EXPECT_FALSE(list.has(20));
  EXPECT_FALSE(video::Mode{}.has(30)) << "nobody knows";
}

TEST(VideoSource, BeginningOfAPipeline) {
  const auto camera = std::make_shared<video::FakeSource>();
  camera->push_pattern(30);
  camera->end();
  Dispatcher d(1);
  video::Chain chain;
  chain.add<video::Resize>("size", 32, 24);
  OffloadPool threads(1); // ends before the chain does
  auto pipeline = pipeline_builder<Frame>().with_source(video::from(camera), 2).add(video::through(chain, threads)).build();
  int n = 0;
  const auto drain = [](auto &p, int &count, Dispatcher &dispatcher) -> Task<void> {
    while (auto f = co_await p.output()->recv()) {
      EXPECT_EQ(f->value.number, static_cast<uint64_t>(count));
      EXPECT_EQ(f->value.width(), 32U);
      ++count;
    }
    dispatcher.stop();
  };
  d.spawn(drain(pipeline, n, d));
  ASSERT_TRUE(pipeline.start(d));
  d.run();
  EXPECT_EQ(n, 30);
  EXPECT_EQ(camera->starts(), 1);

  const auto broken = std::make_shared<video::FakeSource>();
  broken->refuse_to_start(std::errc::permission_denied);
  auto other = pipeline_builder<Frame>().with_source(video::from(broken), 2).add([](Frame f) { return f; }).build();
  EXPECT_EQ(other.start(d).error(), std::errc::permission_denied);
}

// ─── Sources that come back ───────────────────────────────────────────────────

TEST(VideoReconnect, OpensAgainAndSetsAgain) {
  const auto time = std::make_shared<video::ManualClock>();
  std::atomic<int> opened{0};
  std::vector<std::shared_ptr<video::FakeSource>> made;
  std::mutex mutex;
  const auto s = video::reconnecting(
      [&]() -> Result<video::SourcePtr> {
        const int n = opened++;
        if (n == 1 || n == 2) return std::unexpected(std::make_error_code(std::errc::no_such_device));
        auto f = std::make_shared<video::FakeSource>();
        f->push_pattern(3);
        if (n == 0) f->fail(std::errc::io_error);
        else f->end();
        const std::scoped_lock lock(mutex);
        made.push_back(f);
        return f;
      },
      {.first_wait = 100ms, .time = time});
  ASSERT_TRUE(s);
  EXPECT_TRUE((*s)->controls().set("exposure", 55));
  std::atomic<bool> over{false};
  std::thread hand([&] {
    while (!over) {
      if (time->sleepers() > 0) time->advance(10ms);
      std::this_thread::sleep_for(100us);
    }
  });
  const auto begin = time->now();
  in_reactor([&]() -> Task<void> {
    for (uint64_t i = 0; i < 6; ++i) {
      auto next = (*s)->next();
      const auto f = co_await next;
      EXPECT_TRUE(f);
      if (f) EXPECT_EQ(f->number, i);
    }
    auto next = (*s)->next();
    EXPECT_FALSE(co_await next);
    EXPECT_FALSE((*s)->error()) << "the second one ended properly";
  });
  over = true;
  hand.join();
  EXPECT_EQ(opened, 4);
  EXPECT_GE(time->now() - begin, 700ms) << "100, 200, 400";
  EXPECT_EQ(made[1]->controls().get("exposure"), 55);
}

TEST(VideoReconnect, IsAsTheOneThatIsThere) {
  const auto fake = std::make_shared<video::FakeSource>();
  const auto s = *video::reconnecting([&]() -> Result<video::SourcePtr> { return fake; });
  EXPECT_EQ(s->name(), "fake");
  EXPECT_EQ(s->format(), fake->format());
  fake->set_fps(25);
  EXPECT_EQ(s->fps(), 25);
  EXPECT_TRUE(s->start());
  EXPECT_EQ(fake->starts(), 1);
  EXPECT_EQ(s->controls().list().size(), 2U);
  fake->more_controls().add({.name = "zoom", .max = 3}, [] { return Result<double>(2); }, [](double) { return Result<void>(); });
  EXPECT_EQ(s->controls().list().size(), 3U);
  EXPECT_EQ(s->controls().get("zoom"), 2);
  EXPECT_FALSE(fake->stopped());
  s->stop();
  EXPECT_TRUE(fake->stopped());
  const auto none = *video::reconnecting([]() -> Result<video::SourcePtr> { return std::unexpected(std::make_error_code(std::errc::no_such_device)); });
  EXPECT_TRUE(none->start()) << "it tries again";
  EXPECT_TRUE(none->controls().list().empty());
  EXPECT_EQ(none->fps(), 0);
  EXPECT_EQ(none->controls().get("zoom").error(), std::errc::no_such_device);
  EXPECT_EQ(none->controls().set("zoom", 1).error(), std::errc::no_such_device);
}

TEST(VideoReconnect, GivesUpAndCanBeStopped) {
  const auto never = []() -> Result<video::SourcePtr> { return std::unexpected(std::make_error_code(std::errc::no_such_device)); };
  EXPECT_FALSE(video::reconnecting(never, {.attempts = 1}));
  const auto some = video::reconnecting(never, {.first_wait = 1ms, .attempts = 3});
  ASSERT_TRUE(some);
  const auto ever = video::reconnecting(never, {.first_wait = 1ms, .longest_wait = 2ms});
  std::thread stopper;
  in_reactor([&]() -> Task<void> {
    auto next = (*some)->next();
    EXPECT_FALSE(co_await next);
    EXPECT_EQ((*some)->error(), std::errc::no_such_device);
    stopper = std::thread([&] {
      std::this_thread::sleep_for(30ms);
      (*ever)->stop();
    });
    auto other = (*ever)->next();
    EXPECT_FALSE(co_await other);
  });
  stopper.join();
}

// ─── Something while there is nothing ─────────────────────────────────────────

TEST(VideoStandby, BlackWhileTheSourceIsSilent) {
  const auto fake = std::make_shared<video::FakeSource>(Format{64, 48, Pixels::Nv12});
  const auto s = video::with_standby(fake, {.after = 30ms, .fps = 200});
  EXPECT_EQ(s->format(), fake->format());
  EXPECT_EQ(s->name(), "fake");
  EXPECT_TRUE(s->controls().set("exposure", 20));
  in_reactor([&]() -> Task<void> {
    const auto get = [&]() -> Task<Frame> {
      auto next = s->next();
      auto f = co_await next;
      EXPECT_TRUE(f);
      co_return f ? *f : Frame();
    };
    fake->push_pattern(2);
    auto a = co_await get();
    EXPECT_FALSE(a.standby);
    a = co_await get();
    EXPECT_EQ(a.number, 1U);
    const auto begin = Clock::now();
    for (uint64_t i = 2; i < 6; ++i) {
      const auto b = co_await get();
      EXPECT_TRUE(b.standby);
      EXPECT_EQ(b.number, i) << "goes on";
      EXPECT_EQ(b.plane().row(47)[63], 16);
      EXPECT_EQ(b.plane(1).row(23)[63], 128);
      EXPECT_GE(b.taken, begin);
    }
    EXPECT_GE(Clock::now() - begin, 30ms + 3 * 5ms);
    fake->push_pattern();
    a = co_await get();
    EXPECT_FALSE(a.standby);
    EXPECT_EQ(a.number, 6U);
    fake->end();
    auto last = s->next();
    EXPECT_FALSE(co_await last) << "the end is the end";
  });
  EXPECT_FALSE(s->error());
  EXPECT_EQ(s->stats().frames, 7U);
}

TEST(VideoStandby, AfterAnErrorAndAfterTheEnd) {
  const auto see = [](bool broken, video::StandbyOptions o) {
    const auto fake = std::make_shared<video::FakeSource>(Format{32, 16, Pixels::Gray});
    o.after = 10s; // it does not wait for that: there is nothing to wait for
    o.fps = 500;
    const auto s = video::with_standby(fake, o);
    fake->push(video::picture({32, 16, Pixels::Gray}, 77));
    if (broken) fake->fail(std::errc::no_such_device);
    else fake->end();
    std::string seen;
    in_reactor([&]() -> Task<void> {
      for (int i = 0; i < 4; ++i) {
        auto next = s->next();
        const auto f = co_await next;
        if (!f) break;
        seen += (f->standby ? "s" : "f") + std::to_string(f->plane().row(15)[31]) + " ";
      }
      if (broken) EXPECT_EQ(s->error(), std::errc::no_such_device) << "can be seen meanwhile";
      s->stop();
      auto next = s->next();
      EXPECT_FALSE(co_await next);
      EXPECT_FALSE(s->error());
    });
    return seen;
  };
  using Show = video::StandbyOptions::Show;
  EXPECT_EQ(see(true, {}), "f77 s16 s16 s16 ");
  EXPECT_EQ(see(true, {.show = Show::Last}), "f77 s77 s77 s77 ");
  EXPECT_EQ(see(true, {.show = Show::Last, .picture = video::picture({32, 16, Pixels::Gray}, 5)}), "f77 s5 s5 s5 ");
  EXPECT_EQ(see(false, {}), "f77 ");
  EXPECT_EQ(see(false, {.show = Show::Last, .at_end = true}), "f77 s77 s77 s77 ");
}

TEST(VideoStandby, BlackInAllPixels) {
  for (const Pixels p : {Pixels::Gray, Pixels::I420, Pixels::Nv12, Pixels::Yuyv, Pixels::Rgb, Pixels::Bgra, Pixels::Jpeg}) {
    const auto s = video::with_standby(std::make_shared<video::FakeSource>(), {.after = 0ms, .format = {64, 48, p}});
    in_reactor([&]() -> Task<void> {
      auto next = s->next();
      const auto f = co_await next;
      EXPECT_TRUE(f);
      if (!f) co_return;
      EXPECT_EQ(f->format(), (Format{64, 48, p}));
      Frame rgb = video::picture({64, 48, Pixels::Rgb}, 99);
      if (p == Pixels::Jpeg) {
        Frame plain = video::picture({64, 48, Pixels::I420}, 99);
        EXPECT_TRUE(video::decode_jpeg({f->plane().data, f->plane().row_bytes}, plain));
        EXPECT_TRUE(video::convert(plain, rgb));
      } else {
        EXPECT_TRUE(video::convert(*f, rgb));
      }
      for (const uint32_t y : {0U, 47U})
        for (uint32_t x = 0; x < 3 * 64; ++x) EXPECT_LE(rgb.plane().row(y)[x], 2) << name_of(p);
      s->stop();
    });
  }
}

TEST(VideoStandby, TheLastOneIsACopy) { // the camera gets its memory back, and can be opened again
  for (const Pixels p : {Pixels::Nv12, Pixels::Jpeg}) {
    const auto fake = std::make_shared<video::FakeSource>(Format{64, 48, p});
    const auto pool = *video::FramePool::make({64, 48, p}, 1);
    const auto s = video::with_standby(fake, {.show = video::StandbyOptions::Show::Last, .after = 5ms, .fps = 500});
    in_reactor([&]() -> Task<void> {
      {
        Frame f = pool.try_get();
        std::memset(f.edit().data, 42, f.edit().row_bytes);
        fake->push(std::move(f));
      }
      for (int i = 0; i < 3; ++i) {
        auto next = s->next();
        const auto f = co_await next;
        EXPECT_TRUE(f);
        if (!f) break;
        EXPECT_EQ(f->standby, i > 0);
        EXPECT_EQ(f->plane().data[63], 42);
        EXPECT_EQ(f->format().pixels, p);
      }
      EXPECT_EQ(pool.free(), 1U);
      s->stop();
    });
  }
}

TEST(VideoStandby, FromTheBeginningWithACameraThatComesLater) {
  std::atomic<bool> there{false};
  const auto fake = std::make_shared<video::FakeSource>(Format{32, 16, Pixels::Nv12});
  fake->push_pattern(3);
  const auto camera = *video::reconnecting(
      [&]() -> Result<video::SourcePtr> {
        if (there) return fake;
        return std::unexpected(std::make_error_code(std::errc::no_such_device));
      },
      {.first_wait = 2ms, .longest_wait = 5ms});
  const auto s = video::with_standby(camera, {.after = 1ms, .fps = 300});
  EXPECT_EQ(s->format(), (Format{640, 480, Pixels::Nv12})) << "nobody knows better";
  EXPECT_TRUE(s->start());
  in_reactor([&]() -> Task<void> {
    uint64_t expected = 0;
    int real = 0;
    for (int i = 0; i < 2000 && real < 3; ++i) {
      if (i == 5) there = true;
      auto next = s->next();
      const auto f = co_await next;
      EXPECT_TRUE(f);
      if (!f) break;
      EXPECT_EQ(f->number, expected++);
      if (!f->standby) ++real;
      else if (i < 5) EXPECT_EQ(f->width(), 640U);
    }
    EXPECT_EQ(real, 3);
    EXPECT_EQ(s->format().width, 32U);
  });
  s->stop();
}

TEST(VideoStandby, CanBeStoppedAndDestroyedWhileItWaits) {
  for (int i = 0; i < 20; ++i) {
    const auto fake = std::make_shared<video::FakeSource>();
    auto s = video::with_standby(fake, {.after = 10s});
    std::thread other;
    in_reactor([&]() -> Task<void> {
      other = std::thread([&] {
        std::this_thread::sleep_for(std::chrono::microseconds(100 * i));
        s->stop();
      });
      auto next = s->next();
      EXPECT_FALSE(co_await next);
    });
    other.join();
    EXPECT_TRUE(fake->stopped());
  }
  // Given up by somebody who did not want to wait any longer, and asked again.
  const auto fake = std::make_shared<video::FakeSource>();
  auto s = video::with_standby(fake, {.after = 10s});
  in_reactor([&]() -> Task<void> {
    auto first = s->next();
    EXPECT_EQ((co_await with_timeout(std::move(first), 5ms)).error(), std::errc::timed_out);
    fake->push_pattern();
    auto next = s->next();
    const auto f = co_await next;
    EXPECT_TRUE(f && f->number == 0) << "the picture has not been lost";
    auto last = s->next();
    EXPECT_EQ((co_await with_timeout(std::move(last), 5ms)).error(), std::errc::timed_out);
    s.reset();
  });
}

TEST(VideoStandby, FiltersAndOtherProcessesKeepTheMark) {
  Frame f = video::picture({64, 48, Pixels::Nv12}, 16);
  f.standby = true;
  EXPECT_TRUE(f.crop({0, 0, 32, 32})->standby);
  video::Resize small(32, 24);
  EXPECT_TRUE(small(f)->standby);
  Frame other;
  other = f;
  EXPECT_TRUE(other.standby);
  const std::string name = "standby" + std::to_string(::getpid());
  auto out = video::SharedOutput::create(name, f.format());
  ASSERT_TRUE(out);
  const auto in = *video::open("shm:" + name);
  EXPECT_TRUE(out->send(f));
  in_reactor([&]() -> Task<void> {
    auto next = in->next();
    const auto g = co_await next;
    EXPECT_TRUE(g && g->standby);
  });
}

TEST(VideoAlways, GoesOnWhateverHappens) {
  struct World {
    std::shared_ptr<video::FakeSource> now;
    std::errc why = std::errc::no_such_device;
    int opened = 0;
    Options asked;
  };
  const auto w = std::make_shared<World>();
  video::add_opener([w](const std::string &what, const Options &o) -> std::optional<Result<video::SourcePtr>> {
    if (what != "pulled:out") return std::nullopt;
    ++w->opened;
    w->asked = o;
    if (!w->now) return std::unexpected(std::make_error_code(w->why));
    return w->now;
  });
  w->why = std::errc::not_supported;
  EXPECT_EQ(video::open_always("pulled:out").error(), std::errc::not_supported) << "that will not change";
  EXPECT_EQ(video::open_always("nothing of the kind").error(), std::errc::not_supported);
  w->why = std::errc::no_such_device;

  const auto s = *video::open_always("pulled:out", {.width = 32, .height = 16, .fps = 200, .pixels = Pixels::Gray}, {.after = 5ms});
  EXPECT_EQ(s->error(), std::errc::no_such_device) << "tells why there is none";
  EXPECT_EQ(s->name(), "pulled:out") << "nobody knows a better one";
  in_reactor([&]() -> Task<void> {
    const auto until = [&](bool standby) -> Task<bool> {
      for (int i = 0; i < 1000; ++i) {
        auto next = s->next();
        const auto f = co_await next;
        if (!f) co_return false;
        EXPECT_EQ(f->format(), (Format{32, 16, Pixels::Gray}));
        if (f->standby == standby) co_return true;
      }
      co_return false;
    };
    for (int round = 0; round < 3; ++round) {
      auto dark = until(true);
      EXPECT_TRUE(co_await dark);
      w->now = std::make_shared<video::FakeSource>(Format{32, 16, Pixels::Gray});
      w->now->push_pattern(2);
      auto back = until(false);
      EXPECT_TRUE(co_await back);
      EXPECT_FALSE(s->error());
      const auto old = std::exchange(w->now, nullptr);
      if (round == 1) old->end(); // as shm: does when the other process has ended
      else old->fail(std::errc::io_error);
    }
  });
  EXPECT_EQ(w->asked.fps, 200);
  s->stop();
  EXPECT_FALSE(s->error());

  // It opens a source that is there only once, and not a second time to look.
  w->now = std::make_shared<video::FakeSource>();
  w->opened = 0;
  EXPECT_TRUE(video::open_always("pulled:out"));
  EXPECT_EQ(w->opened, 1);
}

TEST(VideoAlways, FilesEnd) {
  const File file("always.y4m", y4m(3));
  const auto count = [&](video::StandbyOptions o) {
    const auto s = *video::open_always(file.path, {.real_time = false}, std::move(o));
    int n = 0;
    in_reactor([&]() -> Task<void> {
      while (n < 10) {
        auto next = s->next();
        const auto f = co_await next;
        if (!f) break;
        EXPECT_EQ(f->standby, n >= 3);
        ++n;
      }
      s->stop();
    });
    return n;
  };
  EXPECT_EQ(count({}), 3);
  EXPECT_EQ(count({.show = video::StandbyOptions::Show::Last, .fps = 500, .at_end = true}), 10);
  EXPECT_EQ(video::open_always("/nowhere.y4m").error(), std::errc::no_such_file_or_directory);
  EXPECT_TRUE(video::open_always("pattern:"));
}

TEST(VideoFilter, MotionForgetsWhatIsNotFromTheCamera) {
  video::Motion motion;
  Frame a = video::picture({64, 64, Pixels::Gray}, 200);
  Frame black = video::picture({64, 64, Pixels::Gray}, 16);
  black.standby = true;
  EXPECT_TRUE(motion(a));
  EXPECT_EQ(motion(black)->share, 0);
  EXPECT_EQ(motion(a)->share, 0) << "the same as before";
}

// ─── Streams ──────────────────────────────────────────────────────────────────

TEST(VideoBroadcast, SlowViewersMissAndTheOthersDoNot) {
  video::Broadcast live;
  auto slow = live.subscribe(2);
  auto fast = live.subscribe(2);
  EXPECT_EQ(live.viewers(), 2U);
  const auto packet = [](uint64_t n, bool key) {
    auto p = std::make_shared<video::Packet>();
    p->number = n;
    p->key = key;
    return p;
  };
  in_reactor([&]() -> Task<void> {
    for (uint64_t i = 0; i < 10; ++i) {
      live.publish(packet(i, i % 4 == 0));
      const auto p = co_await fast.next();
      EXPECT_EQ((*p)->number, i);
    }
    // 0 1 | 2 is too much: nothing makes sense until 4 | 4 5 | 6 | 8 9
    const auto a = co_await slow.next();
    const auto b = co_await slow.next();
    EXPECT_EQ((*a)->number, 8U);
    EXPECT_EQ((*b)->number, 9U);
    live.close();
    EXPECT_FALSE(co_await slow.next());
    auto late = live.subscribe();
    EXPECT_FALSE(co_await late.next());
  });
  EXPECT_EQ(slow.missed(), 8U);
  EXPECT_EQ(fast.missed(), 0U);
}

TEST(VideoStreamer, IsAsItsEncoder) {
  OffloadPool threads(1);
  video::Broadcast live;
  video::Streamer streamer(video::jpeg_encoder(70), live, threads);
  EXPECT_EQ(streamer.media_type(), "image/jpeg");
  EXPECT_EQ(streamer.controls().get("quality"), 70);
  auto a = live.subscribe();
  a = live.subscribe();
  EXPECT_EQ(live.viewers(), 1U) << "the first has gone";
  auto &same = a;
  a = std::move(same);
  EXPECT_EQ(live.viewers(), 1U);
}

TEST(VideoStreamer, WorksOnlyForViewersAndNeverHoldsUp) {
  struct Slow final : video::Encoder {
    std::atomic<bool> hold{true};
    std::atomic<int> encoded{0};
    std::atomic<int> keys{0};
    video::ControlSet none;
    [[nodiscard]] std::string_view media_type() const noexcept override { return "test/test"; }
    Result<void> encode(const Frame &f, video::Packet &out) override {
      while (hold) std::this_thread::sleep_for(100us);
      ++encoded;
      if (f.number == 99) return std::unexpected(std::make_error_code(std::errc::io_error));
      out.bytes = {1, 2, 3};
      return {};
    }
    void want_key() noexcept override { ++keys; }
    video::Controls &controls() override { return none; }
  };
  auto owned = std::make_unique<Slow>();
  Slow &encoder = *owned;
  OffloadPool threads(1);
  video::Broadcast live;
  video::Streamer streamer(std::move(owned), live, threads);
  const Format f{.width = 16, .height = 16, .pixels = Pixels::Gray};
  EXPECT_TRUE(streamer(video::picture(f)));
  EXPECT_EQ(threads.queued(), 0U);
  auto viewer = live.subscribe();
  for (uint64_t i = 1; i <= 5; ++i) (void)streamer(video::picture(f, 0, i));
  EXPECT_EQ(streamer.skipped(), 4U);
  encoder.hold = false;
  in_reactor([&]() -> Task<void> {
    const auto p = co_await viewer.next();
    EXPECT_EQ((*p)->number, 1U);
  });
  EXPECT_EQ(encoder.keys, 1);
  while (encoder.encoded < 2) { // the first one may not be quite over
    (void)streamer(video::picture(f, 0, 99));
    std::this_thread::sleep_for(1ms);
  }
  for (int i = 0; i < 1000 && !streamer.error(); ++i) std::this_thread::sleep_for(1ms);
  EXPECT_EQ(streamer.error(), std::errc::io_error);
  threads.shutdown();
  (void)streamer(video::picture(f, 0, 100));
  EXPECT_EQ(streamer.error(), std::errc::operation_canceled);
}

// ─── From another process ─────────────────────────────────────────────────────

namespace {
struct SharedName {
  std::string name = "t" + std::to_string(::getpid());
  std::string what = "shm:" + name;
};
} // namespace

TEST(VideoShared, WithoutCopying) {
  const SharedName n;
  const Format f{.width = 64, .height = 48, .pixels = Pixels::Nv12};
  auto out = video::SharedOutput::create(n.name, f, 3);
  ASSERT_TRUE(out) << out.error().message();
  EXPECT_FALSE(out->has_receiver());
  EXPECT_FALSE(out->send(video::picture(f)));
  EXPECT_EQ(video::SharedOutput::create(n.name, f).error(), std::errc::device_or_resource_busy);
  auto in = video::open(n.what, {.newest = false});
  ASSERT_TRUE(in) << in.error().message();
  EXPECT_EQ((*in)->format(), f);
  EXPECT_EQ(video::open(n.what).error(), std::errc::device_or_resource_busy);

  Frame written = out->room();
  ASSERT_TRUE(written);
  video::draw_pattern(written, 5);
  written.number = 5;
  written.taken = Clock::now();
  EXPECT_TRUE(out->send(written));                      // where it is
  EXPECT_TRUE(out->send(video::picture(f, 200, 6)));    // copied
  EXPECT_FALSE(out->send(video::picture({.width = 32, .height = 48, .pixels = Pixels::Nv12})));
  in_reactor([&]() -> Task<void> {
    auto next = (*in)->next();
    auto a = co_await next;
    EXPECT_TRUE(a);
    EXPECT_EQ(a->number, 5U);
    EXPECT_EQ(a->taken, written.taken);
    EXPECT_EQ(psnr(*a, written), 100);
    EXPECT_FALSE(a->unique()) << "the sender may be looking at it";
    auto then = (*in)->next();
    auto b = co_await then;
    EXPECT_EQ(b->plane(1).data[0], 200);
    // Two here, and the sender has none of its own any more.
    written.reset();
    Frame third = out->room();
    EXPECT_TRUE(third);
    EXPECT_FALSE(out->room());
    EXPECT_FALSE(out->send(video::picture(f)));
    EXPECT_EQ(out->dropped(), 1U);
    a.reset();
    EXPECT_TRUE(out->room());
    b.reset();
    third.reset();
    { const auto gone = std::move(*out); }
    auto last = (*in)->next();
    EXPECT_FALSE(co_await last);
    EXPECT_FALSE((*in)->error());
  });
}

TEST(VideoShared, NewestAndStop) {
  const SharedName n;
  const Format f{.width = 32, .height = 32, .pixels = Pixels::Gray};
  auto out = video::SharedOutput::create(n.name, f, 8);
  auto in = video::open(n.what, {.stall = 50ms});
  ASSERT_TRUE(in);
  for (uint64_t i = 0; i < 5; ++i) EXPECT_TRUE(out->send(video::picture(f, 0, i)));
  in_reactor([&]() -> Task<void> {
    auto next = (*in)->next();
    const auto a = co_await next;
    EXPECT_EQ(a->number, 4U);
    EXPECT_EQ((*in)->stats().dropped, 4U);
    auto then = (*in)->next();
    EXPECT_FALSE(co_await then);
    EXPECT_EQ((*in)->error(), std::errc::timed_out);
  });
  in->reset();
  EXPECT_FALSE(out->has_receiver());
  in = video::open(n.what);
  ASSERT_TRUE(in);
  std::thread stopper([&] {
    std::this_thread::sleep_for(20ms);
    (*in)->stop();
  });
  in_reactor([&]() -> Task<void> {
    auto next = (*in)->next();
    EXPECT_FALSE(co_await next);
    EXPECT_FALSE((*in)->error());
  });
  stopper.join();
}

TEST(VideoShared, NewerOnesWhileItWaits) {
  const SharedName n;
  const Format f{.width = 32, .height = 32, .pixels = Pixels::Gray};
  auto out = *video::SharedOutput::create(n.name, f, 8);
  EXPECT_EQ(out.format(), f);
  const auto in = *video::open(n.what);
  EXPECT_TRUE(in->controls().list().empty());
  in_reactor([&]() -> Task<void> {
    auto next = in->next();
    std::optional<Frame> got;
    auto waiting = [](Step<std::optional<Frame>> &s, std::optional<Frame> &to) -> Task<void> { to = co_await s; }(next, got);
    (void)waiting.start();
    co_await sleep(5ms);
    for (uint64_t i = 1; i <= 3; ++i) EXPECT_TRUE(out.send(video::picture(f, 0, i))); // before it can go on
    co_await waiting;
    EXPECT_TRUE(got);
    if (got) EXPECT_EQ(got->number, 3U);
    EXPECT_EQ(in->stats().dropped, 2U);
  });
  out = *video::SharedOutput::create(n.name + "b", f); // and the first one ends
  EXPECT_FALSE(video::open(n.what));
}

TEST(VideoShared, TheOldestGoesWhenThereIsNoRoom) {
  const SharedName n;
  const Format f{.width = 32, .height = 32, .pixels = Pixels::Gray};
  auto out = *video::SharedOutput::create(n.name, f, 4);
  const auto in = *video::open(n.what, {.newest = false});
  const auto send = [&](uint64_t from, uint64_t to) {
    for (uint64_t i = from; i <= to; ++i) EXPECT_TRUE(out.send(video::picture(f, static_cast<uint8_t>(i), i))) << i;
  };
  in_reactor([&]() -> Task<void> {
    const auto get = [&](uint64_t number) -> Task<Frame> {
      auto next = in->next();
      const auto got = co_await next;
      EXPECT_TRUE(got);
      if (!got) co_return Frame();
      EXPECT_EQ(got->number, number);
      EXPECT_EQ(got->plane().row(31)[31], number);
      co_return *got;
    };
    send(0, 9); // while the receiver does something else
    EXPECT_EQ(out.dropped(), 6U);
    auto a = co_await get(6);
    auto b = co_await get(7);
    send(10, 15); // it has two in use, and they stay as they are
    EXPECT_EQ(a.plane().data[0], 6);
    EXPECT_EQ(b.plane().data[0], 7);
    EXPECT_EQ(out.dropped(), 12U);
    auto c = co_await get(14);
    auto d = co_await get(15);
    EXPECT_FALSE(out.send(video::picture(f, 16, 16))) << "all four are in use";
    EXPECT_FALSE(out.room());
    a.reset();
    send(17, 18);
    (void)co_await get(18);
  });
}

TEST(VideoShared, NoPictureIsChangedWhileSomebodyLooks) { // although the sender takes back what nobody has taken
  const SharedName n;
  const Format f{.width = 64, .height = 64, .pixels = Pixels::Gray};
  auto out = *video::SharedOutput::create(n.name, f, 3);
  const auto in = *video::open(n.what, {.newest = false});
  constexpr uint64_t kAll = 20'000;
  std::thread sender([&] {
    for (uint64_t i = 1; i <= kAll; ++i) {
      if (Frame r = out.room()) {
        std::memset(r.edit().data, static_cast<int>(i % 251), r.edit().stride * r.edit().rows);
        r.number = i;
        (void)out.send(r);
      }
    }
    while (!out.send(video::picture(f, static_cast<uint8_t>((kAll + 1) % 251), kAll + 1))) std::this_thread::yield();
  });
  in_reactor([&]() -> Task<void> {
    uint64_t last = 0;
    while (last <= kAll) {
      auto next = in->next();
      const auto got = co_await next;
      EXPECT_TRUE(got);
      if (!got) break;
      EXPECT_GT(got->number, last);
      last = got->number;
      const auto p = got->plane();
      int wrong = 0;
      for (uint32_t y = 0; y < p.rows; ++y)
        for (uint32_t x = 0; x < p.row_bytes; ++x) wrong += p.row(y)[x] != last % 251 ? 1 : 0;
      EXPECT_EQ(wrong, 0) << last;
    }
  });
  sender.join();
}

/// The same picture may be sent several times; the notes about it are what runs out then.
TEST(VideoShared, NoRoomForNotes) {
  const SharedName n;
  const Format f{.width = 32, .height = 32, .pixels = Pixels::Gray};
  auto out = *video::SharedOutput::create(n.name, f, 2);
  const auto in = *video::open(n.what, {.newest = false});
  Frame one = out.room();
  one.number = 1;
  for (int i = 0; i < 4; ++i) EXPECT_TRUE(out.send(one));
  EXPECT_FALSE(out.send(one));
  EXPECT_FALSE(out.send(video::picture(f)));
  EXPECT_EQ(out.dropped(), 2U);
  EXPECT_TRUE(out.room()) << "the other one is free again";
  in_reactor([&]() -> Task<void> {
    auto next = in->next();
    const auto got = co_await next;
    EXPECT_TRUE(got) << "what could not be sent takes nothing away";
    if (got) EXPECT_EQ(got->number, 1U);
  });
}

TEST(VideoShared, SenderThatEndsAndComesBack) {
  const SharedName n;
  const Format f{.width = 32, .height = 32, .pixels = Pixels::Gray};
  std::optional<video::SharedOutput> out = *video::SharedOutput::create(n.name, f);
  const auto in = video::reconnecting([&] { return video::open(n.what); }, {.first_wait = 1ms, .longest_wait = 5ms, .at_end = true});
  ASSERT_TRUE(in);
  std::thread sender([&] {
    for (int round = 0; round < 3; ++round) {
      const auto end = Clock::now() + 10s;
      const uint64_t before = (*in)->stats().frames;
      while ((*in)->stats().frames < before + 3 && Clock::now() < end) {
        (void)out->send(video::picture(f, static_cast<uint8_t>(round)));
        std::this_thread::sleep_for(1ms);
      }
      out.reset();
      std::this_thread::sleep_for(5ms);
      if (round < 2) out = *video::SharedOutput::create(n.name, f);
    }
    (*in)->stop();
  });
  int last = -1;
  in_reactor([&]() -> Task<void> {
    while (true) {
      auto next = (*in)->next();
      const auto got = co_await next;
      if (!got) break;
      last = got->plane().data[0];
    }
  });
  sender.join();
  EXPECT_EQ(last, 2) << "also the third sender was seen";
}

TEST(VideoShared, ReceiverThatCrashesGivesEverythingBack) {
  const SharedName n;
  const Format f{.width = 32, .height = 32, .pixels = Pixels::Gray};
  auto out = video::SharedOutput::create(n.name, f, 4);
  ASSERT_TRUE(out);
  std::array<int, 2> pipe{};
  ASSERT_EQ(::pipe(pipe.data()), 0);
  const pid_t child = ::fork();
  if (child == 0) {
    const auto in = video::open(n.what, {.newest = false});
    const char c = in ? 'y' : 'n';
    (void)!::write(pipe[1], &c, 1);
    std::vector<Frame> held;
    in_reactor([&]() -> Task<void> {
      while (held.size() < 4) {
        auto next = (*in)->next();
        if (auto got = co_await next) held.push_back(std::move(*got));
      }
    });
    (void)!::write(pipe[1], &c, 1);
    ::pause(); // with all of them
    ::_exit(0);
  }
  char c = 0;
  ASSERT_EQ(::read(pipe[0], &c, 1), 1);
  ASSERT_EQ(c, 'y');
  for (uint64_t i = 0; i < 4; ++i) EXPECT_TRUE(out->send(video::picture(f, 0, i)));
  ASSERT_EQ(::read(pipe[0], &c, 1), 1);
  EXPECT_FALSE(out->send(video::picture(f))) << "it has all of them";
  ::kill(child, SIGKILL);
  ::waitpid(child, nullptr, 0);
  EXPECT_TRUE(out->room());
  const auto in = video::open(n.what);
  ASSERT_TRUE(in) << in.error().message();
  EXPECT_TRUE(out->send(video::picture(f, 9, 77)));
  in_reactor([&]() -> Task<void> {
    auto next = (*in)->next();
    const auto a = co_await next;
    EXPECT_EQ(a->number, 77U) << "nothing of the one before";
  });
  ::close(pipe[0]);
  ::close(pipe[1]);
}

TEST(VideoShared, BadNamesAndBadMemory) {
  const Format f{.width = 32, .height = 32, .pixels = Pixels::Gray};
  EXPECT_FALSE(video::SharedOutput::create("", f));
  EXPECT_FALSE(video::SharedOutput::create("x", {}));
  EXPECT_FALSE(video::SharedOutput::create("x", f, 1));
  EXPECT_FALSE(video::open("shm:nobody" + std::to_string(::getpid())));
  const SharedName n;
  { // somebody else's memory under that name
    auto s = shm::SHMSegment::create("qv." + n.name, 100'000);
    ASSERT_TRUE(s);
    std::memset(s->base(), 0xFF, 100'000);
    EXPECT_EQ(video::open(n.what).error(), std::errc::bad_message);
    const uint64_t magic = 0x3130'4F45'4449'5651;
    std::memcpy(s->base(), &magic, 8);
    EXPECT_EQ(video::open(n.what).error(), std::errc::bad_message);
    (void)shm::SHMSegment::unlink("qv." + n.name);
  }
}

#ifndef __linux__
TEST(VideoV4l2, NotHere) { EXPECT_EQ(video::open("/dev/video0").error(), std::errc::not_supported); }
#endif
