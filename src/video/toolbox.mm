// H.264 and H.265 by VideoToolbox.

#include "internal.hpp"

#include <qbuem/video/filter.hpp>
#include <qbuem/video/stream.hpp>

#import <VideoToolbox/VideoToolbox.h>

#include <algorithm>
#include <cstring>

namespace qbuem::video {

using detail::failed;

namespace {

/// Of Core Foundation. Releases it.
template <typename T>
class Owned {
public:
  Owned() = default;
  explicit Owned(T t) noexcept : t_(t) {}
  Owned(const Owned &) = delete;
  Owned &operator=(const Owned &) = delete;
  ~Owned() { reset(); }
  void reset() noexcept {
    if (t_ != nullptr) CFRelease(t_);
    t_ = nullptr;
  }
  [[nodiscard]] T get() const noexcept { return t_; }
  T *out() noexcept {
    reset();
    return &t_;
  }

private:
  T t_ = nullptr;
};

std::unexpected<std::error_code> failed_status(OSStatus s) {
  return failed(s == kVTPropertyNotSupportedErr || s == kVTCouldNotFindVideoEncoderErr ? std::errc::not_supported : std::errc::io_error);
}

class ToolboxEncoder final : public Encoder {
public:
  ToolboxEncoder(Codec codec, const EncoderOptions &o) : hevc_(codec == Codec::H265), key_every_(o.key_every) {
    controls_.add({.name = "kbps", .min = 50, .max = 100'000, .preset = std::clamp(o.kbps, 50.0, 100'000.0)}, kbps_)
        .add({.name = "fps", .min = 1, .max = 240, .preset = std::clamp(o.fps, 1.0, 240.0)}, fps_);
  }
  ~ToolboxEncoder() override { end(); }

  [[nodiscard]] std::string_view media_type() const noexcept override { return hevc_ ? "video/h265" : "video/h264"; }
  void want_key() noexcept override { want_key_.store(true, std::memory_order_relaxed); }
  Controls &controls() override { return controls_; }

  Result<void> encode(const Frame &frame, Packet &out) override {
    if (!frame) return failed(std::errc::invalid_argument);
    @autoreleasepool {
      auto even = frame.crop({.x = 0, .y = 0, .width = frame.width() & ~1U, .height = frame.height() & ~1U});
      if (!even) return std::unexpected(even.error());
      auto nv12 = nv12_(std::move(*even));
      if (!nv12) return std::unexpected(nv12.error());
      const Frame &f = *nv12;
      if (const auto r = begin(f); !r) return r;

      Owned<CVPixelBufferRef> pixels;
      if (CVPixelBufferPoolCreatePixelBuffer(nullptr, VTCompressionSessionGetPixelBufferPool(session_), pixels.out()) != kCVReturnSuccess)
        return failed(std::errc::not_enough_memory);
      CVPixelBufferLockBaseAddress(pixels.get(), 0);
      for (std::size_t i = 0; i < 2; ++i) {
        auto *to = static_cast<uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(pixels.get(), i));
        const std::size_t stride = CVPixelBufferGetBytesPerRowOfPlane(pixels.get(), i);
        const auto from = f.plane(i);
        for (uint32_t y = 0; y < from.rows; ++y) std::memcpy(to + y * stride, from.row(y), from.row_bytes);
      }
      CVPixelBufferUnlockBaseAddress(pixels.get(), 0);

      const bool key = want_key_.exchange(false, std::memory_order_relaxed);
      NSDictionary *how = key ? @{(id)kVTEncodeFrameOptionKey_ForceKeyFrame : @YES} : nil;
      out_ = &out.bytes;
      out.bytes.clear();
      status_ = noErr;
      // Times must grow, whatever the frames say.
      const auto us = std::chrono::duration_cast<std::chrono::microseconds>(frame.taken.time_since_epoch()).count();
      time_ = std::max<int64_t>(us, time_ + 1);
      const CMTime at = CMTimeMake(time_, 1'000'000);
      turn_.store(1, std::memory_order_release); // on_output() is called in another thread
      OSStatus s = VTCompressionSessionEncodeFrame(session_, pixels.get(), at, kCMTimeInvalid, (__bridge CFDictionaryRef)how, nullptr, nullptr);
      if (s == noErr) s = VTCompressionSessionCompleteFrames(session_, at); // it is done when this returns
      if (turn_.load(std::memory_order_acquire) == 2 && s == noErr) s = status_;
      if (s != noErr || out.bytes.empty()) {
        end(); // a new one can do it perhaps
        return s != noErr ? failed_status(s) : failed(std::errc::resource_unavailable_try_again);
      }
      out.key = is_key_;
      return {};
    }
  }

private:
  void end() noexcept {
    if (session_ == nullptr) return;
    VTCompressionSessionInvalidate(session_);
    CFRelease(session_);
    session_ = nullptr;
  }
  void set(CFStringRef name, double value) const {
    const Owned<CFNumberRef> n(CFNumberCreate(nullptr, kCFNumberDoubleType, &value));
    (void)VTSessionSetProperty(session_, name, n.get());
  }

  Result<void> begin(const Frame &f) {
    const bool changed = session_ == nullptr || f.width() != width_ || f.height() != height_ || f.full_range != full_;
    if (changed) {
      end();
      width_ = f.width();
      height_ = f.height();
      full_ = f.full_range;
      NSDictionary *wish = @{(id)kVTVideoEncoderSpecification_EnableLowLatencyRateControl : @YES};
      NSDictionary *pixels = @{
        (id)kCVPixelBufferPixelFormatTypeKey : @(full_ ? kCVPixelFormatType_420YpCbCr8BiPlanarFullRange : kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange),
        (id)kCVPixelBufferIOSurfacePropertiesKey : @{},
      };
      const auto make = [&](NSDictionary *spec) {
        return VTCompressionSessionCreate(nullptr, static_cast<int32_t>(width_), static_cast<int32_t>(height_), hevc_ ? kCMVideoCodecType_HEVC : kCMVideoCodecType_H264,
                                          (__bridge CFDictionaryRef)spec, (__bridge CFDictionaryRef)pixels, nullptr, &ToolboxEncoder::on_output, this, &session_);
      };
      OSStatus s = make(wish);
      if (s != noErr) s = make(nil); // Intel, or a size that it does not like
      if (s != noErr) {
        session_ = nullptr;
        return failed_status(s);
      }
      (void)VTSessionSetProperty(session_, kVTCompressionPropertyKey_RealTime, kCFBooleanTrue);
      (void)VTSessionSetProperty(session_, kVTCompressionPropertyKey_AllowFrameReordering, kCFBooleanFalse);
      (void)VTSessionSetProperty(session_, kVTCompressionPropertyKey_ProfileLevel, hevc_ ? kVTProfileLevel_HEVC_Main_AutoLevel : kVTProfileLevel_H264_High_AutoLevel);
      set(kVTCompressionPropertyKey_MaxKeyFrameIntervalDuration, key_every_);
    }
    if (const double kbps = kbps_.load(std::memory_order_relaxed); changed || kbps != set_kbps_) {
      set_kbps_ = kbps;
      const auto bits = static_cast<int32_t>(kbps * 1000);
      const Owned<CFNumberRef> n(CFNumberCreate(nullptr, kCFNumberSInt32Type, &bits));
      if (const OSStatus s = VTSessionSetProperty(session_, kVTCompressionPropertyKey_AverageBitRate, n.get()); s != noErr) return failed_status(s);
    }
    if (const double fps = fps_.load(std::memory_order_relaxed); changed || fps != set_fps_) {
      set_fps_ = fps;
      set(kVTCompressionPropertyKey_ExpectedFrameRate, fps);
      set(kVTCompressionPropertyKey_MaxKeyFrameInterval, std::max(1.0, fps * key_every_));
    }
    return {};
  }

  static void on_output(void *me, void * /*frame*/, OSStatus status, VTEncodeInfoFlags /*flags*/, CMSampleBufferRef sample) {
    auto *self = static_cast<ToolboxEncoder *>(me);
    (void)self->turn_.load(std::memory_order_acquire);
    try {
      self->status_ = status == noErr && sample != nullptr ? self->take(sample) : status;
    } catch (const std::bad_alloc &) { // this is called by the system, which cannot catch it
      self->status_ = kVTAllocationFailedErr;
    }
    self->turn_.store(2, std::memory_order_release);
  }

  /// Lengths before each part become start codes, which have the same size.
  OSStatus take(CMSampleBufferRef sample) {
    constexpr std::array<uint8_t, 4> kStart{0, 0, 0, 1};
    std::vector<uint8_t> &to = *out_;
    CFArrayRef about = CMSampleBufferGetSampleAttachmentsArray(sample, false);
    is_key_ = about == nullptr || CFArrayGetCount(about) == 0 ||
              !CFDictionaryContainsKey(static_cast<CFDictionaryRef>(CFArrayGetValueAtIndex(about, 0)), kCMSampleAttachmentKey_NotSync);
    if (is_key_) {
      CMFormatDescriptionRef format = CMSampleBufferGetFormatDescription(sample);
      std::size_t count = 1; // then it says how many
      const auto get = hevc_ ? CMVideoFormatDescriptionGetHEVCParameterSetAtIndex : CMVideoFormatDescriptionGetH264ParameterSetAtIndex;
      for (std::size_t i = 0; i < count; ++i) {
        const uint8_t *set = nullptr;
        std::size_t size = 0;
        int length = 0;
        if (const OSStatus s = get(format, i, &set, &size, &count, &length); s != noErr) return s;
        if (length != 4) return kVTParameterErr;
        to.insert(to.end(), kStart.begin(), kStart.end());
        to.insert(to.end(), set, set + size);
      }
    }
    CMBlockBufferRef block = CMSampleBufferGetDataBuffer(sample);
    const std::size_t size = block != nullptr ? CMBlockBufferGetDataLength(block) : 0;
    const std::size_t begin = to.size();
    to.resize(begin + size);
    if (size == 0) return kVTParameterErr;
    if (const OSStatus s = CMBlockBufferCopyDataBytes(block, 0, size, to.data() + begin); s != noErr) return s;
    for (std::size_t at = begin; at + 4 <= to.size();) {
      const std::size_t n = std::size_t{to[at]} << 24U | std::size_t{to[at + 1]} << 16U | std::size_t{to[at + 2]} << 8U | to[at + 3];
      std::ranges::copy(kStart, to.begin() + static_cast<std::ptrdiff_t>(at));
      if (n > to.size() - at - 4) return kVTParameterErr;
      at += 4 + n;
    }
    return noErr;
  }

  bool hevc_;
  double key_every_;
  std::atomic<double> kbps_{0};
  std::atomic<double> fps_{0};
  ControlSet controls_;
  std::atomic<bool> want_key_{false};
  Convert nv12_{Pixels::Nv12};

  VTCompressionSessionRef session_ = nullptr;
  uint32_t width_ = 0;
  uint32_t height_ = 0;
  bool full_ = false;
  double set_kbps_ = 0;
  double set_fps_ = 0;
  int64_t time_ = 0;

  std::vector<uint8_t> *out_ = nullptr; ///< Of the picture that is being encoded.
  OSStatus status_ = noErr;
  std::atomic<int> turn_{0}; ///< Hands these over: 1 to on_output(), 2 back.
  bool is_key_ = false;
};

} // namespace

Result<std::unique_ptr<Encoder>> detail::toolbox_encoder(Codec codec, const EncoderOptions &options) {
  if (codec != Codec::H264 && codec != Codec::H265) return failed(std::errc::not_supported);
  return std::make_unique<ToolboxEncoder>(codec, options);
}

} // namespace qbuem::video
