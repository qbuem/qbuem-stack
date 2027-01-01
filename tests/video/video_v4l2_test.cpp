// The V4L2 source with a driver that is only made up, and misbehaves on purpose.

#include "test.hpp"

#include "../../src/video/internal.hpp"

#include <qbuem/core/dispatcher.hpp>
#include <qbuem/channel/async_channel.hpp>
#include <qbuem/video/testing.hpp>
#include <qbuem/video/v4l2.hpp>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <deque>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <linux/videodev2.h>
#include <map>
#include <mutex>
#include <sys/mman.h>
#include <thread>
#include <unistd.h>

using namespace qbuem;
using namespace std::chrono_literals;
using video::Format;
using video::Options;
using video::Pixels;

namespace {

class FakeDriver final : public video::Kernel {
public:
  // What it is.
  uint32_t caps = V4L2_CAP_VIDEO_CAPTURE | V4L2_CAP_STREAMING;
  std::vector<uint32_t> formats{V4L2_PIX_FMT_MJPEG, V4L2_PIX_FMT_YUYV, V4L2_PIX_FMT_NV12};
  uint32_t padding = 0; ///< Bytes after each row.
  uint32_t too_small = 0;
  uint32_t most_buffers = 32;
  std::map<unsigned long, int> refuse; ///< Request and errno.
  // What has happened.
  std::atomic<int> open_fds{0};
  std::atomic<int> maps{0};
  std::atomic<bool> on{false};
  v4l2_pix_format now{};
  std::map<uint32_t, int32_t> values{{V4L2_CID_BRIGHTNESS, 128}, {V4L2_CID_EXPOSURE_AUTO, 3}, {V4L2_CID_GAIN, 1}};
  uint32_t rate = 0;
  uint32_t fastest = 120;
  bool has_rate = true; ///< Says so.
  /// What it tells about sizes and times. Without them it does not know these questions.
  std::map<uint32_t, std::vector<v4l2_frmsizeenum>> sizes;
  std::map<std::pair<uint32_t, uint32_t>, std::vector<v4l2_frmivalenum>> times; ///< By format and width.
  std::atomic<int> signal_lost{0}; ///< So many pictures get lost on the way.

  FakeDriver() {
    now.width = 640;
    now.height = 480;
    now.pixelformat = V4L2_PIX_FMT_YUYV;
  }
  ~FakeDriver() override {
    if (write_end_ >= 0) ::close(write_end_);
  }

  int open(const char *path, int flags) override {
    if (std::string_view(path) != "/dev/video7") {
      errno = ENOENT;
      return -1;
    }
    EXPECT_NE(flags & O_NONBLOCK, 0);
    std::array<int, 2> p{};
    EXPECT_EQ(::pipe2(p.data(), O_NONBLOCK | O_CLOEXEC), 0);
    write_end_ = p[1];
    ++open_fds;
    return p[0];
  }
  int close(int fd) override {
    --open_fds;
    on = false;
    return ::close(fd);
  }
  void *mmap(std::size_t length, int /*fd*/, off_t offset) override {
    const auto i = static_cast<std::size_t>(offset) / 4096;
    EXPECT_EQ(length, memory_.at(i).size());
    ++maps;
    return memory_[i].data();
  }
  int munmap(void * /*memory*/, std::size_t /*length*/) override {
    --maps;
    return 0;
  }

  /// A picture has been taken. False if the driver has no memory for it.
  bool produce(uint8_t value, uint32_t flags = 0, uint32_t used = 0, uint32_t skip = 0) {
    const std::scoped_lock lock(mutex_);
    sequence_ += skip;
    const uint32_t n = sequence_++;
    if (queued_.empty() || !on) return false;
    v4l2_buffer b{};
    b.index = queued_.front();
    queued_.pop_front();
    std::memset(memory_[b.index].data(), value, memory_[b.index].size());
    b.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    b.bytesused = used != 0 ? used : static_cast<uint32_t>(memory_[b.index].size());
    b.flags = flags | V4L2_BUF_FLAG_TIMESTAMP_MONOTONIC;
    b.sequence = n;
    b.timestamp.tv_sec = 5;
    b.timestamp.tv_usec = n;
    done_.push_back(b);
    (void)!::write(write_end_, "x", 1);
    return true;
  }
  void unplug() {
    {
      const std::scoped_lock lock(mutex_);
      gone_ = true;
    }
    (void)!::write(write_end_, "x", 1);
  }
  std::size_t queued() {
    const std::scoped_lock lock(mutex_);
    return queued_.size();
  }

  int ioctl(int fd, unsigned long request, void *argument) override {
    const std::scoped_lock lock(mutex_);
    if (const auto it = refuse.find(request); it != refuse.end()) return fail(it->second);
    if (gone_) return fail(ENODEV);
    if (++calls_ % 7 == 0) return fail(EINTR); // now and then, as with signals
    switch (request) {
    case VIDIOC_QUERYCAP: {
      auto &c = *static_cast<v4l2_capability *>(argument);
      std::memcpy(c.card, "Fake Cam: HD", 13);
      c.capabilities = V4L2_CAP_DEVICE_CAPS | V4L2_CAP_VIDEO_CAPTURE | V4L2_CAP_STREAMING;
      c.device_caps = caps;
      return 0;
    }
    case VIDIOC_ENUM_FMT: {
      auto &f = *static_cast<v4l2_fmtdesc *>(argument);
      if (f.index >= formats.size()) return fail(EINVAL);
      f.pixelformat = formats[f.index];
      return 0;
    }
    case VIDIOC_G_FMT: static_cast<v4l2_format *>(argument)->fmt.pix = now; return 0;
    case VIDIOC_S_FMT: {
      auto &p = static_cast<v4l2_format *>(argument)->fmt.pix;
      if (std::ranges::find(formats, p.pixelformat) == formats.end()) p.pixelformat = formats[0];
      p.width = p.width > 1000 ? 1280 : p.width > 500 ? 640 : 320; // what it can do
      p.height = p.width == 1280 ? 720 : p.width == 640 ? 480 : 240;
      const uint32_t row = p.pixelformat == V4L2_PIX_FMT_YUYV ? 2 * p.width : p.width;
      p.bytesperline = p.pixelformat == V4L2_PIX_FMT_MJPEG ? 0 : row + padding;
      p.sizeimage = p.pixelformat == V4L2_PIX_FMT_NV12 ? p.bytesperline * p.height * 3 / 2 : p.pixelformat == V4L2_PIX_FMT_MJPEG ? 100'000 : p.bytesperline * p.height;
      now = p;
      return 0;
    }
    case VIDIOC_S_PARM: {
      auto &c = static_cast<v4l2_streamparm *>(argument)->parm.capture;
      rate = c.timeperframe.denominator / c.timeperframe.numerator;
      if (rate > fastest) c.timeperframe = {.numerator = 1, .denominator = fastest};
      c.capability = has_rate ? V4L2_CAP_TIMEPERFRAME : 0;
      return 0;
    }
    case VIDIOC_G_PARM: {
      auto &c = static_cast<v4l2_streamparm *>(argument)->parm.capture;
      c.timeperframe = {.numerator = 1001, .denominator = 30'000};
      c.capability = has_rate ? V4L2_CAP_TIMEPERFRAME : 0;
      return 0;
    }
    case VIDIOC_TRY_FMT: {
      auto &p = static_cast<v4l2_format *>(argument)->fmt.pix;
      if (p.pixelformat == V4L2_PIX_FMT_MJPEG) p.pixelformat = formats.back(); // does not keep what it has said
      return 0;
    }
    case VIDIOC_ENUM_FRAMESIZES: {
      auto &s = *static_cast<v4l2_frmsizeenum *>(argument);
      if (sizes.empty()) return fail(ENOTTY);
      const auto &all = sizes[s.pixel_format];
      const uint32_t i = s.index;
      if (i >= all.size()) return fail(EINVAL);
      s = all[i];
      return 0;
    }
    case VIDIOC_ENUM_FRAMEINTERVALS: {
      auto &t = *static_cast<v4l2_frmivalenum *>(argument);
      if (times.empty()) return fail(ENOTTY);
      const auto &all = times[{t.pixel_format, t.width}];
      const uint32_t i = t.index;
      if (i >= all.size()) return fail(EINVAL);
      t = all[i];
      return 0;
    }
    case VIDIOC_REQBUFS: {
      auto &r = *static_cast<v4l2_requestbuffers *>(argument);
      r.count = std::min(r.count, most_buffers);
      memory_.assign(r.count, std::vector<uint8_t>(now.sizeimage - too_small));
      return 0;
    }
    case VIDIOC_QUERYBUF: {
      auto &b = *static_cast<v4l2_buffer *>(argument);
      b.length = static_cast<uint32_t>(memory_.at(b.index).size());
      b.m.offset = b.index * 4096;
      return 0;
    }
    case VIDIOC_QBUF: {
      const uint32_t i = static_cast<v4l2_buffer *>(argument)->index;
      EXPECT_EQ(std::ranges::count(queued_, i), 0) << "given twice";
      queued_.push_back(i);
      return 0;
    }
    case VIDIOC_DQBUF: {
      if (signal_lost > 0) return --signal_lost, fail(EIO);
      if (done_.empty()) return fail(EAGAIN);
      char c = 0;
      (void)!::read(fd, &c, 1);
      *static_cast<v4l2_buffer *>(argument) = done_.front();
      done_.pop_front();
      return 0;
    }
    case VIDIOC_STREAMON: on = true; return 0;
    case VIDIOC_STREAMOFF: on = false; return 0;
    case VIDIOC_QUERYCTRL: {
      auto &q = *static_cast<v4l2_queryctrl *>(argument);
      struct Entry { uint32_t id; uint32_t type; const char *name; int min, max, preset; uint32_t flags; };
      constexpr uint32_t kTitle = V4L2_CID_USER_CLASS;
      const std::array<Entry, 7> all{{{kTitle, V4L2_CTRL_TYPE_CTRL_CLASS, "User Controls", 0, 0, 0, 0},
                                      {V4L2_CID_BRIGHTNESS, V4L2_CTRL_TYPE_INTEGER, "Brightness", 0, 255, 128, 0},
                                      {V4L2_CID_GAMMA, V4L2_CTRL_TYPE_INTEGER, "Gamma", 0, 255, 128, V4L2_CTRL_FLAG_DISABLED},
                                      {V4L2_CID_GAIN, V4L2_CTRL_TYPE_INTEGER, "Gain", 0, 10, 1, V4L2_CTRL_FLAG_READ_ONLY},
                                      {V4L2_CID_AUTO_WHITE_BALANCE, V4L2_CTRL_TYPE_BOOLEAN, "White Balance, Automatic", 0, 1, 1, 0},
                                      {V4L2_CID_DO_WHITE_BALANCE, V4L2_CTRL_TYPE_BUTTON, "Do White Balance", 0, 0, 0, 0},
                                      {V4L2_CID_EXPOSURE_AUTO, V4L2_CTRL_TYPE_MENU, "Auto Exposure", 0, 3, 3, 0}}};
      std::vector<Entry> sorted(all.begin(), all.end());
      std::ranges::sort(sorted, {}, &Entry::id);
      const uint32_t after = q.id & ~V4L2_CTRL_FLAG_NEXT_CTRL;
      const auto it = std::ranges::find_if(sorted, [&](const Entry &e) { return e.id > after; });
      if (it == sorted.end()) return fail(EINVAL);
      q = {};
      q.id = it->id;
      q.type = it->type;
      std::memcpy(q.name, it->name, std::strlen(it->name));
      q.minimum = it->min;
      q.maximum = it->max;
      q.default_value = it->preset;
      q.flags = it->flags;
      return 0;
    }
    case VIDIOC_QUERYMENU: {
      auto &m = *static_cast<v4l2_querymenu *>(argument);
      if (m.index != 1 && m.index != 3) return fail(EINVAL); // as with most webcams
      std::memcpy(m.name, m.index == 1 ? "Manual Mode" : "Aperture Priority Mode", m.index == 1 ? 12 : 23);
      return 0;
    }
    case VIDIOC_G_CTRL: {
      auto &c = *static_cast<v4l2_control *>(argument);
      c.value = values[c.id];
      return 0;
    }
    case VIDIOC_S_CTRL: {
      const auto &c = *static_cast<v4l2_control *>(argument);
      values[c.id] = c.value;
      return 0;
    }
    default: return fail(ENOTTY);
    }
  }

private:
  static int fail(int e) {
    errno = e;
    return -1;
  }

  std::mutex mutex_;
  int write_end_ = -1;
  int calls_ = 0;
  bool gone_ = false;
  uint32_t sequence_ = 0;
  std::vector<std::vector<uint8_t>> memory_;
  std::deque<uint32_t> queued_;
  std::deque<v4l2_buffer> done_;
};

template <typename F>
void in_reactor(F test) {
  Dispatcher d(1);
  bool finished = false;
  d.spawn([](F &f, Dispatcher &disp, bool &fin) -> Task<void> {
    co_await f();
    fin = true;
    disp.stop();
  }(test, d, finished));
  d.run();
  EXPECT_TRUE(finished);
}

struct Rig {
  std::shared_ptr<FakeDriver> driver = std::make_shared<FakeDriver>();
  video::SourcePtr source;
  std::error_code open(const Options &o = {}) {
    auto s = video::open_v4l2("/dev/video7", o, driver);
    if (!s) return s.error();
    source = *s;
    return {};
  }
};

} // namespace

TEST(VideoV4l2, ChoosesAFormat) {
  Rig r;
  ASSERT_FALSE(r.open({.width = 1200, .height = 700, .fps = 60}));
  EXPECT_EQ(r.source->format(), (Format{1280, 720, Pixels::Nv12})) << "the one with the least work";
  EXPECT_EQ(r.source->name(), "fake_cam_hd");
  EXPECT_EQ(r.driver->rate, 60U);
  EXPECT_FALSE(r.driver->on) << "off until somebody wants a picture";
  Rig j;
  ASSERT_FALSE(j.open({.pixels = Pixels::Jpeg}));
  EXPECT_EQ(j.source->format(), (Format{640, 480, Pixels::Jpeg}));
  Rig other;
  ASSERT_FALSE(other.open({.pixels = Pixels::Gray})) << "a wish";
  EXPECT_EQ(other.source->format().pixels, Pixels::Nv12);
}

TEST(VideoV4l2, SaysHowFastItReallyIs) {
  const auto with = [](double wish, auto change) {
    Rig r;
    change(*r.driver);
    EXPECT_FALSE(r.open({.fps = wish}));
    return r.source->fps();
  };
  const auto nothing = [](FakeDriver &) {};
  EXPECT_NEAR(with(25, nothing), 25, 1e-9);
  EXPECT_NEAR(with(500, nothing), 120, 1e-9) << "the driver has made something else of it";
  EXPECT_NEAR(with(0, nothing), 29.97, 0.001) << "what it has";
  EXPECT_NEAR(with(25, [](FakeDriver &d) { d.refuse[VIDIOC_S_PARM] = EINVAL; }), 29.97, 0.001);
  EXPECT_EQ(with(25, [](FakeDriver &d) { d.refuse = {{VIDIOC_S_PARM, ENOTTY}, {VIDIOC_G_PARM, ENOTTY}}; }), 0);
  EXPECT_EQ(with(25, [](FakeDriver &d) { d.has_rate = false; }), 0) << "then the numbers mean nothing";
  EXPECT_EQ(with(500, [](FakeDriver &d) { d.fastest = 0; }), 0);
}

namespace {

v4l2_frmsizeenum size(uint32_t w, uint32_t h) {
  v4l2_frmsizeenum s{};
  s.type = V4L2_FRMSIZE_TYPE_DISCRETE;
  s.discrete = {.width = w, .height = h};
  return s;
}
v4l2_frmsizeenum sizes(v4l2_frmsize_stepwise between) {
  v4l2_frmsizeenum s{};
  s.type = V4L2_FRMSIZE_TYPE_STEPWISE;
  s.stepwise = between;
  return s;
}
v4l2_frmivalenum time(uint32_t n, uint32_t d) {
  v4l2_frmivalenum t{};
  t.type = V4L2_FRMIVAL_TYPE_DISCRETE;
  t.discrete = {.numerator = n, .denominator = d};
  return t;
}
v4l2_frmivalenum times(v4l2_fract shortest, v4l2_fract longest) {
  v4l2_frmivalenum t{};
  t.type = V4L2_FRMIVAL_TYPE_CONTINUOUS;
  t.stepwise = {.min = shortest, .max = longest, .step = {.numerator = 1, .denominator = 1}};
  return t;
}

} // namespace

TEST(VideoV4l2, SaysWhatItCanDo) {
  FakeDriver d;
  constexpr uint32_t kYuyv = V4L2_PIX_FMT_YUYV;
  constexpr uint32_t kJpeg = V4L2_PIX_FMT_MJPEG;
  d.formats = {kJpeg, kYuyv, v4l2_fourcc('H', '2', '6', '4'), V4L2_PIX_FMT_JPEG};
  d.sizes = {{kYuyv, {size(640, 480), size(1280, 720), size(0, 0), size(641, 480)}},
             {kJpeg, {size(1280, 720), size(1920, 1080), size(20'000, 10)}},
             {V4L2_PIX_FMT_JPEG, {size(1920, 1080)}}};
  d.times = {{{kYuyv, 640}, {time(1, 15), time(1, 30), time(1001, 30'000), time(1, 30), time(0, 30), time(1, 0)}},
             {{kYuyv, 1280}, {time(1, 10)}},
             {{kJpeg, 1920}, {time(1, 30)}},
             {{V4L2_PIX_FMT_JPEG, 1920}, {time(1, 60)}},
             {{kJpeg, 1280}, {times({.numerator = 1, .denominator = 60}, {.numerator = 1, .denominator = 5})}}};
  const auto all = *video::detail::v4l2_modes(d, "/dev/video7");
  ASSERT_EQ(all.size(), 4U) << "what is empty, too large, odd or compressed in another way is left out";
  EXPECT_EQ(all[0].format, (Format{1920, 1080, Pixels::Jpeg}));
  EXPECT_EQ(all[0].rates, (std::vector<double>{60, 30})) << "two names for one thing";
  EXPECT_EQ(all[1].format, (Format{1280, 720, Pixels::Yuyv})) << "less work than the other of this size";
  EXPECT_EQ(all[1].rates, (std::vector<double>{10}));
  EXPECT_EQ(all[2].format, (Format{1280, 720, Pixels::Jpeg}));
  EXPECT_TRUE(all[2].rates.empty());
  EXPECT_NEAR(all[2].min_fps, 5, 1e-9);
  EXPECT_NEAR(all[2].max_fps, 60, 1e-9);
  EXPECT_EQ(all[3].format, (Format{640, 480, Pixels::Yuyv}));
  ASSERT_EQ(all[3].rates.size(), 3U);
  EXPECT_NEAR(all[3].rates[1], 29.97, 0.001);
  EXPECT_EQ(all[3].min_fps, 15);
  EXPECT_EQ(d.open_fds, 0);
  EXPECT_FALSE(d.on);
  EXPECT_EQ(d.now.width, 640U) << "nothing has been changed";
  // And it can be opened like that.
  for (const auto &m : all) {
    if (m.format.width > 1280) continue; // this driver only says that it can
    Rig r;
    r.driver->formats = d.formats;
    ASSERT_FALSE(r.open(m.options(m.min_fps)));
    EXPECT_EQ(r.source->format(), m.format);
    EXPECT_NEAR(r.source->fps(), m.min_fps, 0.001);
  }
}

TEST(VideoV4l2, SaysWhatItCanDoBetweenTwoSizes) {
  const auto with = [](v4l2_frmsize_stepwise s) {
    FakeDriver d;
    d.formats = {V4L2_PIX_FMT_NV12};
    d.sizes = {{V4L2_PIX_FMT_NV12, {sizes(s)}}};
    std::vector<std::pair<uint32_t, uint32_t>> found;
    const auto all = *video::detail::v4l2_modes(d, "/dev/video7");
    for (const auto &m : all) {
      EXPECT_EQ(m.max_fps, 0) << "nobody knows";
      found.emplace_back(m.format.width, m.format.height);
    }
    return found;
  };
  using Sizes = std::vector<std::pair<uint32_t, uint32_t>>;
  EXPECT_EQ(with({.min_width = 320, .max_width = 1296, .step_width = 16, .min_height = 240, .max_height = 972, .step_height = 4}),
            (Sizes{{1296, 972}, {1280, 960}, {1280, 720}, {1024, 768}, {800, 600}, {640, 480}, {640, 360}, {320, 240}}));
  EXPECT_EQ(with({.min_width = 100, .max_width = 700, .step_width = 0, .min_height = 100, .max_height = 500, .step_height = 0}),
            (Sizes{{700, 500}, {640, 480}, {640, 360}, {320, 240}, {100, 100}})) << "a step of 0 is one of 1";
  EXPECT_EQ(with({.min_width = 64, .max_width = 64, .step_width = 1, .min_height = 64, .max_height = 64, .step_height = 1}), (Sizes{{64, 64}}));
}

TEST(VideoV4l2, SaysWhatItCanDoAlthoughTheDriverTellsLittle) {
  FakeDriver d; // knows neither sizes nor times
  const auto all = *video::detail::v4l2_modes(d, "/dev/video7");
  ASSERT_EQ(all.size(), 2U) << "and MJPEG it does not keep";
  EXPECT_EQ(all[0].format, (Format{640, 480, Pixels::Nv12}));
  EXPECT_EQ(all[1].format, (Format{640, 480, Pixels::Yuyv}));
  EXPECT_EQ(all[0].max_fps, 0);
  d.refuse[VIDIOC_G_FMT] = EINVAL;
  EXPECT_TRUE(video::detail::v4l2_modes(d, "/dev/video7")->empty());
  d.caps = V4L2_CAP_META_CAPTURE | V4L2_CAP_STREAMING;
  EXPECT_EQ(video::detail::v4l2_modes(d, "/dev/video7").error(), std::errc::not_supported);
  d.refuse[VIDIOC_QUERYCAP] = ENOTTY;
  EXPECT_EQ(video::detail::v4l2_modes(d, "/dev/video7").error(), std::errc::no_such_device);
  EXPECT_EQ(video::detail::v4l2_modes(d, "/dev/video8").error(), std::errc::no_such_file_or_directory);
  EXPECT_EQ(d.open_fds, 0);
  EXPECT_EQ(video::modes("/dev/video no such").error(), std::errc::no_such_file_or_directory);
  EXPECT_EQ(video::modes("camera:no such name").error(), std::errc::no_such_device);
  EXPECT_EQ(video::modes("pattern:").error(), std::errc::not_supported);
}

TEST(VideoV4l2, RefusesWhatIsNoCamera) {
  const auto with = [](auto change) {
    Rig r;
    change(*r.driver);
    const auto e = r.open();
    EXPECT_EQ(r.driver->open_fds, 0);
    EXPECT_EQ(r.driver->maps, 0);
    return e;
  };
  EXPECT_EQ(with([](FakeDriver &d) { d.caps = V4L2_CAP_META_CAPTURE | V4L2_CAP_STREAMING; }), std::errc::not_supported);
  EXPECT_EQ(with([](FakeDriver &d) { d.refuse[VIDIOC_QUERYCAP] = ENOTTY; }), std::errc::no_such_device);
  EXPECT_EQ(with([](FakeDriver &d) { d.formats = {v4l2_fourcc('H', '2', '6', '4')}; }), std::errc::not_supported);
  EXPECT_EQ(with([](FakeDriver &d) { d.refuse[VIDIOC_S_FMT] = EBUSY; }), std::errc::device_or_resource_busy);
  EXPECT_EQ(with([](FakeDriver &d) { d.refuse[VIDIOC_REQBUFS] = EINVAL; }), std::errc::invalid_argument);
  EXPECT_EQ(with([](FakeDriver &d) { d.most_buffers = 1; }), std::errc::not_enough_memory);
  EXPECT_EQ(with([](FakeDriver &d) { d.too_small = 1; }), std::errc::not_supported);
  EXPECT_EQ(video::open_v4l2("/dev/video8", {}, std::make_shared<FakeDriver>()).error(), std::errc::no_such_file_or_directory);
}

TEST(VideoV4l2, PicturesStayWhereTheDriverWroteThem) {
  Rig r;
  r.driver->padding = 64;
  ASSERT_FALSE(r.open({.buffers = 4, .newest = false}));
  ASSERT_TRUE(r.source->start());
  EXPECT_EQ(r.driver->queued(), 4U);
  for (int i = 0; i < 3; ++i) EXPECT_TRUE(r.driver->produce(static_cast<uint8_t>(10 + i)));
  in_reactor([&]() -> Task<void> {
    std::vector<video::Frame> all;
    for (uint64_t i = 0; i < 3; ++i) {
      auto next = r.source->next();
      auto f = co_await next;
      EXPECT_EQ(f->number, i);
      EXPECT_EQ(f->plane().stride, 704U);
      EXPECT_EQ(f->plane(1).data, f->plane().data + 704 * 480);
      EXPECT_EQ(f->plane(1).row(239)[639], 10 + i);
      EXPECT_EQ(f->taken.time_since_epoch(), 5s + std::chrono::microseconds(i));
      all.push_back(std::move(*f));
    }
    EXPECT_EQ(r.driver->queued(), 1U);
    all.erase(all.begin());
    EXPECT_EQ(r.driver->queued(), 2U);
  });
  EXPECT_EQ(r.driver->queued(), 4U);
}

TEST(VideoV4l2, WaitsAndGivesTheNewest) {
  Rig r;
  ASSERT_FALSE(r.open());
  std::thread camera([&] {
    while (!r.driver->on) std::this_thread::sleep_for(1ms);
    std::this_thread::sleep_for(10ms);
    r.driver->produce(1);
  });
  in_reactor([&]() -> Task<void> {
    auto first = r.source->next(); // switches it on
    auto a = co_await first;
    EXPECT_EQ(a->plane().data[0], 1);
    for (uint8_t i = 2; i <= 5; ++i) r.driver->produce(i);
    auto second = r.source->next();
    auto b = co_await second;
    EXPECT_EQ(b->plane().data[0], 5);
    EXPECT_EQ(b->number, 4U);
    EXPECT_EQ(r.source->stats().dropped, 3U);
    r.driver->produce(6, 0, 0, 10); // lost in the driver
    auto third = r.source->next();
    EXPECT_EQ((co_await third)->number, 15U);
    EXPECT_EQ(r.source->stats().dropped, 13U);
  });
  camera.join();
}

TEST(VideoV4l2, DamagedPicturesAreLeftOut) {
  Rig r;
  ASSERT_FALSE(r.open({.buffers = 6, .newest = false}));
  ASSERT_TRUE(r.source->start());
  r.driver->produce(1, V4L2_BUF_FLAG_ERROR);
  r.driver->produce(2, 0, 1000); // cut off
  r.driver->produce(3);
  in_reactor([&]() -> Task<void> {
    auto next = r.source->next();
    EXPECT_EQ((co_await next)->plane().data[0], 3);
    EXPECT_EQ(r.source->stats().dropped, 2U);
  });
}

TEST(VideoV4l2, TheDriverAlwaysKeepsOne) {
  Rig r;
  ASSERT_FALSE(r.open({.buffers = 3, .newest = false, .stall = 5s}));
  ASSERT_TRUE(r.source->start());
  in_reactor([&]() -> Task<void> {
    std::vector<video::Frame> all;
    for (int i = 0; i < 2; ++i) {
      r.driver->produce(1);
      auto next = r.source->next();
      all.push_back(*co_await next);
    }
    std::thread later([&] {
      std::this_thread::sleep_for(20ms);
      all.clear();
      r.driver->produce(9);
    });
    r.driver->produce(2); // dropped, since the program has all the others
    auto next = r.source->next();
    const auto f = co_await next;
    later.join();
    EXPECT_TRUE(f) << r.source->error().message();
    if (f) EXPECT_EQ(f->plane().data[0], 9);
    EXPECT_EQ(r.source->stats().dropped, 1U);
  });
}

TEST(VideoV4l2, UnpluggedStalledAndStopped) {
  in_reactor([&]() -> Task<void> {
    Rig r;
    EXPECT_FALSE(r.open());
    EXPECT_TRUE(r.source->start());
    r.driver->produce(1);
    auto first = r.source->next();
    const auto kept = co_await first;
    r.driver->unplug();
    auto second = r.source->next();
    EXPECT_FALSE(co_await second);
    EXPECT_EQ(r.source->error(), std::errc::no_such_device);
    r.source.reset();
    EXPECT_EQ(kept->plane().data[100], 1) << "still there";
    EXPECT_GT(r.driver->maps, 0);

    Rig quiet;
    EXPECT_FALSE(quiet.open({.stall = 30ms}));
    auto none = quiet.source->next();
    EXPECT_FALSE(co_await none);
    EXPECT_EQ(quiet.source->error(), std::errc::timed_out);

    Rig stopped;
    EXPECT_FALSE(stopped.open());
    std::thread t([&] {
      std::this_thread::sleep_for(20ms);
      stopped.source->stop();
    });
    auto last = stopped.source->next();
    EXPECT_FALSE(co_await last);
    EXPECT_FALSE(stopped.source->error());
    t.join();
    EXPECT_FALSE(stopped.source->start());

    Rig refused;
    refused.driver->refuse[VIDIOC_STREAMON] = ENOSPC; // too much for the USB
    EXPECT_FALSE(refused.open());
    auto no = refused.source->next();
    EXPECT_FALSE(co_await no);
    EXPECT_EQ(refused.source->error(), std::errc::no_space_on_device);
  });
}

TEST(VideoV4l2, EverythingIsGivenBack) {
  Rig r;
  ASSERT_FALSE(r.open());
  ASSERT_TRUE(r.source->start());
  r.driver->produce(1);
  std::optional<video::Frame> f;
  in_reactor([&]() -> Task<void> {
    auto next = r.source->next();
    f = co_await next;
  });
  r.source.reset();
  EXPECT_FALSE(r.driver->on);
  EXPECT_EQ(r.driver->open_fds, 1);
  std::thread([&] { f.reset(); }).join();
  EXPECT_EQ(r.driver->open_fds, 0);
  EXPECT_EQ(r.driver->maps, 0);
}

TEST(VideoV4l2, Controls) {
  Rig r;
  ASSERT_FALSE(r.open());
  auto &c = r.source->controls();
  std::vector<std::string> names;
  for (const auto &one : c.list()) names.push_back(one.name);
  std::ranges::sort(names);
  EXPECT_EQ(names, (std::vector<std::string>{"auto_exposure", "brightness", "do_white_balance", "gain", "white_balance_automatic"}));
  EXPECT_EQ(c.get("brightness"), 128);
  EXPECT_TRUE(c.set("brightness", 7));
  EXPECT_EQ(r.driver->values[V4L2_CID_BRIGHTNESS], 7);
  EXPECT_EQ(c.set("brightness", 256).error(), std::errc::result_out_of_range);
  EXPECT_EQ(c.set("gain", 2).error(), std::errc::operation_not_permitted);
  video::Panel panel;
  panel.add("camera", c);
  EXPECT_TRUE(panel.set("camera.auto_exposure", "manual_mode"));
  EXPECT_EQ(r.driver->values[V4L2_CID_EXPOSURE_AUTO], 1);
  EXPECT_FALSE(panel.set("camera.auto_exposure", "2")) << "there is no such entry in the menu";
  r.driver->refuse[VIDIOC_S_CTRL] = EIO;
  EXPECT_EQ(c.set("brightness", 1).error(), std::errc::io_error);
}

TEST(VideoV4l2, ManyPicturesWithReadersInOtherThreads) {
  Rig r;
  ASSERT_FALSE(r.open({.width = 320, .buffers = 5}));
  std::atomic<bool> over{false};
  std::thread camera([&] {
    for (int i = 0; !over; ++i) {
      r.driver->produce(static_cast<uint8_t>(i));
      std::this_thread::sleep_for(50us);
    }
  });
  AsyncChannel<video::Frame> work(4);
  std::atomic<int> torn{0};
  std::atomic<bool> last{false};
  std::vector<std::thread> threads;
  for (int t = 0; t < 2; ++t)
    threads.emplace_back([&] {
      for (;;) {
        if (const auto f = work.try_recv()) {
          const auto p = f->plane(1);
          if (f->plane().data[0] != p.row(p.rows - 1)[p.row_bytes - 1]) ++torn;
        } else if (last) {
          return;
        } else {
          std::this_thread::yield();
        }
      }
    });
  in_reactor([&]() -> Task<void> {
    uint64_t before = 0;
    for (int i = 0; i < 2000; ++i) {
      auto next = r.source->next();
      auto f = co_await next;
      EXPECT_TRUE(f);
      if (!f) break;
      EXPECT_TRUE(i == 0 || f->number > before);
      before = f->number;
      (void)work.try_send(std::move(*f));
    }
  });
  over = true;
  camera.join();
  last = true;
  for (auto &t : threads) t.join();
  EXPECT_EQ(torn, 0);
}

TEST(VideoV4l2, ListsCameras) {
  const auto dir = std::filesystem::temp_directory_path() / ("qbuem_v4l2_" + std::to_string(::getpid()));
  std::filesystem::create_directories(dir);
  for (const char *name : {"video0", "video10", "video2", "videos", "video", "null"}) std::ofstream(dir / name) << "x";
  class Lister final : public video::Kernel {
  public:
    std::string last;
    int open(const char *path, int) override {
      last = path;
      return last.ends_with("video2") ? -1 : 100 + static_cast<int>(last.size());
    }
    int close(int) override { return 0; }
    int ioctl(int, unsigned long request, void *argument) override {
      if (request != VIDIOC_QUERYCAP) {
        errno = ENOTTY;
        return -1;
      }
      auto &c = *static_cast<v4l2_capability *>(argument);
      std::memcpy(c.card, "Cam", 4);
      c.capabilities = V4L2_CAP_VIDEO_CAPTURE | V4L2_CAP_STREAMING;
      return 0;
    }
  };
  const auto kernel = std::make_shared<Lister>();
  const auto all = video::detail::list_v4l2(*kernel, dir.string());
  ASSERT_EQ(all.size(), 2U);
  EXPECT_TRUE(all[0].what.ends_with("video0"));
  EXPECT_TRUE(all[1].what.ends_with("video10"));
  EXPECT_EQ(all[1].name, "cam");
  // Which one it tries to open. Lister cannot do more than that.
  const auto tried = [&](std::string_view which) {
    kernel->last.clear();
    const auto e = video::detail::open_v4l2_camera(which, {}, kernel, dir.string()).error();
    return e == std::errc::no_such_device ? "none" : std::filesystem::path(kernel->last).filename().string();
  };
  EXPECT_EQ(tried(""), "video0");
  EXPECT_EQ(tried("0"), "video0");
  EXPECT_EQ(tried("1"), "video10");
  EXPECT_EQ(tried("2"), "none");
  EXPECT_EQ(tried("cam"), "video0");
  EXPECT_EQ(tried("dog"), "none");
  kernel->last.clear();
  EXPECT_TRUE(video::detail::v4l2_camera_modes("1", *kernel, dir.string())->empty()) << "it tells nothing";
  EXPECT_TRUE(kernel->last.ends_with("video10"));
  std::filesystem::remove_all(dir);
  EXPECT_FALSE(video::open("camera:no such name"));
}

TEST(VideoV4l2, TheCallsAreThoseOfTheSystem) {
  video::Kernel k;
  EXPECT_EQ(k.open("/nowhere", O_RDWR), -1);
  const int fd = k.open("/dev/zero", O_RDWR);
  ASSERT_GE(fd, 0);
  v4l2_capability c{};
  EXPECT_EQ(k.ioctl(fd, VIDIOC_QUERYCAP, &c), -1) << "that is no camera";
  void *m = k.mmap(4096, fd, 0);
  ASSERT_NE(m, MAP_FAILED);
  static_cast<uint8_t *>(m)[4095] = 1;
  EXPECT_EQ(k.munmap(m, 4096), 0);
  EXPECT_EQ(k.close(fd), 0);
}

TEST(VideoV4l2, TheSignalIsLostForAMoment) {
  in_reactor([&]() -> Task<void> {
    Rig r;
    EXPECT_FALSE(r.open());
    EXPECT_TRUE(r.source->start());
    r.driver->signal_lost = 2;
    r.driver->produce(7);
    auto next = r.source->next();
    const auto f = co_await next;
    EXPECT_TRUE(f);
    if (f) EXPECT_EQ(f->plane().data[0], 7);
    EXPECT_FALSE(r.source->error());
    EXPECT_EQ(r.source->stats().dropped, 2U);
  });
}
