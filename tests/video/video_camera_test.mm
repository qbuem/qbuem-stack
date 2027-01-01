// The cameras of a Mac, with devices and a session of the test in the place of those of the system: no camera is
// switched on, and nobody is asked. What is replaced are the few class methods by which one gets them.

#include "test.hpp"

#include <qbuem/core/dispatcher.hpp>
#include <qbuem/video/source.hpp>

#import <AVFoundation/AVFoundation.h>
#import <objc/runtime.h>

#include <functional>
#include <thread>

using namespace qbuem;
using namespace std::chrono_literals;
using video::Pixels;

// NOLINTBEGIN(readability-identifier-naming)

@interface FakeRange : NSObject
@property double minFrameRate;
@property double maxFrameRate;
@end
@implementation FakeRange
- (CMTime)minFrameDuration {
  return CMTimeMakeWithSeconds(1 / self.maxFrameRate, 1'000'000);
}
- (CMTime)maxFrameDuration {
  return CMTimeMakeWithSeconds(1 / self.minFrameRate, 1'000'000);
}
@end

@interface FakeFormat : NSObject
@property NSArray *videoSupportedFrameRateRanges;
@end
@implementation FakeFormat {
  CMVideoFormatDescriptionRef _about;
}
- (instancetype)initWithWidth:(int)w height:(int)h slowest:(double)slowest fastest:(double)fastest {
  return [self initWithKind:kCVPixelFormatType_422YpCbCr8 width:w height:h rates:@[ @[ @(slowest), @(fastest) ] ]];
}
- (instancetype)initWithKind:(OSType)kind width:(int)w height:(int)h rates:(NSArray<NSArray<NSNumber *> *> *)rates {
  self = [super init];
  CMVideoFormatDescriptionCreate(nullptr, kind, w, h, nullptr, &_about);
  NSMutableArray *all = [NSMutableArray new];
  for (NSArray<NSNumber *> *each in rates) {
    FakeRange *r = [FakeRange new];
    r.minFrameRate = each[0].doubleValue;
    r.maxFrameRate = each[1].doubleValue;
    [all addObject:r];
  }
  self.videoSupportedFrameRateRanges = all;
  return self;
}
- (void)dealloc {
  CFRelease(_about);
}
- (CMFormatDescriptionRef)formatDescription {
  return _about;
}
@end

@interface FakeDevice : NSObject
@property NSString *localizedName;
@property NSArray *formats;
@property id activeFormat;
@property CMTime activeVideoMinFrameDuration;
@property CMTime activeVideoMaxFrameDuration;
@property NSInteger exposureMode;
@property NSInteger focusMode;
@property NSInteger whiteBalanceMode;
@property BOOL busy;
@property int locks;
@end
@implementation FakeDevice
- (BOOL)lockForConfiguration:(NSError **)error {
  if (self.busy) return NO;
  ++self.locks;
  return YES;
}
- (void)unlockForConfiguration {
  --self.locks;
}
- (BOOL)isExposureModeSupported:(NSInteger)m {
  return m != AVCaptureExposureModeAutoExpose;
}
- (BOOL)isFocusModeSupported:(NSInteger)m {
  return YES;
}
- (BOOL)isWhiteBalanceModeSupported:(NSInteger)m {
  return m == AVCaptureWhiteBalanceModeLocked; // one is no choice
}
@end

@interface FakeOutput : NSObject
@property BOOL alwaysDiscardsLateVideoFrames;
@property NSDictionary *videoSettings;
@property id<AVCaptureVideoDataOutputSampleBufferDelegate> delegate;
@property dispatch_queue_t queue;
@end
@implementation FakeOutput
- (void)setSampleBufferDelegate:(id)delegate queue:(dispatch_queue_t)queue {
  self.delegate = delegate;
  if (queue != nil) self.queue = queue;
}
@end

@interface FakeSession : NSObject
@property(getter=isRunning) BOOL running;
@end

namespace {

/// What the system would say.
struct World {
  NSMutableArray *devices = [NSMutableArray new];
  AVAuthorizationStatus status = AVAuthorizationStatusAuthorized;
  std::function<void(void (^)(BOOL))> asked;
  NSInteger no_input = 0; ///< The error, if there is one.
  bool taken = false;
  bool does_not_run = false;
  FakeOutput *output = nil;
  FakeSession *session = nil;
};
World *world = nullptr;
id nobody = nil; // where the system never gives nothing, but the receiver does not care
CMSampleBufferRef no_sample = nullptr;

} // namespace

@implementation FakeSession
- (BOOL)canAddInput:(id)input {
  return !world->taken;
}
- (BOOL)canAddOutput:(id)output {
  return YES;
}
- (void)beginConfiguration {
}
- (void)commitConfiguration {
}
- (void)addInput:(id)input {
}
- (void)addOutput:(id)output {
}
- (void)startRunning {
  self.running = !world->does_not_run;
}
- (void)stopRunning {
  self.running = NO;
}
@end

@interface FakeDiscovery : NSObject
@property NSArray *devices;
@end
@implementation FakeDiscovery
@end

// NOLINTEND(readability-identifier-naming)

namespace {

/// Another class method, for the rest of the program.
void replace(Class c, SEL what, id block) {
  Method m = class_getClassMethod(c, what);
  Class meta = object_getClass(c);
  IMP f = imp_implementationWithBlock(block);
  if (!class_addMethod(meta, what, f, method_getTypeEncoding(m))) method_setImplementation(m, f);
}

class Mac {
public:
  Mac() {
    world = &w;
    static std::once_flag once;
    std::call_once(once, [] {
      replace(AVCaptureDeviceDiscoverySession.class, @selector(discoverySessionWithDeviceTypes:mediaType:position:), ^id(id, NSArray *, NSString *, NSInteger) {
        FakeDiscovery *d = [FakeDiscovery new];
        d.devices = [world->devices copy];
        return d;
      });
      replace(AVCaptureDevice.class, @selector(authorizationStatusForMediaType:), ^NSInteger(id, NSString *) { return world->status; });
      replace(AVCaptureDevice.class, @selector(requestAccessForMediaType:completionHandler:), ^(id, NSString *, void (^answer)(BOOL)) { world->asked(answer); });
      replace(AVCaptureDeviceInput.class, @selector(deviceInputWithDevice:error:), ^id(id, id, NSError *__autoreleasing *error) {
        if (world->no_input == 0) return [NSObject new];
        *error = [NSError errorWithDomain:AVFoundationErrorDomain code:world->no_input userInfo:nil];
        return nil;
      });
      replace(AVCaptureSession.class, @selector(new), ^id(id) __attribute__((ns_returns_retained)) {
        world->session = [FakeSession new];
        return world->session;
      });
      replace(AVCaptureVideoDataOutput.class, @selector(new), ^id(id) __attribute__((ns_returns_retained)) {
        world->output = [FakeOutput new];
        return world->output;
      });
    });
    add(@"Desk");
    add(@"Front door");
  }
  Mac(const Mac &) = delete;
  Mac &operator=(const Mac &) = delete;
  ~Mac() { world = nullptr; }

  FakeDevice *add(NSString *name) {
    FakeDevice *d = [FakeDevice new];
    d.localizedName = name;
    d.formats = @[
      [[FakeFormat alloc] initWithWidth:640 height:480 slowest:5 fastest:120],
      [[FakeFormat alloc] initWithWidth:1920 height:1080 slowest:5 fastest:30],
      [[FakeFormat alloc] initWithWidth:1280 height:720 slowest:15 fastest:60],
    ];
    d.activeFormat = d.formats[1];
    d.exposureMode = AVCaptureExposureModeContinuousAutoExposure;
    d.focusMode = AVCaptureFocusModeLocked;
    [w.devices addObject:d];
    return d;
  }
  [[nodiscard]] FakeDevice *device(NSUInteger i) const { return w.devices[i]; }

  /// The camera has taken a picture. `ago`: before now, in seconds.
  static void produce(uint8_t value, OSType kind = kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, double ago = 0.5) {
    FakeOutput *o = world->output;
    dispatch_sync(o.queue, ^{
      CVPixelBufferRef pixels = nullptr;
      CVPixelBufferCreate(nullptr, 64, 48, kind, nullptr, &pixels);
      CVPixelBufferLockBaseAddress(pixels, 0);
      if (CVPixelBufferIsPlanar(pixels)) std::memset(CVPixelBufferGetBaseAddressOfPlane(pixels, 0), value, CVPixelBufferGetBytesPerRowOfPlane(pixels, 0) * 48);
      CVPixelBufferUnlockBaseAddress(pixels, 0);
      CMVideoFormatDescriptionRef about = nullptr;
      CMVideoFormatDescriptionCreateForImageBuffer(nullptr, pixels, &about);
      const CMSampleTimingInfo time{.duration = kCMTimeInvalid,
                                    .presentationTimeStamp = CMTimeSubtract(CMClockGetTime(CMClockGetHostTimeClock()), CMTimeMakeWithSeconds(ago, 1'000'000)),
                                    .decodeTimeStamp = kCMTimeInvalid};
      CMSampleBufferRef sample = nullptr;
      CMSampleBufferCreateReadyWithImageBuffer(nullptr, pixels, about, &time, &sample);
      [o.delegate captureOutput:(AVCaptureOutput *)o didOutputSampleBuffer:sample fromConnection:nobody];
      CFRelease(sample);
      CFRelease(about);
      CVPixelBufferRelease(pixels);
    });
  }
  static void lose() {
    FakeOutput *o = world->output;
    dispatch_sync(o.queue, ^{
      [o.delegate captureOutput:(AVCaptureOutput *)o didDropSampleBuffer:no_sample fromConnection:nobody];
    });
  }

  World w;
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

} // namespace

TEST(VideoCamera, IsFoundByNumberAndName) {
  const Mac mac;
  const auto all = video::cameras();
  ASSERT_EQ(all.size(), 2U);
  EXPECT_EQ(all[1].what, "camera:1");
  EXPECT_EQ(all[1].name, "Front door");
  EXPECT_EQ((*video::open("camera:"))->name(), "Desk");
  EXPECT_EQ((*video::open("camera:1"))->name(), "Front door");
  EXPECT_EQ((*video::open("camera:Front"))->name(), "Front door");
  EXPECT_EQ(video::open("camera:2").error(), std::errc::no_such_device);
  EXPECT_EQ(video::open("camera:Back").error(), std::errc::no_such_device);
}

TEST(VideoCamera, TakesTheNearestFormat) {
  Mac mac;
  const auto size = [](const video::Options &o) {
    const auto f = (*video::open("camera:", o))->format();
    return std::pair(f.width, f.height);
  };
  EXPECT_EQ(size({}), std::pair(1920U, 1080U)) << "what it has now";
  EXPECT_EQ(size({.width = 1000}), std::pair(1280U, 720U)) << "rather too large";
  EXPECT_EQ(size({.height = 480}), std::pair(640U, 480U));
  EXPECT_EQ(size({.width = 1920, .height = 1080, .fps = 60}), std::pair(1280U, 720U)) << "fast enough comes first";
  EXPECT_EQ((*video::open("camera:", {.pixels = Pixels::Bgra}))->format().pixels, Pixels::Bgra);
}

TEST(VideoCamera, IsSetWhenItStarts) {
  Mac mac;
  FakeDevice *d = mac.device(0);
  const auto each = [&](double fps) {
    const auto s = *video::open("camera:", {.width = 1280, .height = 720, .fps = fps});
    d.activeVideoMinFrameDuration = kCMTimeInvalid;
    EXPECT_TRUE(s->start());
    EXPECT_TRUE(s->start()) << "once more is nothing";
    EXPECT_EQ(d.activeFormat, d.formats[2]);
    EXPECT_NEAR(s->fps() * CMTimeGetSeconds(d.activeVideoMinFrameDuration), 1, 1e-4) << "says what it has done";
    return CMTimeGetSeconds(d.activeVideoMinFrameDuration);
  };
  EXPECT_NEAR(each(60), 1 / 60., 1e-5);
  EXPECT_NEAR(each(15), 1 / 15., 1e-5);
  EXPECT_NEAR(each(25), 1 / 25., 1e-5);
  EXPECT_NEAR(each(200), 1 / 60., 1e-5) << "the nearest";
  EXPECT_NEAR(each(10), 1 / 15., 1e-5);
  EXPECT_EQ(d.locks, 0);
}

TEST(VideoCamera, TakesTheNearestOfSeveralRates) { // as USB cameras have them
  Mac mac;
  FakeDevice *d = mac.device(0);
  const auto each = [&](NSArray *rates, double fps) {
    d.formats = @[ [[FakeFormat alloc] initWithKind:kCVPixelFormatType_422YpCbCr8 width:640 height:480 rates:rates] ];
    d.activeVideoMinFrameDuration = kCMTimeInvalid;
    const auto s = *video::open("camera:", {.width = 640, .height = 480, .fps = fps});
    EXPECT_EQ(s->fps(), 0) << "not known before it starts";
    EXPECT_TRUE(s->start());
    return s->fps();
  };
  NSArray *three = @[ @[ @30, @30 ], @[ @15, @15 ], @[ @5, @5 ] ];
  EXPECT_NEAR(each(three, 14), 15, 0.01);
  EXPECT_NEAR(each(three, 1), 5, 0.01);
  EXPECT_NEAR(each(three, 100), 30, 0.01);
  EXPECT_EQ(each(@[], 30), 0) << "a camera that says nothing";
}

TEST(VideoCamera, SaysWhatItCanDo) {
  Mac mac;
  const auto of = [&](NSArray *formats) {
    mac.device(1).formats = formats;
    return *video::modes("camera:Front");
  };
  const auto make = [](OSType kind, int w, int h, NSArray *rates) { return [[FakeFormat alloc] initWithKind:kind width:w height:h rates:rates]; };
  const auto all = of(@[
    make(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, 640, 480, @[ @[ @15, @60 ] ]),
    make(kCVPixelFormatType_422YpCbCr8_yuvs, 1080, 1920, @[ @[ @5, @5 ], @[ @30, @30 ], @[ @15, @15 ] ]),
    make(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, 1920, 1080, @[ @[ @15, @30 ] ]),
    make(kCVPixelFormatType_420YpCbCr8BiPlanarFullRange, 1920, 1080, @[ @[ @1, @24 ] ]), // the same for a program
    make(kCMVideoCodecType_JPEG, 1280, 720, @[]),
  ]);
  ASSERT_EQ(all.size(), 4U);
  EXPECT_EQ(all[0].format, (video::Format{1920, 1080, Pixels::Nv12}));
  EXPECT_EQ(std::pair(all[0].min_fps, all[0].max_fps), std::pair(1., 30.));
  EXPECT_TRUE(all[0].rates.empty());
  EXPECT_EQ(all[1].format, (video::Format{1080, 1920, Pixels::Yuyv}));
  EXPECT_EQ(all[1].rates, (std::vector<double>{30, 15, 5}));
  EXPECT_EQ(std::pair(all[1].min_fps, all[1].max_fps), std::pair(5., 30.));
  EXPECT_EQ(all[2].format, (video::Format{1280, 720, Pixels::Nv12})) << "the system takes the compression away";
  EXPECT_EQ(all[2].max_fps, 0) << "it did not say";
  EXPECT_EQ(all[3].format.width, 640U);

  const auto other = of(@[ make(kCVPixelFormatType_422YpCbCr8, 640, 480, @[ @[ @5, @30 ] ]), make(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, 20000, 480, @[]) ]);
  ASSERT_EQ(other.size(), 1U) << "one is too large";
  EXPECT_EQ(other[0].format.pixels, Pixels::Nv12) << "has no name here, and the system makes that of it";
  EXPECT_TRUE(of(@[]).empty());
  EXPECT_EQ(mac.w.session, nil) << "nothing is switched on";

  EXPECT_EQ(video::modes("camera:")->size(), 3U);
  EXPECT_EQ(video::modes("camera:2").error(), std::errc::no_such_device);
  for (const char *no : {"/dev/video0", "pattern:", "clip.mp4", "shm:front", ""}) EXPECT_EQ(video::modes(no).error(), std::errc::not_supported) << no;
}

TEST(VideoCamera, EveryModeCanBeOpened) {
  Mac mac;
  const auto all = *video::modes("camera:");
  ASSERT_EQ(all.size(), 3U);
  for (const auto &m : all)
    for (const double fps : {m.min_fps, m.max_fps, 0.}) {
      const auto s = *video::open("camera:", m.options(fps));
      EXPECT_EQ(s->format(), m.format);
      ASSERT_TRUE(s->start());
      EXPECT_NEAR(s->fps(), fps > 0 ? fps : m.max_fps, 0.01);
    }
}

TEST(VideoCamera, WhatCannotBeOpened) {
  Mac mac;
  mac.w.no_input = AVErrorApplicationIsNotAuthorizedToUseDevice;
  EXPECT_EQ(video::open("camera:").error(), std::errc::permission_denied);
  mac.w.no_input = AVErrorDeviceNotConnected;
  EXPECT_EQ(video::open("camera:").error(), std::errc::no_such_device);
  mac.w.no_input = 0;
  EXPECT_EQ(video::open("camera:", {.pixels = Pixels::Jpeg}).error(), std::errc::not_supported);
  mac.w.taken = true;
  EXPECT_EQ(video::open("camera:").error(), std::errc::device_or_resource_busy);
}

TEST(VideoCamera, WhoIsAskedMayTakeTheirTime) {
  Mac mac;
  mac.w.status = AVAuthorizationStatusDenied;
  EXPECT_EQ((*video::open("camera:"))->start().error(), std::errc::permission_denied);
  mac.w.status = AVAuthorizationStatusNotDetermined;
  mac.w.asked = [&](void (^answer)(BOOL)) {
    mac.w.status = AVAuthorizationStatusAuthorized;
    answer(YES);
  };
  EXPECT_TRUE((*video::open("camera:"))->start());
  // Nobody is there to answer.
  mac.w.status = AVAuthorizationStatusNotDetermined;
  std::atomic<bool> asked{false};
  mac.w.asked = [&](void (^)(BOOL)) { asked = true; };
  const auto s = *video::open("camera:");
  std::thread stopper([&] {
    while (!asked) std::this_thread::sleep_for(1ms);
    s->stop();
  });
  EXPECT_EQ(s->start().error(), std::errc::operation_canceled);
  stopper.join();
  EXPECT_EQ(s->start().error(), std::errc::operation_canceled);
  mac.w.status = AVAuthorizationStatusAuthorized;
  mac.w.does_not_run = true;
  const auto broken = *video::open("camera:");
  in_reactor([&]() -> Task<void> {
    auto none = broken->next();
    EXPECT_FALSE(co_await none);
    EXPECT_EQ(broken->error(), std::errc::io_error);
  });
}

TEST(VideoCamera, PicturesWithoutCopying) {
  const Mac mac;
  for (const bool newest : {true, false}) {
    const auto s = *video::open("camera:", {.buffers = 2, .newest = newest});
    in_reactor([&]() -> Task<void> {
      const auto now = video::Frame::Clock::now();
      for (uint8_t i = 1; i <= 4; ++i) Mac::produce(i);
      Mac::lose();
      Mac::produce(9, kCVPixelFormatType_OneComponent32Float); // nothing that a Frame can be
      auto next = s->next();
      const auto f = co_await next;
      EXPECT_TRUE(f);
      if (!f) co_return;
      EXPECT_EQ(f->plane().row(5)[5], newest ? 4 : 1);
      EXPECT_EQ(f->number, newest ? 3U : 0U);
      EXPECT_NEAR(std::chrono::duration<double>(now - f->taken).count(), 0.5, 0.3) << "when it was taken, not when it came";
      EXPECT_GE(s->stats().dropped, 4U);
      EXPECT_EQ(s->stats().frames, 1U);
    });
  }
}

// Somebody closes a notebook and opens it again. The time limit is over at once then, and the camera has had no time to begin again.
TEST(VideoCamera, TheComputerSleeps) {
  const Mac mac;
  const auto s = *video::open("camera:", {.stall = 400ms});
  in_reactor([&]() -> Task<void> {
    auto waits = [](video::SourcePtr c) -> Task<std::optional<video::Frame>> { co_return co_await c->next(); }(s);
    waits.start();
    co_await sleep(20);
    std::this_thread::sleep_for(900ms); // nothing in this thread has a turn
    co_await sleep(150);
    Mac::produce(7);
    const auto f = co_await waits;
    EXPECT_TRUE(f) << s->error().message();
    if (f) EXPECT_EQ(f->plane().row(5)[5], 7);
    EXPECT_FALSE(co_await s->next()) << "but a camera that is quiet is still found out";
    EXPECT_EQ(s->error(), std::errc::timed_out);
  });
}

TEST(VideoCamera, NothingComes) {
  const Mac mac;
  const auto s = *video::open("camera:", {.stall = 20ms});
  const auto stopped = *video::open("camera:");
  std::thread stopper;
  in_reactor([&]() -> Task<void> {
    auto none = s->next();
    EXPECT_FALSE(co_await none);
    EXPECT_EQ(s->error(), std::errc::timed_out);
    stopper = std::thread([&] {
      std::this_thread::sleep_for(20ms);
      stopped->stop();
    });
    auto end = stopped->next();
    EXPECT_FALSE(co_await end);
    EXPECT_FALSE(stopped->error());
  });
  stopper.join();
  // Before it has begun.
  const auto never = *video::open("camera:");
  never->stop();
  in_reactor([&]() -> Task<void> {
    auto end = never->next();
    EXPECT_FALSE(co_await end);
    EXPECT_FALSE(never->error());
  });
}

TEST(VideoCamera, Unplugged) {
  const Mac mac;
  const auto s = *video::open("camera:1");
  in_reactor([&]() -> Task<void> {
    Mac::produce(1);
    auto first = s->next();
    EXPECT_TRUE(co_await first);
    [NSNotificationCenter.defaultCenter postNotificationName:AVCaptureDeviceWasDisconnectedNotification object:mac.device(0)];
    EXPECT_FALSE(s->error()) << "another one";
    [NSNotificationCenter.defaultCenter postNotificationName:AVCaptureDeviceWasDisconnectedNotification object:mac.device(1)];
    auto second = s->next();
    EXPECT_FALSE(co_await second);
    EXPECT_EQ(s->error(), std::errc::no_such_device);
  });
}

TEST(VideoCamera, Controls) {
  const Mac mac;
  FakeDevice *d = mac.device(0);
  const auto s = *video::open("camera:");
  auto &c = s->controls();
  const auto all = c.list();
  ASSERT_EQ(all.size(), 2U) << "white balance has no choice";
  EXPECT_EQ(all[0].name, "exposure");
  EXPECT_EQ(all[0].choices, (std::vector<std::string>{"locked", "automatic"}));
  EXPECT_EQ(all[1].choices.size(), 3U);
  EXPECT_EQ(c.get("exposure"), 1);
  EXPECT_TRUE(c.set("exposure", 0));
  EXPECT_EQ(d.exposureMode, AVCaptureExposureModeLocked);
  EXPECT_TRUE(c.set("focus", 2));
  EXPECT_EQ(d.focusMode, AVCaptureFocusModeContinuousAutoFocus);
  EXPECT_EQ(c.get("focus"), 2);
  d.exposureMode = AVCaptureExposureModeCustom; // by another program
  EXPECT_EQ(c.get("exposure").error(), std::errc::io_error);
  d.busy = YES;
  EXPECT_EQ(c.set("exposure", 1).error(), std::errc::device_or_resource_busy);
}
