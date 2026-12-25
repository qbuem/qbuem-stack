// Files that macOS decodes. The file is made here, so that nothing has to be shipped.

#include <qbuem/core/dispatcher.hpp>
#include <qbuem/video/filter.hpp>
#include <qbuem/video/testing.hpp>

#include <gtest/gtest.h>

#import <AVFoundation/AVFoundation.h>

#include <filesystem>
#include <unistd.h>

using namespace qbuem;
using video::Format;
using video::Pixels;

namespace {

/// Test pictures as H.264. False if this machine cannot do it.
bool make_movie(const std::string &path, int frames, uint32_t w, uint32_t h) {
  std::filesystem::remove(path);
  @autoreleasepool {
    NSURL *url = [NSURL fileURLWithPath:@(path.c_str())];
    AVAssetWriter *writer = [AVAssetWriter assetWriterWithURL:url fileType:AVFileTypeMPEG4 error:nil];
    AVAssetWriterInput *input = [AVAssetWriterInput
        assetWriterInputWithMediaType:AVMediaTypeVideo
                       outputSettings:@{AVVideoCodecKey : AVVideoCodecTypeH264, AVVideoWidthKey : @(w), AVVideoHeightKey : @(h)}];
    AVAssetWriterInputPixelBufferAdaptor *adaptor =
        [AVAssetWriterInputPixelBufferAdaptor assetWriterInputPixelBufferAdaptorWithAssetWriterInput:input sourcePixelBufferAttributes:nil];
    [writer addInput:input];
    if (![writer startWriting]) return false;
    [writer startSessionAtSourceTime:kCMTimeZero];
    for (int i = 0; i < frames; ++i) {
      while (!input.readyForMoreMediaData) {
        if (writer.status != AVAssetWriterStatusWriting) return false;
        ::usleep(1000);
      }
      CVPixelBufferRef pixels = nullptr;
      CVPixelBufferCreate(nullptr, w, h, kCVPixelFormatType_32BGRA, nullptr, &pixels);
      CVPixelBufferLockBaseAddress(pixels, 0);
      video::Frame f = video::picture({.width = w, .height = h, .pixels = Pixels::Bgra});
      video::draw_pattern(f, static_cast<uint64_t>(i));
      for (uint32_t y = 0; y < h; ++y)
        std::memcpy(static_cast<uint8_t *>(CVPixelBufferGetBaseAddress(pixels)) + y * CVPixelBufferGetBytesPerRow(pixels), f.plane().row(y), std::size_t{4} * w);
      CVPixelBufferUnlockBaseAddress(pixels, 0);
      const BOOL ok = [adaptor appendPixelBuffer:pixels withPresentationTime:CMTimeMake(i, 25)];
      CVPixelBufferRelease(pixels);
      if (!ok) return false;
    }
    [input markAsFinished];
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    [writer finishWritingWithCompletionHandler:^{
      dispatch_semaphore_signal(done);
    }];
    dispatch_semaphore_wait(done, DISPATCH_TIME_FOREVER);
    return writer.status == AVAssetWriterStatusCompleted;
  }
}

template <typename F>
void in_reactor(F test) {
  Dispatcher d(1);
  d.spawn([](F &f, Dispatcher &disp) -> Task<void> {
    co_await f();
    disp.stop();
  }(test, d));
  d.run();
}

} // namespace

TEST(VideoMovie, EveryPictureInOrder) {
  const std::string path = (std::filesystem::temp_directory_path() / ("qbuem_movie_" + std::to_string(::getpid()) + ".mp4")).string();
  if (!make_movie(path, 40, 320, 240)) GTEST_SKIP() << "no encoder here";
  for (const Pixels p : {Pixels::Nv12, Pixels::Bgra}) {
    const auto s = video::open(path, {.pixels = p, .real_time = false, .loop = true});
    ASSERT_TRUE(s) << s.error().message();
    EXPECT_EQ((*s)->format(), (Format{320, 240, p}));
    in_reactor([&]() -> Task<void> {
      std::vector<video::Frame> kept;
      for (uint64_t i = 0; i < 100; ++i) { // two and a half times
        auto next = (*s)->next();
        auto f = co_await next;
        EXPECT_TRUE(f);
        if (!f) co_return;
        EXPECT_EQ(f->number, i);
        const auto r = video::pattern_square(f->format(), i % 40);
        const std::size_t each = p == Pixels::Bgra ? 4 : 1;
        EXPECT_GT(f->plane().row(r.y + r.height / 2)[(r.x + r.width / 2) * each], 200) << i;
        EXPECT_LT(f->plane().row((r.y + 120) % 240)[((r.x + 160) % 320) * each], 170) << i;
        if (i < 5) kept.push_back(std::move(*f));
      }
      EXPECT_TRUE((*s)->controls().set("loop", 0));
      int rest = 0;
      for (;; ++rest) {
        auto next = (*s)->next();
        const auto f = co_await next;
        if (!f) break;
      }
      EXPECT_EQ(rest, 20);
      EXPECT_FALSE((*s)->error());
    });
  }
  std::filesystem::remove(path);
}

TEST(VideoMovie, NotAMovie) {
  EXPECT_EQ(video::open("/nowhere/x.mp4").error(), std::errc::no_such_file_or_directory);
  const std::string path = (std::filesystem::temp_directory_path() / ("qbuem_not_" + std::to_string(::getpid()) + ".mov")).string();
  std::FILE *f = std::fopen(path.c_str(), "w");
  std::fputs("not a movie at all", f);
  std::fclose(f);
  EXPECT_FALSE(video::open(path));
  EXPECT_FALSE(video::open(path, {.pixels = Pixels::Jpeg}));
  std::filesystem::remove(path);
}
