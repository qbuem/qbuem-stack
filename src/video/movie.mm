// Files that macOS can decode, with its hardware where there is some.

#include "pixel_buffer.hpp"

#import <AVFoundation/AVFoundation.h>

#include <algorithm>

namespace qbuem::video::detail {

namespace {

struct Held final : Buffer {
  CVPixelBufferRef pixels;
  explicit Held(CVPixelBufferRef p) noexcept : pixels(p) {}
  void release() noexcept override {
    CVPixelBufferUnlockBaseAddress(pixels, 0);
    CVPixelBufferRelease(pixels);
    delete this;
  }
};

} // namespace

OSType code_of(Pixels p, bool full_range) noexcept {
  switch (p) {
  case Pixels::Nv12: return full_range ? kCVPixelFormatType_420YpCbCr8BiPlanarFullRange : kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
  case Pixels::I420: return full_range ? kCVPixelFormatType_420YpCbCr8PlanarFullRange : kCVPixelFormatType_420YpCbCr8Planar;
  case Pixels::Yuyv: return full_range ? kCVPixelFormatType_422YpCbCr8FullRange : kCVPixelFormatType_422YpCbCr8_yuvs;
  case Pixels::Bgra: return kCVPixelFormatType_32BGRA;
  case Pixels::Rgb: return kCVPixelFormatType_24RGB;
  default: return 0;
  }
}

Frame frame_of(CVPixelBufferRef pixels) noexcept {
  if (pixels == nullptr) return {};
  const OSType code = CVPixelBufferGetPixelFormatType(pixels);
  Format f{.width = static_cast<uint32_t>(CVPixelBufferGetWidth(pixels)), .height = static_cast<uint32_t>(CVPixelBufferGetHeight(pixels))};
  bool full = false;
  bool known = false;
  for (const Pixels p : {Pixels::Nv12, Pixels::I420, Pixels::Yuyv, Pixels::Bgra, Pixels::Rgb})
    for (const bool range : {false, true})
      if (!known && code_of(p, range) == code) {
        f.pixels = p;
        full = range;
        known = true;
      }
  if (!known || !f.valid() || CVPixelBufferLockBaseAddress(pixels, 0) != kCVReturnSuccess) return {};
  auto planes = planes_at(nullptr, f);
  if (CVPixelBufferIsPlanar(pixels)) {
    for (std::size_t i = 0; i < static_cast<std::size_t>(f.planes()); ++i) {
      planes[i].data = static_cast<uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(pixels, i));
      planes[i].stride = CVPixelBufferGetBytesPerRowOfPlane(pixels, i);
    }
  } else {
    planes[0].data = static_cast<uint8_t *>(CVPixelBufferGetBaseAddress(pixels));
    planes[0].stride = CVPixelBufferGetBytesPerRow(pixels);
  }
  auto *held = new (std::nothrow) Held(CVPixelBufferRetain(pixels));
  if (held == nullptr) {
    CVPixelBufferUnlockBaseAddress(pixels, 0);
    CVPixelBufferRelease(pixels);
    return {};
  }
  Frame frame(*held, f, planes);
  frame.full_range = full;
  return frame;
}

namespace {

std::error_code code_from(NSError *e, std::errc otherwise) {
  if (e == nil) return std::make_error_code(otherwise);
  if (NSError *inner = e.userInfo[NSUnderlyingErrorKey]; inner != nil && [inner.domain isEqualToString:NSPOSIXErrorDomain])
    return {static_cast<int>(inner.code), std::system_category()};
  if ([e.domain isEqualToString:NSCocoaErrorDomain] && (e.code == NSFileReadNoSuchFileError || e.code == NSFileNoSuchFileError))
    return std::make_error_code(std::errc::no_such_file_or_directory);
  return std::make_error_code(otherwise);
}

class MovieReader final : public Reader {
public:
  Result<void> open(const std::string &path, const Options &o) {
    @autoreleasepool {
      NSString *name = [NSString stringWithUTF8String:path.c_str()];
      if (name == nil || ![NSFileManager.defaultManager isReadableFileAtPath:name]) return failed(std::errc::no_such_file_or_directory);
      asset_ = [AVURLAsset assetWithURL:[NSURL fileURLWithPath:name]];
      __block AVAssetTrack *track = nil;
      __block NSError *error = nil;
      dispatch_semaphore_t done = dispatch_semaphore_create(0);
      [asset_ loadTracksWithMediaType:AVMediaTypeVideo
                    completionHandler:^(NSArray<AVAssetTrack *> *tracks, NSError *e) {
                      track = tracks.firstObject;
                      error = e;
                      dispatch_semaphore_signal(done);
                    }];
      dispatch_semaphore_wait(done, DISPATCH_TIME_FOREVER);
      if (track == nil) return std::unexpected(code_from(error, std::errc::illegal_byte_sequence));
      track_ = track;
      fps_ = track.nominalFrameRate;
      const Pixels wanted = o.pixels.value_or(Pixels::Nv12);
      code_ = code_of(wanted, false);
      if (code_ == 0) return failed(std::errc::not_supported);
      if (const auto r = begin(); !r) return r;
      auto first = read(); // tells the size as it really is
      if (!first) return std::unexpected(first.error());
      if (!*first) return failed(std::errc::illegal_byte_sequence);
      format_ = first->format();
      first_ = std::move(*first);
      return {};
    }
  }

  [[nodiscard]] Format format() const override { return format_; }
  [[nodiscard]] double fps() const override { return fps_; }
  Result<Frame> read() override {
    if (first_) return std::exchange(first_, Frame());
    @autoreleasepool {
      for (;;) {
        if (cancelled_.load()) return failed(std::errc::operation_canceled);
        CMSampleBufferRef sample = [output_ copyNextSampleBuffer];
        if (sample == nullptr) {
          if (reader_.status == AVAssetReaderStatusFailed) return std::unexpected(code_from(reader_.error, std::errc::io_error));
          return Frame{};
        }
        CVPixelBufferRef pixels = CMSampleBufferGetImageBuffer(sample);
        Frame f = frame_of(pixels);
        CFRelease(sample);
        if (pixels == nullptr) continue; // only says something about the time
        if (!f) return failed(std::errc::not_supported);
        return f;
      }
    }
  }
  Result<void> rewind() override {
    @autoreleasepool {
      first_.reset();
      return begin();
    }
  }
  void cancel() noexcept override { cancelled_.store(true); }

private:
  Result<void> begin() {
    NSError *error = nil;
    reader_ = [AVAssetReader assetReaderWithAsset:asset_ error:&error];
    if (reader_ == nil) return std::unexpected(code_from(error, std::errc::illegal_byte_sequence));
    output_ = [AVAssetReaderTrackOutput assetReaderTrackOutputWithTrack:track_
                                                         outputSettings:@{(id)kCVPixelBufferPixelFormatTypeKey : @(code_)}];
    output_.alwaysCopiesSampleData = NO;
    if (![reader_ canAddOutput:output_]) return failed(std::errc::not_supported);
    [reader_ addOutput:output_];
    if (![reader_ startReading]) return std::unexpected(code_from(reader_.error, std::errc::io_error));
    return {};
  }

  AVURLAsset *asset_ = nil;
  AVAssetTrack *track_ = nil;
  AVAssetReader *reader_ = nil;
  AVAssetReaderTrackOutput *output_ = nil;
  OSType code_ = 0;
  double fps_ = 0;
  Format format_{};
  Frame first_;
  std::atomic<bool> cancelled_{false};
};

} // namespace

Result<std::unique_ptr<Reader>> read_movie(const std::string &path, const Options &options) {
  auto r = std::make_unique<MovieReader>();
  if (const auto ok = r->open(path, options); !ok) return std::unexpected(ok.error());
  return r;
}

} // namespace qbuem::video::detail
