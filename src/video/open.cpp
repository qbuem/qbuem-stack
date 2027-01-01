// Which source is for what, the test picture, and sources that come back.

#include "internal.hpp"

#include <qbuem/core/awaiters.hpp>
#include <qbuem/core/cancel.hpp>
#include <qbuem/video/testing.hpp>

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstring>
#include <fcntl.h>
#include <format>
#include <functional>
#include <map>
#include <sys/stat.h>
#include <unistd.h>

namespace qbuem::video {

using detail::failed;
using detail::failed_call;

// ─── The test picture ─────────────────────────────────────────────────────────

Rect pattern_square(const Format &f, uint64_t number) noexcept {
  const uint32_t side = std::max(std::min(f.width, f.height) / 8U, 1U);
  const auto along = [&](uint32_t size, uint64_t step) { // to and fro
    const uint64_t way = size - std::min(side, size);
    const uint64_t at = way == 0 ? 0 : number * step % (2 * way);
    return static_cast<uint32_t>(at > way ? 2 * way - at : at) & ~1U;
  };
  return {.x = along(f.width, 4), .y = along(f.height, 2), .width = side, .height = side};
}

void draw_pattern(Frame &f, uint64_t number) noexcept {
  const Rect r = pattern_square(f.format(), number);
  const Plane p = f.edit();
  const std::size_t each = p.row_bytes / std::max(f.width(), 1U);
  const bool rgb = f.pixels() == Pixels::Rgb || f.pixels() == Pixels::Bgra;
  if (f.pixels() == Pixels::Jpeg) return;
  for (uint32_t y = 0; y < f.height(); ++y) {
    uint8_t *row = p.row(y);
    const bool inside = y - r.y < r.height;
    for (uint32_t x = 0; x < f.width(); ++x) {
      const auto v = static_cast<uint8_t>(inside && x - r.x < r.width ? 235 : 16 + (static_cast<uint64_t>(x) * 128 / f.width()));
      row[x * each] = v;
      for (std::size_t c = 1; c < each; ++c) row[x * each + c] = rgb ? v : 128;
    }
  }
  for (int i = 1; i < f.format().planes(); ++i) {
    const Plane c = f.edit(static_cast<std::size_t>(i));
    for (uint32_t y = 0; y < c.rows; ++y) std::memset(c.row(y), 128, c.row_bytes);
  }
}

namespace {

class PatternReader final : public Reader {
public:
  PatternReader(FramePool pool, double fps) : pool_(std::move(pool)), fps_(fps) {}
  [[nodiscard]] Format format() const override { return pool_.format(); }
  [[nodiscard]] double fps() const override { return fps_; }
  Result<Frame> read() override {
    Frame f = pool_.get();
    if (!f) return failed(std::errc::operation_canceled);
    draw_pattern(f, number_++);
    return f;
  }
  Result<void> rewind() override { return {}; } // not covered: only asked for at the end, and there is none
  void cancel() noexcept override { pool_.close(); }

private:
  FramePool pool_;
  double fps_;
  uint64_t number_ = 0;
};

std::string ending(const std::string &path) {
  const std::size_t dot = path.rfind('.');
  if (dot == std::string::npos || path.find('/', dot) != std::string::npos) return {};
  std::string e = path.substr(dot + 1);
  std::ranges::transform(e, e.begin(), [](char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c + 32) : c; });
  return e;
}

struct Openers {
  std::mutex mutex;
  std::vector<Opener> all;
};
Openers &openers() {
  static Openers o;
  return o;
}

} // namespace

void add_opener(Opener opener) {
  const std::scoped_lock lock(openers().mutex);
  openers().all.insert(openers().all.begin(), std::move(opener));
}

std::vector<Device> cameras() {
#if defined(__linux__)
  Kernel kernel;
  return detail::list_v4l2(kernel, "/dev");
#elif defined(__APPLE__)
  return detail::list_cameras();
#else
  return {};
#endif
}

Mode &detail::mode_of(std::vector<Mode> &all, const Format &format) {
  const auto it = std::ranges::find(all, format, &Mode::format);
  return it != all.end() ? *it : all.emplace_back(Mode{.format = format});
}

void detail::add_rates(Mode &mode, double slowest, double fastest) {
  constexpr double kSame = 0.01; // 29.97 and 30 are not
  if (!std::isfinite(fastest) || !(slowest >= 0) || fastest <= 0 || slowest > fastest) return;
  const bool one = fastest - slowest < kSame;
  const bool first = mode.max_fps == 0;
  const bool listed = first || !mode.rates.empty();
  mode.min_fps = first ? slowest : std::min(mode.min_fps, slowest);
  mode.max_fps = std::max(mode.max_fps, fastest);
  if (!one || !listed) return mode.rates.clear();
  if (std::ranges::any_of(mode.rates, [&](double r) { return std::abs(r - fastest) < kSame; })) return;
  mode.rates.insert(std::ranges::upper_bound(mode.rates, fastest, std::greater{}), fastest);
}

void detail::sort_modes(std::vector<Mode> &all) {
  std::ranges::stable_sort(all, std::greater{}, [](const Mode &m) { return std::pair(uint64_t{m.format.width} * m.format.height, m.format.width); });
}

std::string detail::text_of(const Mode &mode) {
  std::string s = std::format("{}", mode.format);
  if (mode.max_fps <= 0) return s;
  if (mode.rates.empty()) return s + std::format(" {:.4g}-{:.4g} fps", mode.min_fps, mode.max_fps);
  for (std::size_t i = 0; i < mode.rates.size(); ++i) s += std::format("{} {:.4g}", i == 0 ? "" : ",", mode.rates[i]);
  return s + " fps";
}

namespace {

/// What it gives if nobody asks for anything else.
Result<std::vector<Mode>> only_mode(const Result<SourcePtr> &source) {
  if (!source) return std::unexpected(source.error());
  std::vector<Mode> all;
  if (const Format f = (*source)->format(); f.valid()) {
    const double fps = (*source)->fps();
    detail::add_rates(detail::mode_of(all, f), fps, fps);
  }
  return all;
}

std::optional<Result<SourcePtr>> ask_openers(const std::string &what, const Options &options) {
  std::vector<Opener> others;
  {
    const std::scoped_lock lock(openers().mutex);
    others = openers().all;
  }
  for (const Opener &o : others)
    if (auto r = o(what, options)) return r;
  return std::nullopt;
}

} // namespace

Result<std::vector<Mode>> modes(const std::string &what) {
  if (const auto r = ask_openers(what, {})) return only_mode(*r);
#if defined(__linux__)
  Kernel kernel;
  if (what.starts_with("/dev/video")) return detail::v4l2_modes(kernel, what);
  if (what.starts_with("camera:")) return detail::v4l2_camera_modes(std::string_view(what).substr(7), kernel, "/dev");
#elif defined(__APPLE__)
  if (what.starts_with("camera:")) return detail::camera_modes(std::string_view(what).substr(7));
#endif
  struct stat about{};
  if (what == "-" || (::stat(what.c_str(), &about) == 0 && !S_ISREG(about.st_mode))) return failed(std::errc::not_supported);
  return only_mode(open(what));
}

Result<SourcePtr> open(const std::string &what, const Options &options) {
  if (auto r = ask_openers(what, options)) return std::move(*r);
  if (auto r = detail::open_shared(what, options)) return std::move(*r);
  if (what == "pattern:") {
    auto pool = FramePool::make({.width = options.width != 0 ? options.width : 640,
                                 .height = options.height != 0 ? options.height : 480,
                                 .pixels = options.pixels.value_or(Pixels::Nv12)},
                                std::clamp<std::size_t>(options.buffers, 2, FramePool::kMost));
    if (!pool || pool->format().pixels == Pixels::Jpeg) return failed(std::errc::invalid_argument);
    return play(what, std::make_unique<PatternReader>(std::move(*pool), options.fps > 0 ? options.fps : 30), options);
  }
  if (what.starts_with("/dev/video")) return open_v4l2(what, options);
  if (what.starts_with("camera:")) {
    const std::string which = what.substr(7);
#if defined(__APPLE__)
    return detail::open_camera(which, options);
#elif defined(__linux__)
    return detail::open_v4l2_camera(which, options, std::make_shared<Kernel>(), "/dev");
#else
    return failed(std::errc::no_such_device);
#endif
  }

  const std::string kind = ending(what);
  if (what == "-" || kind == "y4m" || kind == "mjpeg" || kind == "mjpg" || kind == "jpg" || kind == "jpeg") {
    const int fd = what == "-" ? ::dup(STDIN_FILENO) : ::open(what.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return failed_call(errno);
    auto reader = kind != "y4m" && what != "-" ? read_mjpeg(fd, options.fps > 0 ? options.fps : 30, options.buffers) : read_y4m(fd, options.buffers);
    if (!reader) return std::unexpected(reader.error());
    return play(what, std::move(*reader), options);
  }
#ifdef __APPLE__
  if (kind == "mp4" || kind == "mov" || kind == "m4v") {
    auto reader = detail::read_movie(what, options);
    if (!reader) return std::unexpected(reader.error());
    return play(what, std::move(*reader), options);
  }
#endif
  return failed(std::errc::not_supported);
}

// ─── reconnecting() ───────────────────────────────────────────────────────────

namespace {

/// Those of the source that is there now. Keeps what was set, for the next one.
class Remembered final : public Controls {
public:
  void use(const SourcePtr &source) {
    std::map<std::string, double, std::less<>> all;
    {
      const std::scoped_lock lock(mutex_);
      now_ = source;
      all = set_;
    }
    if (source)
      for (const auto &[name, value] : all) (void)source->controls().set(name, value);
  }
  [[nodiscard]] SourcePtr source() const {
    const std::scoped_lock lock(mutex_);
    return now_;
  }
  [[nodiscard]] std::vector<Control> list() const override {
    const auto s = source();
    return s ? s->controls().list() : std::vector<Control>();
  }
  [[nodiscard]] Result<double> get(std::string_view name) const override {
    const auto s = source();
    if (!s) return failed(std::errc::no_such_device);
    return s->controls().get(name);
  }
  Result<void> set(std::string_view name, double value) override {
    const auto s = source();
    if (!s) return failed(std::errc::no_such_device);
    auto r = s->controls().set(name, value);
    if (r) {
      const std::scoped_lock lock(mutex_);
      set_.insert_or_assign(std::string(name), value);
    }
    return r;
  }

private:
  mutable std::mutex mutex_;
  SourcePtr now_;
  std::map<std::string, double, std::less<>> set_;
};

class Reconnecting final : public detail::Base {
  using OpenFn = std::function<Result<SourcePtr>()>;

public:
  /// @param name Until there is a source that has one.
  Reconnecting(OpenFn open, const ReconnectOptions &o, std::string name = {})
      : open_(std::make_shared<OpenFn>(std::move(open))), options_(o), time_(o.time ? o.time : system_time()), name_(std::move(name)) {}
  ~Reconnecting() override { stop(); }

  Result<void> begin() {
    auto s = (*open_)();
    if (!s && options_.attempts == 1) return std::unexpected(s.error());
    if (s) use(*s);
    else lost(s.error());
    tries_ = s ? 0 : 1;
    return {};
  }

  [[nodiscard]] std::string name() const override {
    const std::scoped_lock lock(mutex_);
    return name_;
  }
  [[nodiscard]] Format format() const override {
    const std::scoped_lock lock(mutex_);
    return format_;
  }
  Result<void> start() override {
    if (const auto s = controls_.source()) (void)s->start(); // next() finds out, and tries again
    return {};
  }
  Step<std::optional<Frame>> next() override { return look(); }
  void stop() noexcept override {
    stopping_.request_stop();
    if (const auto s = controls_.source()) s->stop();
  }
  Controls &controls() override { return controls_; }
  [[nodiscard]] std::error_code error() const noexcept override {
    if (const auto e = Base::error(); e || stopping_.stop_requested()) return e;
    const std::scoped_lock lock(mutex_);
    return missing_;
  }
  [[nodiscard]] double fps() const noexcept override {
    const auto s = controls_.source();
    return s ? s->fps() : 0;
  }

private:
  void use(const SourcePtr &s) {
    {
      const std::scoped_lock lock(mutex_);
      name_ = s->name();
      format_ = s->format();
      missing_.clear();
    }
    controls_.use(s);
  }

  void lost(std::error_code why) {
    last_ = why;
    const std::scoped_lock lock(mutex_);
    missing_ = why;
  }

  Task<std::optional<Frame>> look() {
    const std::stop_token stopping = stopping_.get_token();
    while (!stopping.stop_requested()) {
      if (auto s = controls_.source()) {
        if (stopping.stop_requested()) s->stop(); // stop() came before this one was there
        if (auto f = co_await s->next()) {
          tries_ = 0;
          f->number += offset_;
          number_ = f->number;
          co_return count(std::move(*f));
        }
        if (stopping.stop_requested()) break;
        drop(s->stats().dropped);
        lost(s->error());
        if (!last_ && !options_.at_end) co_return std::nullopt;
        offset_ = number_ + 1; // the new one begins to count again
        controls_.use(nullptr);
        old_ = std::move(s);
      }
      if (options_.attempts > 0 && tries_ >= options_.attempts) co_return fail(last_);
      const auto wait = std::min(options_.longest_wait, std::chrono::milliseconds(options_.first_wait * (1LL << std::min(tries_, 20))));
      ++tries_;
      (void)co_await with_stop(time_->sleep_until(time_->now() + wait), stopping);
      if (stopping.stop_requested()) break;
      auto s = co_await thread_.run([open = open_, old = std::move(old_)]() mutable {
        old.reset(); // to switch a camera off takes time, and it cannot be opened twice
        auto n = (*open)();
        if (n)
          if (const auto r = (*n)->start(); !r) return Result<SourcePtr>(std::unexpected(r.error()));
        return n;
      });
      if (s) use(*s);
      else lost(s.error());
    }
    co_return std::nullopt;
  }

  std::shared_ptr<OpenFn> open_;
  ReconnectOptions options_;
  std::shared_ptr<TimeSource> time_;
  Remembered controls_;
  std::stop_source stopping_;
  mutable std::mutex mutex_;
  std::string name_;
  Format format_{};
  std::error_code missing_; ///< Why there is none now.

  // Of the reader.
  std::error_code last_;
  SourcePtr old_;
  int tries_ = 0;
  uint64_t offset_ = 0;
  uint64_t number_ = 0;
  OffloadPool thread_{1};
};

} // namespace

Result<SourcePtr> reconnecting(std::function<Result<SourcePtr>()> open, const ReconnectOptions &options) {
  auto s = std::make_shared<Reconnecting>(std::move(open), options);
  if (const auto r = s->begin(); !r) return std::unexpected(r.error());
  return s;
}

Result<SourcePtr> open_always(const std::string &what, const Options &options, StandbyOptions standby) {
  auto first = open(what, options);
  struct stat about{};
  const bool is_file = ::stat(what.c_str(), &about) == 0 && (S_ISREG(about.st_mode) || S_ISFIFO(about.st_mode));
  const bool comes_back = !is_file && what != "pattern:" && (what.starts_with("/dev/") || what.find(':') < what.find('/'));
  if (!comes_back) return !first || !standby.at_end ? std::move(first) : Result<SourcePtr>(with_standby(std::move(*first), std::move(standby)));
  if (!first && (first.error() == std::errc::not_supported || first.error() == std::errc::invalid_argument)) return first;
  if (!standby.format.valid()) standby.format = {.width = options.width, .height = options.height, .pixels = options.pixels.value_or(Pixels::Nv12)};
  if (standby.fps <= 0) standby.fps = options.fps;
  auto again = std::make_shared<Reconnecting>(
      [what, options, there = first ? std::move(*first) : nullptr]() mutable -> Result<SourcePtr> {
        if (there) return std::exchange(there, nullptr);
        return open(what, options);
      },
      ReconnectOptions{.at_end = true}, what);
  if (const auto r = again->begin(); !r) return std::unexpected(r.error());
  return with_standby(std::move(again), std::move(standby));
}

} // namespace qbuem::video
