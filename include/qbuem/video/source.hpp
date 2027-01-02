#pragma once

/**
 * @file qbuem/video/source.hpp
 * @brief Pictures from a camera, a file, a pipe or another process, always in the same way.
 * @ingroup qbuem_video
 *
 * @code
 * auto source = video::open("/dev/video0", {.width = 1280, .height = 720});   // blocks: not in a reactor
 *
 * Task<void> look() {
 *   while (auto frame = co_await (*source)->next()) use(*frame);
 *   if ((*source)->error()) ...                          // otherwise it is the end of the file, or stop()
 * }
 *
 * auto pipeline = pipeline_builder<video::Frame>()       // or as the beginning of a pipeline
 *                     .with_source(video::from(*source), 2)
 *                     .add(...)
 * @endcode
 *
 * | what | where |
 * |------|-------|
 * | `/dev/video0` | Linux, V4L2 |
 * | `camera:`, `camera:1`, `camera:NAME` | the first one, the second one, or whose name begins like that. macOS and Linux |
 * | `clip.y4m`, or `-` for the standard input, or a named pipe | everywhere. Not compressed: what `ffmpeg -f yuv4mpegpipe` writes |
 * | `clip.mjpeg`, `picture.jpg` | everywhere. JPEG pictures one after the other |
 * | `clip.mp4`, `clip.mov`, `clip.m4v` | macOS, which decodes them |
 * | `shm:NAME` | from another process, see shared.hpp |
 * | `pattern:` | drawn, for trying things without a camera |
 * | anything else | add_opener() |
 *
 * There is no decoder for H.264 on Linux, and no RTSP: pipe it in from a program that can do it,
 * `ffmpeg -i rtsp://... -f yuv4mpegpipe - | your_program`, or add_opener().
 */

#include <qbuem/core/offload_pool.hpp>
#include <qbuem/core/task.hpp>
#include <qbuem/core/time_source.hpp>
#include <qbuem/video/control.hpp>
#include <qbuem/video/frame.hpp>

#include <algorithm>
#include <chrono>
#include <format>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace qbuem::video {

using qbuem::system_time;
using qbuem::TimeSource;

/// How to open a source.
struct Options {
  /// What you would like. A camera takes the nearest that it can do, and a file has its own: see Source::format().
  uint32_t width = 0; ///< 0: whatever it has.
  uint32_t height = 0; ///< 0: whatever it has.
  double fps = 0; ///< Pictures in a second. 0: whatever it has.
  /// Nothing: whatever it has.
  std::optional<Pixels> pixels{};

  /// How many pictures there is memory for, that is how many can be in use at once. A camera without a free one loses pictures.
  uint32_t buffers = 8;
  /// Give only the newest picture when several are waiting. Files give all.
  bool newest = true;
  /// A camera that sends nothing for so long is broken: `timed_out`. 0: wait for ever.
  std::chrono::milliseconds stall{3000};

  bool real_time = true; ///< Files: at the pace at which they were taken. Otherwise as fast as they are read.
  bool loop = false;     ///< Files: again from the beginning.
  std::shared_ptr<TimeSource> time{}; ///< Null: system_time().
  /// Files, with `real_time`: leave out the pictures whose time is over, as a camera does, and count them as dropped. Otherwise a program
  /// that is too slow gets all of them, later and later. After more than a second without next() it goes on where it was, in any case.
  bool skip_late = false;
  /// Files: play them so often, and then it is the end. 0: once, or for ever with `loop`, which counts for nothing otherwise.
  uint32_t times = 0;
};

/// What a source has counted.
struct SourceStats {
  uint64_t frames = 0;  ///< Given by next().
  uint64_t dropped = 0; ///< Lost because nobody took them in time, or because they were damaged.
};

/// Where pictures come from. For one reader. To write one of your own see also testing.hpp.
class Source {
public:
  Source() = default;
  Source(const Source &) = delete;
  Source &operator=(const Source &) = delete;
  virtual ~Source() = default;

  /// For people.
  [[nodiscard]] virtual std::string name() const = 0;
  /// What the pictures have. Known after start().
  [[nodiscard]] virtual Format format() const = 0;

  /// Switch it on. May block for a second, so not in a reactor; from() and the first next() do it if you have not.
  virtual Result<void> start() = 0;
  /// The next picture. Nothing at the end, after stop(), and after an error.
  virtual Step<std::optional<Frame>> next() = 0;
  /// next() gives nothing from now on, also one that is waiting. For good. From any thread. Pictures that are in use stay valid.
  /// A camera is switched off when the source is destroyed.
  virtual void stop() noexcept = 0;
  /// Why there are no more. None: because it is the end.
  [[nodiscard]] virtual std::error_code error() const noexcept = 0;

  /// What can be changed while it runs.
  virtual Controls &controls() = 0;
  /// From any thread.
  [[nodiscard]] virtual SourceStats stats() const noexcept = 0;

  /// Pictures in a second that it is set to, which may not be what you have asked for. Known after start(). 0: not known.
  /// From any thread. In the dark a camera may send fewer.
  [[nodiscard]] virtual double fps() const noexcept { return 0; }
};
/// Shared, as a stage and those who control it both have it.
using SourcePtr = std::shared_ptr<Source>;

/// See the table above. `not_supported` if nobody knows what this is. Blocks.
Result<SourcePtr> open(const std::string &what, const Options &options = {});

/// Nothing if it is not for this one.
using Opener = std::function<std::optional<Result<SourcePtr>>(const std::string &what, const Options &options)>;
/// For things that this library does not know. They are asked before its own.
void add_opener(Opener opener);

/// A camera.
struct Device {
  std::string what; ///< For open().
  std::string name; ///< For people.
};
/// The cameras of this machine. Blocks.
[[nodiscard]] std::vector<Device> cameras();

/// One size and kind of picture that a source has.
struct Mode {
  /// What the camera sends by itself. macOS turns what has no name here, and compressed pictures, into Nv12. It also makes other Pixels
  /// than these if Options ask for them, except for Gray and Jpeg.
  Format format;
  double min_fps = 0; ///< The slowest. 0: not known.
  double max_fps = 0; ///< The fastest. 0: not known.
  /// Only these, the fastest first. Empty: all from `min_fps` to `max_fps`.
  std::vector<double> rates{};

  /// Can it do so many pictures in a second? 29.97 is as good as 30.
  [[nodiscard]] bool has(double fps) const noexcept {
    const auto near = [fps](double a, double b) { return fps > a - 0.05 && fps < b + 0.05; };
    if (max_fps <= 0) return false; // nobody knows
    if (rates.empty()) return near(min_fps, max_fps);
    return std::ranges::any_of(rates, [&near](double r) { return near(r, r); });
  }
  /// To open() it in this way. `fps` 0: the fastest. Change the rest as you like.
  [[nodiscard]] Options options(double fps = 0) const {
    return {.width = format.width, .height = format.height, .fps = fps > 0 ? fps : max_fps, .pixels = format.pixels};
  }
};
namespace detail {
std::string text_of(const Mode &mode); // for std::format, see below
}
/**
 * @brief What a camera can do, the largest pictures first, and those of one size with the least work for others first.
 *
 * Does not switch it on, and somebody else may be using it. Blocks. A driver on Linux may allow every size between two: then these are
 * the usual ones of them, the smallest and the largest.
 *
 * Everything else that open() knows has one: what it gives if you ask for nothing. It is opened for that, but not started, and closed again.
 *
 * @code
 * const auto modes = video::modes("camera:");
 * for (const auto &m : modes.value()) std::println("{}", m);   // 1280x720 nv12 15-30 fps
 * auto source = video::open("camera:", modes->front().options(30));
 * @endcode
 *
 * @param what As for open().
 * @returns The error of open() if it cannot be opened. `not_supported` also for a pipe, whose beginning would be lost.
 */
[[nodiscard]] Result<std::vector<Mode>> modes(const std::string &what);

/// Settings of reconnecting().
struct ReconnectOptions {
  /// Until the second try.
  std::chrono::milliseconds first_wait{200};
  std::chrono::milliseconds longest_wait{5000}; ///< It is doubled until then.
  int attempts = 0; ///< So many in a row without a picture, then its error is that of this. 0: for ever.
  std::shared_ptr<TimeSource> time{}; ///< Null: system_time().
  bool at_end = false; ///< Also when it ends without an error, as `shm:` does when the sender has ended. Not for files.
};
/**
 * @brief A source that is opened again when it fails, for a camera whose cable is pulled out.
 *
 * What was set in controls() is set again. It ends when the inner one ends without an error, unless `at_end`. The first time is now, and an
 * error then is returned, unless `attempts` allows more: then it goes on in next(). Meanwhile error() tells why there is no source.
 */
Result<SourcePtr> reconnecting(std::function<Result<SourcePtr>()> open, const ReconnectOptions &options = {});

/// Settings of with_standby().
struct StandbyOptions {
  /// What to show meanwhile.
  enum class Show : uint8_t {
    Black,
    Last, ///< The last picture that came. Black if there has been none.
  };
  Show show = Show::Black; ///< Of no meaning with a `picture`.
  Frame picture{}; ///< Show this one instead, such as a "no signal" of your own.
  /// So long without a picture is no signal. Longer than from one picture to the next.
  std::chrono::milliseconds after{500};
  double fps = 0;  ///< Pictures in a second meanwhile. 0: as many as the source gives, or 30.
  Format format{}; ///< Of the black one. Empty: as the last picture, or as the source says, or 640 x 480 Nv12.
  bool at_end = false; ///< Also after the end, such as that of a file: then only stop() ends it.
};
/**
 * @brief A source that never stops giving: another picture for as long as this one gives nothing, be it silent or broken.
 *
 * Those pictures have Frame::standby, so leave them out where you look for something. A real one is given at once when it comes. After an
 * error the source is not asked again; error() tells it meanwhile. open_always() does this together with reconnecting().
 *
 * @param source Must not be null.
 */
[[nodiscard]] SourcePtr with_standby(SourcePtr source, StandbyOptions options = {});

/**
 * @brief open() for a program that runs for a long time: gives pictures until stop(), whatever happens to the camera.
 *
 * It opens it again when it fails, and until then gives black pictures, or what `standby` says: see reconnecting() and with_standby(). It
 * also begins without a camera. What is wrong at the moment is in error().
 *
 * Files and `pattern:` cannot be pulled out: they are as with open(), and come to an end, unless `standby` has `at_end`.
 *
 * @code
 * auto camera = video::open_always("camera:", {.width = 1280, .height = 720, .fps = 30});
 * while (auto frame = co_await (*camera)->next())
 *   if (!frame->standby) look_at(*frame);
 * @endcode
 *
 * @param what As for open().
 * @param options As for open(). The black pictures have the same size, pixels and fps if they are given here.
 * @param standby What to show meanwhile.
 * @returns The error of open() if it is not worth trying again: there is no such thing, or not with these options.
 */
Result<SourcePtr> open_always(const std::string &what, const Options &options = {}, StandbyOptions standby = {});

/// Beginning of a pipeline: `with_source(video::from(source), 2)`. Keep the channel short, otherwise old pictures wait in it.
class SourceStage {
public:
  /// @param source Must not be null.
  explicit SourceStage(SourcePtr source) noexcept : source_(std::move(source)) {}
  /// Starts the source. The pipeline calls it.
  [[nodiscard]] Result<void> init() const { return source_->start(); }
  /// The next picture.
  Step<std::optional<Frame>> next() const { return source_->next(); }
  /// Stops the source.
  void close() const noexcept { source_->stop(); }

private:
  SourcePtr source_;
};
/// A source for PipelineBuilder::with_source().
[[nodiscard]] inline SourceStage from(SourcePtr source) noexcept { return SourceStage(std::move(source)); }

// ─── For sources of files ─────────────────────────────────────────────────────

/// Reads one picture after the other, in a thread where it may block. Play makes a Source of it.
class Reader {
public:
  Reader() = default;
  Reader(const Reader &) = delete;
  Reader &operator=(const Reader &) = delete;
  virtual ~Reader() = default;
  /// What the pictures have.
  [[nodiscard]] virtual Format format() const = 0;
  [[nodiscard]] virtual double fps() const = 0; ///< 0: not known.
  /// An empty one at the end.
  virtual Result<Frame> read() = 0;
  /// `not_supported` for a pipe.
  virtual Result<void> rewind() = 0;
  /// A read() that waits has to end. From any thread.
  virtual void cancel() noexcept = 0;
};
/// With the controls `paused`, `speed` and `loop`.
Result<SourcePtr> play(std::string name, std::unique_ptr<Reader> reader, const Options &options = {});

/// Of uncompressed video (YUV4MPEG2). Takes the fd, which may be a pipe.
Result<std::unique_ptr<Reader>> read_y4m(int fd, uint32_t buffers = 8);
/// Of JPEG pictures one after the other. Takes the fd.
Result<std::unique_ptr<Reader>> read_mjpeg(int fd, double fps = 30, uint32_t buffers = 8);

} // namespace qbuem::video

/// "1280x720 nv12 15-30 fps", or "640x480 yuyv 30, 15, 5 fps". With width and alignment as for text.
template <>
struct std::formatter<qbuem::video::Mode> : std::formatter<std::string> {
  /// For std::format().
  template <typename Context>
  auto format(const qbuem::video::Mode &m, Context &ctx) const {
    return std::formatter<std::string>::format(qbuem::video::detail::text_of(m), ctx);
  }
};
