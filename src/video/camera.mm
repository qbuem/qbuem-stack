// Cameras of a Mac. The system writes the pictures into memory of its own, and a Frame is that memory.
// The first time a program uses a camera the system asks the user.

#include "pixel_buffer.hpp"

#include <qbuem/core/cancel.hpp>
#include <qbuem/channel/async_channel.hpp>

#import <AVFoundation/AVFoundation.h>

#include <algorithm>
#include <charconv>
#include <cmath>
#include <functional>

@interface QbuemVideoReceiver : NSObject <AVCaptureVideoDataOutputSampleBufferDelegate>
@property(nonatomic) std::function<void(CMSampleBufferRef)> *picture;
@property(nonatomic) std::function<void()> *lost;
@end
@implementation QbuemVideoReceiver
- (void)captureOutput:(AVCaptureOutput *)output didOutputSampleBuffer:(CMSampleBufferRef)sample fromConnection:(AVCaptureConnection *)connection {
  if (self.picture != nullptr) (*self.picture)(sample);
}
- (void)captureOutput:(AVCaptureOutput *)output didDropSampleBuffer:(CMSampleBufferRef)sample fromConnection:(AVCaptureConnection *)connection {
  if (self.lost != nullptr) (*self.lost)();
}
@end

namespace qbuem::video::detail {

namespace {

NSArray<AVCaptureDevice *> *all_devices() {
  NSMutableArray<AVCaptureDeviceType> *types = [NSMutableArray arrayWithObject:AVCaptureDeviceTypeBuiltInWideAngleCamera];
  if (@available(macOS 14.0, *)) {
    [types addObject:AVCaptureDeviceTypeExternal];
    [types addObject:AVCaptureDeviceTypeContinuityCamera];
  }
  return [AVCaptureDeviceDiscoverySession discoverySessionWithDeviceTypes:types mediaType:AVMediaTypeVideo position:AVCaptureDevicePositionUnspecified].devices;
}

/// While its settings are changed.
class Locked {
public:
  explicit Locked(AVCaptureDevice *d) : device_(d), ok_([d lockForConfiguration:nil]) {}
  Locked(const Locked &) = delete;
  Locked &operator=(const Locked &) = delete;
  ~Locked() {
    if (ok_) [device_ unlockForConfiguration];
  }
  explicit operator bool() const noexcept { return ok_; }

private:
  AVCaptureDevice *device_;
  bool ok_;
};

class MacCamera final : public Base {
public:
  explicit MacCamera(const Options &o) : options_(o), waiting_(std::clamp<std::size_t>(o.buffers, 2, 32)) {}
  ~MacCamera() override {
    {
      const std::scoped_lock lock(here_->mutex); // waits for a notification that is being handled
      here_->camera = nullptr;
    }
    stop();
    starter_.shutdown();
    @autoreleasepool {
      if (session_ != nil) [session_ stopRunning];
      [output_ setSampleBufferDelegate:nil queue:nil];
      if (queue_ != nil) dispatch_sync(queue_, ^{
        receiver_.picture = nullptr;
        receiver_.lost = nullptr;
      });
      if (unplugged_ != nil) [NSNotificationCenter.defaultCenter removeObserver:unplugged_];
    }
  }

  Result<void> open(AVCaptureDevice *device) {
    device_ = device;
    name_ = device.localizedName.UTF8String;
    choose();
    NSError *error = nil;
    AVCaptureDeviceInput *input = [AVCaptureDeviceInput deviceInputWithDevice:device error:&error];
    if (input == nil) return failed(error.code == AVErrorApplicationIsNotAuthorizedToUseDevice ? std::errc::permission_denied : std::errc::no_such_device);
    session_ = [AVCaptureSession new];
    output_ = [AVCaptureVideoDataOutput new];
    output_.alwaysDiscardsLateVideoFrames = YES;
    const OSType code = code_of(options_.pixels.value_or(Pixels::Nv12), false);
    if (code == 0) return failed(std::errc::not_supported);
    output_.videoSettings = @{(id)kCVPixelBufferPixelFormatTypeKey : @(code)};
    if (![session_ canAddInput:input] || ![session_ canAddOutput:output_]) return failed(std::errc::device_or_resource_busy);
    [session_ beginConfiguration];
    [session_ addInput:input];
    [session_ addOutput:output_];
    [session_ commitConfiguration];
    receiver_ = [QbuemVideoReceiver new];
    receiver_.picture = &on_picture_;
    receiver_.lost = &on_lost_;
    queue_ = dispatch_queue_create("qbuem.video.camera", dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INTERACTIVE, 0));
    [output_ setSampleBufferDelegate:receiver_ queue:queue_];
    here_->camera = this;
    const auto here = here_;
    unplugged_ = [NSNotificationCenter.defaultCenter addObserverForName:AVCaptureDeviceWasDisconnectedNotification
                                                                 object:device
                                                                  queue:nil
                                                             usingBlock:^(NSNotification *) {
                                                               const std::scoped_lock lock(here->mutex);
                                                               if (here->camera == nullptr) return;
                                                               (void)here->camera->fail(std::make_error_code(std::errc::no_such_device));
                                                               here->camera->waiting_.close();
                                                             }];
    add_controls();
    return {};
  }

  [[nodiscard]] std::string name() const override { return name_; }
  [[nodiscard]] Format format() const override { return format_; }
  [[nodiscard]] double fps() const noexcept override { return fps_.load(std::memory_order_relaxed); }
  Controls &controls() override { return controls_; }

  Result<void> start() override {
    const std::scoped_lock lock(switch_);
    if (stopped_.load()) return failed(std::errc::operation_canceled);
    if (on_) return {};
    @autoreleasepool {
      if ([AVCaptureDevice authorizationStatusForMediaType:AVMediaTypeVideo] == AVAuthorizationStatusNotDetermined) {
        dispatch_semaphore_t answered = dispatch_semaphore_create(0);
        [AVCaptureDevice requestAccessForMediaType:AVMediaTypeVideo
                                 completionHandler:^(BOOL) {
                                   dispatch_semaphore_signal(answered);
                                 }];
        // Whoever is asked may take any time, or not be there.
        while (dispatch_semaphore_wait(answered, dispatch_time(DISPATCH_TIME_NOW, 50 * NSEC_PER_MSEC)) != 0)
          if (stopped_.load()) return failed(std::errc::operation_canceled);
      }
      if ([AVCaptureDevice authorizationStatusForMediaType:AVMediaTypeVideo] != AVAuthorizationStatusAuthorized) return failed(std::errc::permission_denied);
      // A session changes the format of the camera when it starts, unless it is locked meanwhile.
      const Locked locked(device_);
      if (wanted_ != nil && locked) {
        device_.activeFormat = wanted_;
        if (options_.fps > 0) set_rate(options_.fps);
      }
      [session_ startRunning];
      if (!session_.running) return failed(std::errc::io_error);
      const double each = CMTimeGetSeconds(device_.activeVideoMinFrameDuration);
      if (std::isfinite(each) && each > 0) fps_.store(1 / each, std::memory_order_relaxed);
    }
    on_ = true;
    return {};
  }

  Step<std::optional<Frame>> next() override { return wait(); }
  void stop() noexcept override {
    stopped_.store(true);
    waiting_.close();
  }

private:
  using Item = std::optional<Frame>;
  /// For the notification, which comes in any thread, also while the camera is destroyed.
  struct Here {
    std::mutex mutex;
    MacCamera *camera = nullptr;
  };

  /// The format of the camera that is nearest to the wishes.
  void choose() {
    double best = 0;
    for (AVCaptureDeviceFormat *f in device_.formats) {
      const CMVideoDimensions d = CMVideoFormatDescriptionGetDimensions(f.formatDescription);
      if (options_.width == 0 && options_.height == 0 && options_.fps <= 0) break;
      const double w = options_.width != 0 ? options_.width : d.width;
      const double h = options_.height != 0 ? options_.height : d.height;
      double off = std::abs(d.width - w) + std::abs(d.height - h);
      if (d.width < w || d.height < h) off *= 2; // rather too large
      if (options_.fps > 0) {
        double fastest = 0;
        for (AVFrameRateRange *r in f.videoSupportedFrameRateRanges) fastest = std::max(fastest, r.maxFrameRate);
        if (fastest + 0.5 < options_.fps) off += 10'000;
      }
      if (wanted_ == nil || off < best) {
        wanted_ = f;
        best = off;
      }
    }
    const CMVideoDimensions d = CMVideoFormatDescriptionGetDimensions((wanted_ != nil ? wanted_ : device_.activeFormat).formatDescription);
    format_ = {.width = static_cast<uint32_t>(d.width), .height = static_cast<uint32_t>(d.height), .pixels = options_.pixels.value_or(Pixels::Nv12)};
  }

  /// The nearest that it can do: others throw an exception. The camera is locked.
  void set_rate(double fps) {
    AVFrameRateRange *best = nil;
    double off = 0;
    for (AVFrameRateRange *r in device_.activeFormat.videoSupportedFrameRateRanges) {
      const double d = std::max({r.minFrameRate - fps, fps - r.maxFrameRate, 0.0});
      if (best != nil && d >= off) continue;
      best = r;
      off = d;
    }
    if (best == nil) return;
    const CMTime t = fps >= best.maxFrameRate ? best.minFrameDuration : fps <= best.minFrameRate ? best.maxFrameDuration : CMTimeMakeWithSeconds(1 / fps, 1'000'000);
    device_.activeVideoMinFrameDuration = t;
    device_.activeVideoMaxFrameDuration = t;
  }

  /// These are all that macOS lets a program do with a camera.
  void add_controls() {
    AVCaptureDevice *d = device_;
    const auto mode = [&](const char *name, std::vector<std::pair<NSInteger, std::string>> modes, BOOL (^supported)(NSInteger), NSInteger (^get)(),
                          void (^set)(NSInteger)) {
      std::erase_if(modes, [&](const auto &m) { return !supported(m.first); });
      if (modes.size() < 2) return;
      Control c{.name = name, .kind = Control::Kind::Choice};
      std::vector<NSInteger> values;
      for (const auto &[value, text] : modes) {
        if (value == get()) c.preset = static_cast<double>(values.size());
        values.push_back(value);
        c.choices.push_back(text);
      }
      controls_.add(
          std::move(c),
          [get, values]() -> Result<double> {
            const auto it = std::ranges::find(values, get());
            if (it == values.end()) return failed(std::errc::io_error);
            return static_cast<double>(it - values.begin());
          },
          [d, set, values](double v) -> Result<void> {
            const Locked locked(d);
            if (!locked) return failed(std::errc::device_or_resource_busy);
            set(values[static_cast<std::size_t>(v)]);
            return {};
          });
    };
    mode("exposure", {{AVCaptureExposureModeLocked, "locked"}, {AVCaptureExposureModeAutoExpose, "once"}, {AVCaptureExposureModeContinuousAutoExposure, "automatic"}},
         ^BOOL(NSInteger m) { return [d isExposureModeSupported:static_cast<AVCaptureExposureMode>(m)]; }, ^NSInteger { return d.exposureMode; },
         ^(NSInteger m) { d.exposureMode = static_cast<AVCaptureExposureMode>(m); });
    mode("focus", {{AVCaptureFocusModeLocked, "locked"}, {AVCaptureFocusModeAutoFocus, "once"}, {AVCaptureFocusModeContinuousAutoFocus, "automatic"}},
         ^BOOL(NSInteger m) { return [d isFocusModeSupported:static_cast<AVCaptureFocusMode>(m)]; }, ^NSInteger { return d.focusMode; },
         ^(NSInteger m) { d.focusMode = static_cast<AVCaptureFocusMode>(m); });
    mode("white_balance",
         {{AVCaptureWhiteBalanceModeLocked, "locked"}, {AVCaptureWhiteBalanceModeAutoWhiteBalance, "once"}, {AVCaptureWhiteBalanceModeContinuousAutoWhiteBalance, "automatic"}},
         ^BOOL(NSInteger m) { return [d isWhiteBalanceModeSupported:static_cast<AVCaptureWhiteBalanceMode>(m)]; }, ^NSInteger { return d.whiteBalanceMode; },
         ^(NSInteger m) { d.whiteBalanceMode = static_cast<AVCaptureWhiteBalanceMode>(m); });
  }

  /// In the queue of the camera.
  void take(CMSampleBufferRef sample) {
    Frame f = frame_of(CMSampleBufferGetImageBuffer(sample));
    if (!f) return drop();
    f.number = number_++;
    f.taken = Frame::Clock::now();
    const double age = CMTimeGetSeconds(CMTimeSubtract(CMClockGetTime(CMClockGetHostTimeClock()), CMSampleBufferGetPresentationTimeStamp(sample)));
    if (std::isfinite(age) && age > 0 && age < 10) f.taken -= std::chrono::duration_cast<Frame::Clock::duration>(std::chrono::duration<double>(age));
    // The camera has only so many of them: do not keep old ones.
    if (options_.newest)
      while (waiting_.try_recv()) drop();
    if (!waiting_.try_send(std::move(f))) drop();
  }

  Task<Item> wait() {
    if (!ready_) {
      const auto r = co_await starter_.run([this] { return start(); });
      if (!r) {
        if (!stopped_.load()) (void)fail(r.error());
        co_return std::nullopt;
      }
      ready_ = true;
    }
    Patience patience(options_.stall);
    auto f = co_await with_timeout(waiting_.recv(), patience.quarter());
    while (!f && f.error() == std::errc::timed_out && !stopped_.load() && patience.goes_on()) f = co_await with_timeout(waiting_.recv(), patience.quarter());
    if (stopped_.load()) co_return std::nullopt;
    if (!f) {
      waiting_.close();
      co_return fail(f.error());
    }
    if (!*f) co_return std::nullopt;
    co_return count(std::move(**f));
  }

  Options options_;
  std::string name_;
  Format format_{};
  std::atomic<double> fps_{0};
  AsyncChannel<Frame> waiting_;
  AVCaptureDevice *device_ = nil;
  AVCaptureDeviceFormat *wanted_ = nil;
  AVCaptureSession *session_ = nil;
  AVCaptureVideoDataOutput *output_ = nil;
  QbuemVideoReceiver *receiver_ = nil;
  dispatch_queue_t queue_ = nil;
  id unplugged_ = nil;
  const std::shared_ptr<Here> here_ = std::make_shared<Here>();
  std::function<void(CMSampleBufferRef)> on_picture_ = [this](CMSampleBufferRef s) { take(s); };
  std::function<void()> on_lost_ = [this] { drop(); };
  uint64_t number_ = 0;
  ControlSet controls_;
  std::mutex switch_;
  bool on_ = false; ///< By switch_.
  std::atomic<bool> stopped_{false};
  bool ready_ = false; ///< Of the reader.
  OffloadPool starter_{1};
};

} // namespace

std::vector<Device> list_cameras() {
  std::vector<Device> all;
  @autoreleasepool {
    for (AVCaptureDevice *d in all_devices()) all.push_back({.what = "camera:" + std::to_string(all.size()), .name = d.localizedName.UTF8String});
  }
  return all;
}

namespace {

/// By its number, or how its name begins. Nil if there is none.
AVCaptureDevice *find(std::string_view which) {
  std::size_t n = 0;
  const auto number = std::from_chars(which.data(), which.data() + which.size(), n);
  const bool counted = which.empty() || (number.ec == std::errc() && number.ptr == which.data() + which.size());
  std::size_t i = 0;
  for (AVCaptureDevice *d in all_devices())
    if (counted ? i++ == n : std::string_view(d.localizedName.UTF8String).starts_with(which)) return d;
  return nil;
}

/// What the camera sends. What has no name here, and compressed pictures, the system turns into Nv12.
Pixels pixels_from(OSType code) noexcept {
  for (const Pixels p : {Pixels::Nv12, Pixels::I420, Pixels::Yuyv, Pixels::Bgra, Pixels::Rgb})
    if (code == code_of(p, false) || code == code_of(p, true)) return p;
  return Pixels::Nv12;
}

} // namespace

Result<SourcePtr> open_camera(std::string_view which, const Options &options) {
  @autoreleasepool {
    AVCaptureDevice *d = find(which);
    if (d == nil) return failed(std::errc::no_such_device);
    auto camera = std::make_shared<MacCamera>(options);
    if (const auto r = camera->open(d); !r) return std::unexpected(r.error());
    return camera;
  }
}

Result<std::vector<Mode>> camera_modes(std::string_view which) {
  @autoreleasepool {
    AVCaptureDevice *d = find(which);
    if (d == nil) return failed(std::errc::no_such_device);
    std::vector<Mode> all;
    for (AVCaptureDeviceFormat *f in d.formats) {
      const CMVideoDimensions size = CMVideoFormatDescriptionGetDimensions(f.formatDescription);
      if (size.width <= 0 || size.height <= 0) continue;
      const Format format{.width = static_cast<uint32_t>(size.width),
                          .height = static_cast<uint32_t>(size.height),
                          .pixels = pixels_from(CMFormatDescriptionGetMediaSubType(f.formatDescription))};
      if (!format.valid()) continue;
      Mode &m = mode_of(all, format);
      for (AVFrameRateRange *r in f.videoSupportedFrameRateRanges) add_rates(m, r.minFrameRate, r.maxFrameRate);
    }
    sort_modes(all);
    return all;
  }
}

} // namespace qbuem::video::detail
