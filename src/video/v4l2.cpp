// Cameras of Linux. The driver writes into memory that is mapped here, and a Frame is that memory.

#include <qbuem/video/v4l2.hpp>

#include "internal.hpp"

#include <cerrno>
#include <charconv>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#ifdef __linux__
#include <qbuem/core/awaiters.hpp>
#include <qbuem/core/cancel.hpp>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <linux/videodev2.h>
#endif

namespace qbuem::video {

using detail::failed;
using detail::failed_call;

int Kernel::open(const char *path, int flags) { return ::open(path, flags); }
int Kernel::close(int fd) { return ::close(fd); }
int Kernel::ioctl(int fd, unsigned long request, void *argument) { return ::ioctl(fd, request, argument); }
void *Kernel::mmap(std::size_t length, int fd, off_t offset) { return ::mmap(nullptr, length, PROT_READ | PROT_WRITE, MAP_SHARED, fd, offset); }
int Kernel::munmap(void *memory, std::size_t length) { return ::munmap(memory, length); }

#ifndef __linux__

Result<SourcePtr> open_v4l2(const std::string & /*path*/, const Options & /*options*/, std::shared_ptr<Kernel> /*kernel*/) { // NOLINT(performance-unnecessary-value-param)
  return failed(std::errc::not_supported);
}

#else

namespace {

constexpr uint32_t kCapture = V4L2_BUF_TYPE_VIDEO_CAPTURE;

struct Known {
  uint32_t code;
  Pixels pixels;
};
/// The best first: those that need the least work before a network or an encoder can use them.
constexpr std::array<Known, 9> kKnown{{{V4L2_PIX_FMT_NV12, Pixels::Nv12},
                                       {V4L2_PIX_FMT_YUV420, Pixels::I420},
                                       {V4L2_PIX_FMT_YUYV, Pixels::Yuyv},
                                       {V4L2_PIX_FMT_RGB24, Pixels::Rgb},
                                       {V4L2_PIX_FMT_XBGR32, Pixels::Bgra},
                                       {V4L2_PIX_FMT_BGR32, Pixels::Bgra},
                                       {V4L2_PIX_FMT_GREY, Pixels::Gray},
                                       {V4L2_PIX_FMT_MJPEG, Pixels::Jpeg},
                                       {V4L2_PIX_FMT_JPEG, Pixels::Jpeg}}};

/// The open camera. Lives until the last of its pictures is gone.
class Camera : public std::enable_shared_from_this<Camera> {
public:
  struct Slot final : Buffer {
    Camera *home = nullptr;
    uint32_t index = 0;
    uint8_t *memory = nullptr;
    std::size_t size = 0;
    std::shared_ptr<Camera> keep;
    void release() noexcept override {
      const auto camera = std::move(keep);
      (void)camera->give(index);
    }
  };

  Camera(std::shared_ptr<Kernel> kernel, int fd) noexcept : kernel_(std::move(kernel)), fd_(fd) {}
  Camera(const Camera &) = delete;
  Camera &operator=(const Camera &) = delete;
  ~Camera() {
    for (const Slot &s : slots_)
      if (s.memory != nullptr) (void)kernel_->munmap(s.memory, s.size);
    (void)kernel_->close(fd_);
  }

  [[nodiscard]] int fd() const noexcept { return fd_; }
  int call(unsigned long request, void *argument) const {
    int r = 0;
    do r = kernel_->ioctl(fd_, request, argument);
    while (r < 0 && errno == EINTR);
    return r;
  }
  template <typename T>
  Result<void> ask(unsigned long request, T &argument) const {
    if (call(request, &argument) < 0) return failed_call(errno);
    return {};
  }

  Result<void> map(uint32_t wanted) {
    v4l2_requestbuffers r{};
    r.count = wanted;
    r.type = kCapture;
    r.memory = V4L2_MEMORY_MMAP;
    if (auto ok = ask(VIDIOC_REQBUFS, r); !ok) return ok;
    if (r.count < 2) return failed(std::errc::not_enough_memory);
    slots_ = std::vector<Slot>(r.count);
    for (uint32_t i = 0; i < r.count; ++i) {
      v4l2_buffer b = buffer(i);
      if (auto ok = ask(VIDIOC_QUERYBUF, b); !ok) return ok;
      void *p = kernel_->mmap(b.length, fd_, static_cast<off_t>(b.m.offset));
      if (p == MAP_FAILED) return failed_call(errno);
      Slot &s = slots_[i];
      s.home = this;
      s.index = i;
      s.memory = static_cast<uint8_t *>(p);
      s.size = b.length;
    }
    return {};
  }
  static v4l2_buffer buffer(uint32_t index) noexcept {
    v4l2_buffer b{};
    b.index = index;
    b.type = kCapture;
    b.memory = V4L2_MEMORY_MMAP;
    return b;
  }
  /// To the driver, so that it writes into it.
  Result<void> give(uint32_t index) noexcept {
    v4l2_buffer b = buffer(index);
    queued_.fetch_add(1); // before: it may come back before the call returns
    if (call(VIDIOC_QBUF, &b) == 0) return {};
    const int e = errno;
    queued_.fetch_sub(1);
    return failed_call(e);
  }
  std::vector<Slot> &slots() noexcept { return slots_; }
  std::atomic<uint32_t> &queued() noexcept { return queued_; }

private:
  std::shared_ptr<Kernel> kernel_;
  int fd_;
  std::vector<Slot> slots_;
  std::atomic<uint32_t> queued_{0};
};

/// "White Balance, Automatic" -> "white_balance_automatic", like v4l2-ctl does it.
std::string plain(const uint8_t *name, std::size_t most) {
  std::string out;
  for (std::size_t i = 0; i < most && name[i] != 0; ++i) {
    if (std::isalnum(name[i]) != 0 && name[i] < 128) out += static_cast<char>(std::tolower(name[i]));
    else if (!out.empty() && out.back() != '_') out += '_';
  }
  while (!out.empty() && out.back() == '_') out.pop_back();
  return out;
}

void add_controls(const std::shared_ptr<Camera> &camera, ControlSet &out) {
  v4l2_queryctrl q{};
  q.id = V4L2_CTRL_FLAG_NEXT_CTRL;
  for (int most = 1000; most > 0 && camera->call(VIDIOC_QUERYCTRL, &q) == 0; --most, q.id |= V4L2_CTRL_FLAG_NEXT_CTRL) {
    if ((q.flags & V4L2_CTRL_FLAG_DISABLED) != 0) continue;
    Control c{.name = plain(q.name, sizeof(q.name)), .min = static_cast<double>(q.minimum), .max = static_cast<double>(q.maximum),
              .preset = static_cast<double>(q.default_value), .read_only = (q.flags & V4L2_CTRL_FLAG_READ_ONLY) != 0};
    switch (q.type) {
    case V4L2_CTRL_TYPE_INTEGER: c.kind = Control::Kind::Integer; break;
    case V4L2_CTRL_TYPE_BOOLEAN: c.kind = Control::Kind::Toggle; break;
    case V4L2_CTRL_TYPE_BUTTON: c.kind = Control::Kind::Button; break;
    case V4L2_CTRL_TYPE_MENU:
    case V4L2_CTRL_TYPE_INTEGER_MENU: c.kind = Control::Kind::Choice; break;
    default: continue; // the title of a group, and what is no number
    }
    if (c.name.empty()) continue;
    if (c.kind == Control::Kind::Choice) {
      if (q.minimum < 0 || q.maximum > 255) continue;
      for (int i = 0; i <= q.maximum; ++i) { // those that there are not keep an empty name
        v4l2_querymenu m{};
        m.id = q.id;
        m.index = static_cast<uint32_t>(i);
        const bool there = i >= q.minimum && camera->call(VIDIOC_QUERYMENU, &m) == 0;
        c.choices.push_back(!there                                ? std::string()
                            : q.type == V4L2_CTRL_TYPE_MENU ? plain(m.name, sizeof(m.name))
                                                                  : std::to_string(m.value));
      }
    }
    const uint32_t id = q.id;
    // Not the camera itself: a set of controls may outlive it, and then there is nothing to change.
    const std::weak_ptr<Camera> weak = camera;
    auto get = [weak, id]() -> Result<double> {
      const auto cam = weak.lock();
      if (!cam) return failed(std::errc::no_such_device);
      v4l2_control v{.id = id, .value = 0};
      if (auto ok = cam->ask(VIDIOC_G_CTRL, v); !ok) return std::unexpected(ok.error());
      return v.value;
    };
    auto set = [weak, id, choices = c.choices](double value) -> Result<void> {
      const auto cam = weak.lock();
      if (!cam) return failed(std::errc::no_such_device);
      if (!choices.empty() && choices[static_cast<std::size_t>(value)].empty()) return failed(std::errc::result_out_of_range);
      v4l2_control v{.id = id, .value = static_cast<int32_t>(value)};
      return cam->ask(VIDIOC_S_CTRL, v);
    };
    if (c.read_only) out.add(std::move(c), std::move(get));
    else out.add(std::move(c), std::move(get), std::move(set));
  }
}

/// What a driver says that it can send.
std::vector<uint32_t> codes(const Camera &camera) {
  std::vector<uint32_t> all;
  for (uint32_t i = 0; i < 256; ++i) {
    v4l2_fmtdesc d{};
    d.index = i;
    d.type = kCapture;
    if (camera.call(VIDIOC_ENUM_FMT, &d) < 0) break;
    all.push_back(d.pixelformat);
  }
  return all;
}

/// Pictures in a second. 0 if that is no time.
double rate_of(const v4l2_fract &each) noexcept {
  return each.numerator == 0 ? 0 : static_cast<double>(each.denominator) / each.numerator;
}

using Size = std::pair<uint32_t, uint32_t>;

/// The smallest, the largest, and the usual ones between them.
std::vector<Size> sizes_between(const v4l2_frmsize_stepwise &s) {
  constexpr std::array<Size, 11> kUsual{{{320, 240}, {640, 360}, {640, 480}, {800, 600}, {1024, 768}, {1280, 720}, {1280, 960}, {1920, 1080}, {2560, 1440}, {3840, 2160}, {4096, 3072}}};
  const auto fits = [](uint32_t v, uint32_t min, uint32_t max, uint32_t step) { return v >= min && v <= max && (v - min) % std::max(step, 1U) == 0; };
  std::vector<Size> all{{s.min_width, s.min_height}, {s.max_width, s.max_height}};
  for (const auto &[w, h] : kUsual)
    if (fits(w, s.min_width, s.max_width, s.step_width) && fits(h, s.min_height, s.max_height, s.step_height)) all.emplace_back(w, h);
  return all;
}

std::vector<Size> sizes(const Camera &camera, uint32_t code) {
  std::vector<Size> all;
  for (uint32_t i = 0; i < 256; ++i) {
    v4l2_frmsizeenum s{};
    s.index = i;
    s.pixel_format = code;
    if (camera.call(VIDIOC_ENUM_FRAMESIZES, &s) < 0) break;
    if (s.type != V4L2_FRMSIZE_TYPE_DISCRETE) return sizes_between(s.stepwise);
    all.emplace_back(s.discrete.width, s.discrete.height);
  }
  if (!all.empty()) return all;
  // A simple driver does not tell them: what it would do now.
  v4l2_format f{};
  f.type = kCapture;
  if (camera.call(VIDIOC_G_FMT, &f) < 0) return all;
  f.fmt.pix.pixelformat = code;
  f.fmt.pix.bytesperline = 0;
  f.fmt.pix.sizeimage = 0;
  if (camera.call(VIDIOC_TRY_FMT, &f) == 0 && f.fmt.pix.pixelformat == code) all.emplace_back(f.fmt.pix.width, f.fmt.pix.height);
  return all;
}

void ask_rates(const Camera &camera, uint32_t code, Mode &mode) {
  for (uint32_t i = 0; i < 64; ++i) {
    v4l2_frmivalenum r{};
    r.index = i;
    r.pixel_format = code;
    r.width = mode.format.width;
    r.height = mode.format.height;
    if (camera.call(VIDIOC_ENUM_FRAMEINTERVALS, &r) < 0) return;
    if (r.type != V4L2_FRMIVAL_TYPE_DISCRETE) return detail::add_rates(mode, rate_of(r.stepwise.max), rate_of(r.stepwise.min)); // these are times
    detail::add_rates(mode, rate_of(r.discrete), rate_of(r.discrete));
  }
}

/// What it can do as a camera: `not_supported` if it is something else.
Result<v4l2_capability> ask_camera(const Camera &camera) {
  v4l2_capability cap{};
  if (camera.call(VIDIOC_QUERYCAP, &cap) < 0) return failed(std::errc::no_such_device); // some other device
  const uint32_t can = (cap.capabilities & V4L2_CAP_DEVICE_CAPS) != 0 ? cap.device_caps : cap.capabilities;
  if ((can & V4L2_CAP_VIDEO_CAPTURE) == 0 || (can & V4L2_CAP_STREAMING) == 0) return failed(std::errc::not_supported);
  return cap;
}

class V4l2Source final : public detail::Base {
public:
  V4l2Source(std::string path, const Options &o) : path_(std::move(path)), options_(o) {}
  ~V4l2Source() override {
    stop();
    starter_.shutdown(); // it may be about to switch it on
    turn_off();
  }

  Result<void> begin(std::shared_ptr<Kernel> kernel) {
    const int fd = kernel->open(path_.c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) return failed_call(errno);
    camera_ = std::make_shared<Camera>(std::move(kernel), fd);
    const auto cap = ask_camera(*camera_);
    if (!cap) return std::unexpected(cap.error());
    name_ = plain(cap->card, sizeof(cap->card));
    if (auto ok = choose(); !ok) return ok;
    set_rate();
    if (auto ok = camera_->map(std::clamp<uint32_t>(options_.buffers, 2, 32)); !ok) return ok;
    for (const auto &s : camera_->slots())
      if (s.size < least_) return failed(std::errc::not_supported); // the driver says one thing and does another
    add_controls(camera_, controls_);
    return {};
  }

  [[nodiscard]] std::string name() const override { return name_; }
  [[nodiscard]] Format format() const override { return format_; }
  Controls &controls() override { return controls_; }
  [[nodiscard]] double fps() const noexcept override { return fps_; }

  Result<void> start() override {
    const std::scoped_lock lock(switch_);
    if (stopping_.stop_requested()) return failed(std::errc::operation_canceled);
    if (on_) return {};
    for (const auto &s : camera_->slots())
      if (auto ok = camera_->give(s.index); !ok) return ok;
    auto type = static_cast<int>(kCapture);
    if (auto ok = camera_->ask(VIDIOC_STREAMON, type); !ok) return ok;
    on_ = true;
    return {};
  }

  Step<std::optional<Frame>> next() override {
    if (stopping_.stop_requested() || broken_) return std::optional<Frame>();
    if (ready_)
      if (auto f = take()) return std::optional<Frame>(count(std::move(*f)));
    return wait();
  }

  void stop() noexcept override { stopping_.request_stop(); }

private:
  /// A wish. The driver writes what it has made of it into the same place.
  void set_rate() {
    v4l2_streamparm p{};
    p.type = kCapture;
    p.parm.capture.timeperframe = {.numerator = 1000, .denominator = static_cast<uint32_t>(std::lround(std::clamp(options_.fps, 0.001, 1e6) * 1000))};
    if (options_.fps <= 0 || camera_->call(VIDIOC_S_PARM, &p) < 0) {
      p = {};
      p.type = kCapture;
      if (camera_->call(VIDIOC_G_PARM, &p) < 0) return;
    }
    if ((p.parm.capture.capability & V4L2_CAP_TIMEPERFRAME) != 0) fps_ = rate_of(p.parm.capture.timeperframe);
  }

  Result<void> choose() {
    const std::vector<uint32_t> there = codes(*camera_);
    v4l2_format now{};
    now.type = kCapture;
    if (auto ok = camera_->ask(VIDIOC_G_FMT, now); !ok) return ok;
    for (const bool exact : {true, false}) {
      for (const Known &k : kKnown) {
        if (exact != (options_.pixels && k.pixels == *options_.pixels)) continue;
        if (std::ranges::find(there, k.code) == there.end()) continue;
        v4l2_format f = now;
        f.fmt.pix.pixelformat = k.code;
        if (options_.width != 0) f.fmt.pix.width = options_.width;
        if (options_.height != 0) f.fmt.pix.height = options_.height;
        f.fmt.pix.field = V4L2_FIELD_NONE;
        f.fmt.pix.bytesperline = 0;
        f.fmt.pix.sizeimage = 0;
        if (camera_->call(VIDIOC_S_FMT, &f) < 0) {
          if (errno == EBUSY) return failed_call(EBUSY); // somebody else uses it
          continue;
        }
        if (f.fmt.pix.pixelformat != k.code) continue;
        format_ = {.width = f.fmt.pix.width, .height = f.fmt.pix.height, .pixels = k.pixels};
        if (!format_.valid()) continue;
        const Format row{.width = format_.width, .height = 1, .pixels = k.pixels};
        const std::size_t tight = k.pixels == Pixels::Nv12 || k.pixels == Pixels::I420 ? format_.width : row.bytes();
        stride_ = std::max<std::size_t>(f.fmt.pix.bytesperline, tight);
        if (stride_ > std::size_t{Format::kLargest} * 8) continue;
        // To the end of the last plane.
        const auto planes = planes_at(nullptr, format_, stride_);
        least_ = 0;
        for (int i = 0; k.pixels != Pixels::Jpeg && i < format_.planes(); ++i) {
          const Plane &p = planes[static_cast<std::size_t>(i)];
          least_ = std::max(least_, reinterpret_cast<uintptr_t>(p.data) + p.stride * (p.rows - 1) + p.row_bytes);
        }
        full_range_ = k.pixels == Pixels::Jpeg || f.fmt.pix.quantization == V4L2_QUANTIZATION_FULL_RANGE;
        return {};
      }
    }
    return failed(std::errc::not_supported);
  }

  /// The next picture, or `resource_unavailable_try_again`.
  Result<Frame> take_one() {
    for (;;) {
      v4l2_buffer b = Camera::buffer(0);
      if (camera_->call(VIDIOC_DQBUF, &b) < 0) {
        if (errno == EIO) { // "temporary problems like signal loss"
          drop();
          return failed(std::errc::resource_unavailable_try_again);
        }
        return failed_call(errno);
      }
      const uint32_t left = camera_->queued().fetch_sub(1) - 1;
      if (b.index >= camera_->slots().size()) return failed(std::errc::protocol_error);
      Camera::Slot &s = camera_->slots()[b.index];
      const std::size_t used = b.bytesused;
      const bool damaged = (b.flags & V4L2_BUF_FLAG_ERROR) != 0 || used > s.size || (format_.pixels == Pixels::Jpeg ? used < 4 : used != 0 && used < least_);
      const uint32_t step = b.sequence - last_; // the driver counts with 32 bits
      if (seen_ && step > 1 && step < 1U << 31U) drop(step - 1);
      number_ += seen_ ? (step < 1U << 31U ? step : 0) : b.sequence;
      seen_ = true;
      last_ = b.sequence;
      if (left == 0 || damaged) { // the driver must have at least one, otherwise there is nothing to wait for
        drop();
        if (auto ok = camera_->give(b.index); !ok) return std::unexpected(ok.error());
        continue;
      }
      auto planes = planes_at(s.memory, format_, stride_);
      if (format_.pixels == Pixels::Jpeg) planes[0].row_bytes = static_cast<uint32_t>(used);
      s.keep = camera_;
      Frame f(s, format_, planes);
      f.number = number_;
      f.full_range = full_range_;
      f.taken = Frame::Clock::now();
      if ((b.flags & V4L2_BUF_FLAG_TIMESTAMP_MASK) == V4L2_BUF_FLAG_TIMESTAMP_MONOTONIC) {
        const auto t = Frame::Clock::time_point(std::chrono::seconds(b.timestamp.tv_sec) + std::chrono::microseconds(b.timestamp.tv_usec));
        if (t < f.taken) f.taken = t;
      }
      return f;
    }
  }

  /// The one to give, or nothing: then it is time to wait, or broken_.
  std::optional<Frame> take() {
    std::optional<Frame> newest;
    for (;;) {
      auto f = take_one();
      if (!f) {
        if (f.error() != std::errc::resource_unavailable_try_again && f.error() != std::errc::operation_would_block && !newest) {
          broken_ = true;
          (void)fail(f.error());
        }
        return newest;
      }
      if (newest) drop();
      newest = std::move(*f);
      if (!options_.newest) return newest;
    }
  }

  Task<std::optional<Frame>> wait() {
    if (!ready_) { // it can take long: in another thread
      const auto r = co_await starter_.run([this] { return start(); });
      if (!r) {
        if (!stopping_.stop_requested()) (void)fail(r.error());
        broken_ = true;
        co_return std::nullopt;
      }
      ready_ = true;
    }
    detail::Patience patience(options_.stall);
    // The call tells whether the driver has something, and leaves it there.
    const auto look = [this](int) -> ssize_t {
      picture_ = take();
      if (picture_ || broken_) return 0;
      errno = EAGAIN;
      return -1;
    };
    auto r = co_await with_stop(with_timeout(async_try<EventType::Read>(camera_->fd(), look), patience.quarter()), stopping_.get_token());
    while (!r && r.error() == std::errc::timed_out && !stopping_.stop_requested() && patience.goes_on())
      r = co_await with_stop(with_timeout(async_try<EventType::Read>(camera_->fd(), look), patience.quarter()), stopping_.get_token());
    if (stopping_.stop_requested()) co_return std::nullopt;
    if (!r) {
      broken_ = true;
      co_return fail(r.error());
    }
    if (!picture_) {
      if (r->value < 0) (void)fail(std::error_code(r->error, std::system_category()));
      broken_ = true;
      co_return std::nullopt;
    }
    co_return count(std::move(*std::exchange(picture_, std::nullopt)));
  }

  void turn_off() noexcept {
    const std::scoped_lock lock(switch_);
    if (!std::exchange(on_, false)) return;
    auto type = static_cast<int>(kCapture);
    (void)camera_->call(VIDIOC_STREAMOFF, &type);
  }

  std::string path_;
  Options options_;
  std::string name_;
  Format format_{};
  double fps_ = 0; ///< Not changed after begin().
  std::size_t stride_ = 0;
  std::size_t least_ = 0; ///< Bytes of a complete picture.
  bool full_range_ = false;
  std::shared_ptr<Camera> camera_;
  ControlSet controls_;
  std::mutex switch_;
  bool on_ = false; ///< By switch_.
  std::stop_source stopping_;

  // Of the reader.
  bool ready_ = false;
  bool broken_ = false;
  bool seen_ = false;
  uint32_t last_ = 0;
  uint64_t number_ = 0;
  std::optional<Frame> picture_;
  OffloadPool starter_{1};
};

} // namespace

Result<SourcePtr> open_v4l2(const std::string &path, const Options &options, std::shared_ptr<Kernel> kernel) {
  auto s = std::make_shared<V4l2Source>(path, options);
  if (const auto r = s->begin(kernel ? std::move(kernel) : std::make_shared<Kernel>()); !r) return std::unexpected(r.error());
  return s;
}

std::vector<Device> detail::list_v4l2(Kernel &kernel, const std::string &directory) {
  std::vector<Device> all;
  std::error_code ignored;
  std::vector<std::pair<int, std::string>> there;
  for (const auto &e : std::filesystem::directory_iterator(directory, ignored)) {
    const std::string file = e.path().filename().string();
    if (file.starts_with("video") && file.size() > 5 && file.size() < 10 && std::ranges::all_of(file.substr(5), [](char c) { return c >= '0' && c <= '9'; }))
      there.emplace_back(std::stoi(file.substr(5)), e.path().string());
  }
  std::ranges::sort(there);
  for (const auto &[number, path] : there) {
    const int fd = kernel.open(path.c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) continue;
    v4l2_capability cap{};
    if (kernel.ioctl(fd, VIDIOC_QUERYCAP, &cap) == 0) {
      const uint32_t can = (cap.capabilities & V4L2_CAP_DEVICE_CAPS) != 0 ? cap.device_caps : cap.capabilities;
      if ((can & V4L2_CAP_VIDEO_CAPTURE) != 0 && (can & V4L2_CAP_STREAMING) != 0) all.push_back({.what = path, .name = plain(cap.card, sizeof(cap.card))});
    }
    (void)kernel.close(fd);
  }
  return all;
}

Result<std::vector<Mode>> detail::v4l2_modes(Kernel &kernel, const std::string &path) {
  const int fd = kernel.open(path.c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC);
  if (fd < 0) return failed_call(errno);
  const Camera camera(std::shared_ptr<Kernel>(std::shared_ptr<Kernel>(), &kernel), fd); // which is not owned
  if (const auto cap = ask_camera(camera); !cap) return std::unexpected(cap.error());
  const std::vector<uint32_t> there = codes(camera);
  std::vector<Mode> all;
  for (const Known &k : kKnown) {
    if (std::ranges::find(there, k.code) == there.end()) continue;
    for (const auto &[width, height] : sizes(camera, k.code)) {
      const Format format{.width = width, .height = height, .pixels = k.pixels};
      if (format.valid()) ask_rates(camera, k.code, mode_of(all, format));
    }
  }
  sort_modes(all);
  return all;
}

namespace {

/// The path of a camera: by its number, or how its name begins.
Result<std::string> find_v4l2(std::string_view which, Kernel &kernel, const std::string &directory) {
  std::size_t n = 0;
  const auto number = std::from_chars(which.data(), which.data() + which.size(), n);
  const bool counted = which.empty() || (number.ec == std::errc() && number.ptr == which.data() + which.size());
  const auto all = detail::list_v4l2(kernel, directory);
  for (std::size_t i = 0; i < all.size(); ++i)
    if (counted ? i == n : all[i].name.starts_with(which)) return all[i].what;
  return failed(std::errc::no_such_device);
}

} // namespace

Result<SourcePtr> detail::open_v4l2_camera(std::string_view which, const Options &options, std::shared_ptr<Kernel> kernel, const std::string &directory) {
  const auto path = find_v4l2(which, *kernel, directory);
  if (!path) return std::unexpected(path.error());
  return open_v4l2(*path, options, std::move(kernel));
}

Result<std::vector<Mode>> detail::v4l2_camera_modes(std::string_view which, Kernel &kernel, const std::string &directory) {
  const auto path = find_v4l2(which, kernel, directory);
  if (!path) return std::unexpected(path.error());
  return v4l2_modes(kernel, *path);
}

#endif

} // namespace qbuem::video
