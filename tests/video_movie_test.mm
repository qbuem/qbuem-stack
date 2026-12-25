// Files that macOS decodes. The file is made here, so that nothing has to be shipped.

#include "test.hpp"

#include <qbuem/core/dispatcher.hpp>
#include <qbuem/video/filter.hpp>
#include <qbuem/video/live.hpp>
#include <qbuem/video/record.hpp>
#include <qbuem/video/stream.hpp>
#include <qbuem/video/testing.hpp>

#import <AVFoundation/AVFoundation.h>
#import <VideoToolbox/VideoToolbox.h>

#include <dlfcn.h>
#include <filesystem>
#include <random>
#include <unistd.h>

/// The machine has no encoder, or all are in use.
static bool no_sessions = false;
// The one that the library calls, since it is linked into this program.
extern "C" OSStatus VTCompressionSessionCreate(CFAllocatorRef a, int32_t w, int32_t h, CMVideoCodecType codec, CFDictionaryRef wish, CFDictionaryRef pixels, CFAllocatorRef memory,
                                               VTCompressionOutputCallback output, void *context, VTCompressionSessionRef *to) {
  static auto *const real = reinterpret_cast<decltype(&VTCompressionSessionCreate)>(dlsym(RTLD_NEXT, "VTCompressionSessionCreate"));
  return no_sessions ? kVTCouldNotFindVideoEncoderErr : real(a, w, h, codec, wish, pixels, memory, output, context, to);
}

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

/// What a player does: only with what is in the packets.
class Decoder {
public:
  explicit Decoder(bool hevc) : hevc_(hevc) {}
  Decoder(const Decoder &) = delete;
  Decoder &operator=(const Decoder &) = delete;
  ~Decoder() { end(); }
  /// The brightness, in rows without gaps. Empty if it cannot be decoded.
  std::vector<uint8_t> operator()(const video::Packet &p) {
    std::vector<std::span<const uint8_t>> sets;
    std::vector<uint8_t> rest;
    const auto &b = p.bytes;
    std::vector<std::size_t> starts;
    for (std::size_t i = 0; i + 4 <= b.size(); ++i)
      if (b[i] == 0 && b[i + 1] == 0 && b[i + 2] == 0 && b[i + 3] == 1) starts.push_back(i + 4);
    for (std::size_t k = 0; k < starts.size(); ++k) {
      const std::size_t end = k + 1 < starts.size() ? starts[k + 1] - 4 : b.size();
      const std::span part(b.data() + starts[k], end - starts[k]);
      const int type = hevc_ ? part[0] >> 1 & 0x3F : part[0] & 0x1F;
      if (hevc_ ? type >= 32 && type <= 34 : type == 7 || type == 8) {
        sets.push_back(part);
        continue;
      }
      for (int s = 24; s >= 0; s -= 8) rest.push_back(static_cast<uint8_t>(part.size() >> s));
      rest.insert(rest.end(), part.begin(), part.end());
    }
    if (!sets.empty()) {
      end();
      std::vector<const uint8_t *> at;
      std::vector<std::size_t> sizes;
      for (const auto &s : sets) at.push_back(s.data()), sizes.push_back(s.size());
      const OSStatus s = hevc_ ? CMVideoFormatDescriptionCreateFromHEVCParameterSets(nullptr, at.size(), at.data(), sizes.data(), 4, nullptr, &format_)
                               : CMVideoFormatDescriptionCreateFromH264ParameterSets(nullptr, at.size(), at.data(), sizes.data(), 4, &format_);
      if (s != noErr) return {};
      NSDictionary *want = @{(id)kCVPixelBufferPixelFormatTypeKey : @(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange)};
      const VTDecompressionOutputCallbackRecord out{.decompressionOutputCallback = &Decoder::on_output, .decompressionOutputRefCon = this};
      if (VTDecompressionSessionCreate(nullptr, format_, nullptr, (__bridge CFDictionaryRef)want, &out, &session_) != noErr) return {};
    }
    if (session_ == nullptr) return {};
    CMBlockBufferRef block = nullptr;
    CMBlockBufferCreateWithMemoryBlock(nullptr, nullptr, rest.size(), nullptr, nullptr, 0, rest.size(), kCMBlockBufferAssureMemoryNowFlag, &block);
    CMBlockBufferReplaceDataBytes(rest.data(), block, 0, rest.size());
    CMSampleBufferRef sample = nullptr;
    const std::size_t size = rest.size();
    CMSampleBufferCreateReady(nullptr, block, format_, 1, 0, nullptr, 1, &size, &sample);
    luma_.clear();
    turn_ = 1;
    VTDecompressionSessionDecodeFrame(session_, sample, 0, nullptr, nullptr);
    VTDecompressionSessionWaitForAsynchronousFrames(session_);
    (void)turn_.load();
    CFRelease(sample);
    CFRelease(block);
    return luma_;
  }

private:
  void end() {
    if (session_ != nullptr) VTDecompressionSessionInvalidate(session_), CFRelease(session_);
    if (format_ != nullptr) CFRelease(format_);
    session_ = nullptr;
    format_ = nullptr;
  }
  static void on_output(void *me, void *, OSStatus s, VTDecodeInfoFlags, CVImageBufferRef pixels, CMTime, CMTime) {
    if (s != noErr || pixels == nullptr) return;
    auto &turn = static_cast<Decoder *>(me)->turn_;
    (void)turn.load();
    auto &to = static_cast<Decoder *>(me)->luma_;
    CVPixelBufferLockBaseAddress(pixels, kCVPixelBufferLock_ReadOnly);
    const auto *from = static_cast<const uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(pixels, 0));
    for (std::size_t y = 0; y < CVPixelBufferGetHeight(pixels); ++y)
      to.insert(to.end(), from + y * CVPixelBufferGetBytesPerRowOfPlane(pixels, 0), from + y * CVPixelBufferGetBytesPerRowOfPlane(pixels, 0) + CVPixelBufferGetWidth(pixels));
    CVPixelBufferUnlockBaseAddress(pixels, kCVPixelBufferLock_ReadOnly);
    turn = 2;
  }
  std::atomic<int> turn_{0}; ///< The callback comes in another thread.
  bool hevc_;
  CMVideoFormatDescriptionRef format_ = nullptr;
  VTDecompressionSessionRef session_ = nullptr;
  std::vector<uint8_t> luma_;
};

/// The mean difference to what went in.
double difference(const video::Frame &in, const std::vector<uint8_t> &out) {
  const auto p = in.plane();
  if (out.size() != std::size_t{p.rows} * p.row_bytes) return 999;
  double sum = 0;
  for (uint32_t y = 0; y < p.rows; ++y)
    for (uint32_t x = 0; x < p.row_bytes; ++x) sum += std::abs(int{p.row(y)[x]} - int{out[std::size_t{y} * p.row_bytes + x]});
  return sum / static_cast<double>(out.size());
}

} // namespace

TEST(VideoToolboxEncoder, WhatComesOutCanBeDecoded) {
  for (const video::Codec codec : {video::Codec::H264, video::Codec::H265}) {
    SCOPED_TRACE(video::name_of(codec));
    auto e = video::make_encoder(codec, {.kbps = 3000});
    ASSERT_TRUE(e);
    Decoder decode(codec == video::Codec::H265);
    std::size_t much = 0;
    std::minstd_rand random(1);
    std::size_t little = 0;
    for (uint64_t i = 0; i < 90; ++i) {
      video::Frame f = video::picture({.width = 640, .height = 360, .pixels = Pixels::Nv12}, 128, i);
      video::draw_pattern(f, i);
      // Noise is hard to compress, so that the bitrate matters.
      if (i > 30)
        for (uint32_t y = 0; y < 360; ++y)
          for (uint32_t x = 0; x < 640; ++x) f.edit().row(y)[x] = static_cast<uint8_t>(80 + random() % 64);
      f.taken = video::Frame::Clock::time_point(std::chrono::hours(1) + std::chrono::milliseconds(33) * i);
      if (i == 30) (*e)->want_key();
      if (i == 45) EXPECT_TRUE((*e)->controls().set("kbps", 400));
      video::Packet p;
      const auto r = (*e)->encode(f, p);
      if (!r && i == 0) SKIP_TEST() << "no encoder here: " << r.error().message();
      ASSERT_TRUE(r) << r.error().message();
      EXPECT_EQ(p.key, i == 0 || i == 30) << i;
      if (p.key) EXPECT_TRUE(video::codec_text(codec, p.bytes).starts_with(codec == video::Codec::H264 ? "avc1.64" : "hev1.1.6.L")) << video::codec_text(codec, p.bytes);
      if (i >= 31 && i < 45) much += p.bytes.size();
      if (i >= 70 && i < 84) little += p.bytes.size();
      EXPECT_LT(difference(f, decode(p)), i <= 30 ? 4 : 30) << i;
    }
    EXPECT_LT(little, much / 2);
    // Another size in the middle, also an odd one.
    video::Frame odd = video::picture({.width = 321, .height = 241, .pixels = Pixels::Bgra}, 90);
    video::Packet p;
    ASSERT_TRUE((*e)->encode(odd, p));
    EXPECT_TRUE(p.key);
    EXPECT_EQ(decode(p).size(), 320U * 240U);
  }
}

TEST(VideoToolboxEncoder, TooLarge) {
  for (const video::Codec codec : {video::Codec::H264, video::Codec::H265}) {
    auto e = video::make_encoder(codec, {});
    ASSERT_TRUE(e);
    EXPECT_EQ((*e)->media_type(), codec == video::Codec::H264 ? "video/h264" : "video/h265");
    video::Packet p;
    for (const auto &[w, h] : {std::pair(16384U, 2U), std::pair(2U, 8192U), std::pair(16384U, 16384U)}) {
      const auto r = (*e)->encode(video::picture({.width = w, .height = h, .pixels = Pixels::Nv12}), p);
      if (codec == video::Codec::H264) EXPECT_FALSE(r) << w << " x " << h;
    }
    no_sessions = true;
    EXPECT_EQ((*e)->encode(video::picture({.width = 640, .height = 360, .pixels = Pixels::Nv12}), p).error(), std::errc::not_supported);
    no_sessions = false;
    const auto r = (*e)->encode(video::picture({.width = 640, .height = 360, .pixels = Pixels::Nv12}), p);
    if (!r) SKIP_TEST() << "no encoder here: " << r.error().message();
    EXPECT_TRUE(p.key) << "as if nothing had been";
  }
}

TEST(VideoMovie, EveryPictureInOrder) {
  const std::string path = (std::filesystem::temp_directory_path() / ("qbuem_movie_" + std::to_string(::getpid()) + ".mp4")).string();
  if (!make_movie(path, 40, 320, 240)) SKIP_TEST() << "no encoder here";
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

TEST(VideoMovie, WhatMp4FileWritesPlaysHere) {
  for (const auto codec : {video::Codec::H264, video::Codec::H265}) {
    for (const bool complete : {true, false}) {
      const std::string path = (std::filesystem::temp_directory_path() / ("qbuem_mp4_" + std::to_string(::getpid()) + ".mp4")).string();
      std::filesystem::remove(path);
      const auto e = video::make_encoder(codec, {.kbps = 1500, .key_every = 1});
      ASSERT_TRUE(e);
      auto file = video::Mp4File::create(path, codec, 320, 240);
      ASSERT_TRUE(file);
      for (uint64_t i = 0; i < 90; ++i) {
        auto f = video::picture({.width = 320, .height = 240, .pixels = Pixels::Nv12}, 0, i);
        video::draw_pattern(f, i);
        const auto p = std::make_shared<video::Packet>();
        ASSERT_TRUE((*e)->encode(f, *p));
        ASSERT_TRUE((*file)->write(p->bytes, std::chrono::microseconds(33'333) * i, p->key, p)) << i;
      }
      std::string shown = path;
      if (complete) {
        ASSERT_TRUE((*file)->finish());
      } else { // as it is when the program dies: the last second is missing
        shown = path + ".cut.mp4";
        std::filesystem::copy_file(path, shown, std::filesystem::copy_options::overwrite_existing);
      }
      const auto s = video::open(shown, {.pixels = Pixels::Nv12, .real_time = false});
      ASSERT_TRUE(s) << video::name_of(codec) << complete << s.error().message();
      EXPECT_EQ((*s)->format(), (Format{320, 240, Pixels::Nv12}));
      in_reactor([&]() -> Task<void> {
        uint64_t n = 0;
        for (;; ++n) {
          auto next = (*s)->next();
          const auto f = co_await next;
          if (!f) break;
          const auto r = video::pattern_square(f->format(), n);
          EXPECT_GT(f->plane().row(r.y + r.height / 2)[r.x + r.width / 2], 180) << n;
        }
        if (complete) EXPECT_EQ(n, 90U);
        else EXPECT_GE(n, 60U);
        EXPECT_FALSE((*s)->error());
      });
      std::filesystem::remove(path);
      std::filesystem::remove(shown);
    }
  }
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
