// The only file that knows FFmpeg.

#include <qbuem/video/ffmpeg.hpp>

#include "internal.hpp"

#include <qbuem/video/filter.hpp>

#include <algorithm>
#include <array>
#include <cstring>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/opt.h>
#include <libswscale/swscale.h>
}

namespace qbuem::video {

using detail::failed;
using namespace std::chrono_literals;

namespace {

struct Free {
  void operator()(AVCodecContext *p) const noexcept { avcodec_free_context(&p); }
  void operator()(AVFormatContext *p) const noexcept { avformat_close_input(&p); }
  void operator()(AVFrame *p) const noexcept { av_frame_free(&p); }
  void operator()(AVPacket *p) const noexcept { av_packet_free(&p); }
  void operator()(SwsContext *p) const noexcept { sws_freeContext(p); }
};
template <typename T>
using Av = std::unique_ptr<T, Free>;

std::unexpected<std::error_code> failed_av(int e) {
  if (e == AVERROR_ENCODER_NOT_FOUND || e == AVERROR_DECODER_NOT_FOUND || e == AVERROR_DEMUXER_NOT_FOUND || e == AVERROR_PROTOCOL_NOT_FOUND || e == AVERROR_STREAM_NOT_FOUND)
    return failed(std::errc::not_supported);
  if (e == AVERROR_INVALIDDATA) return failed(std::errc::bad_message);
  if (e == AVERROR_EXIT) return failed(std::errc::operation_canceled);
  const int code = AVUNERROR(e);
  if (code > 0 && code < 4096) return detail::failed_call(code);
  return failed(std::errc::io_error);
}

// ─── Encoder ──────────────────────────────────────────────────────────────────

AVCodecID id_of(Codec codec) noexcept {
  switch (codec) {
  case Codec::H264: return AV_CODEC_ID_H264;
  case Codec::H265: return AV_CODEC_ID_HEVC;
  case Codec::Vp8: return AV_CODEC_ID_VP8;
  case Codec::Vp9: return AV_CODEC_ID_VP9;
  case Codec::Av1: return AV_CODEC_ID_AV1;
  case Codec::Jpeg: break;
  }
  return AV_CODEC_ID_NONE;
}

/// Those that give each picture at once with these options. The first is preferred.
struct Known {
  Codec codec;
  const char *name;
  bool changes; ///< Takes another bitrate while it runs.
  std::array<std::array<const char *, 2>, 7> options;
};
/// x265 has `sao=1` because it loses 190 KB each time that it is closed otherwise (seen with 3.5).
/// An option that a version does not take is left out, so the second `cpu-used` is for those that know it.
constexpr std::array<Known, 5> kKnown{{
    {Codec::H264, "libx264", true, {{{"preset", "veryfast"}, {"tune", "zerolatency"}, {"forced-idr", "1"}, {"sc_threshold", "0"}}}},
    {Codec::H265, "libx265", false, {{{"preset", "ultrafast"}, {"tune", "zerolatency"}, {"forced-idr", "1"}, {"x265-params", "frame-threads=1:scenecut=0:sao=1:log-level=error"}}}},
    {Codec::Vp8, "libvpx", false, {{{"deadline", "realtime"}, {"cpu-used", "8"}, {"lag-in-frames", "0"}, {"auto-alt-ref", "0"}}}},
    {Codec::Vp9, "libvpx-vp9", false, {{{"deadline", "realtime"}, {"cpu-used", "8"}, {"lag-in-frames", "0"}, {"auto-alt-ref", "0"}, {"row-mt", "1"}, {"tile-columns", "2"}}}},
    {Codec::Av1, "libaom-av1", false, {{{"usage", "realtime"}, {"cpu-used", "8"}, {"cpu-used", "9"}, {"lag-in-frames", "0"}, {"row-mt", "1"}, {"tile-columns", "1"}}}},
}};

class FfmpegEncoder final : public Encoder {
public:
  FfmpegEncoder(Codec codec, EncoderOptions o, const AVCodec *av, const Known *known)
      : codec_(codec), options_(std::move(o)), av_(av), known_(known), media_("video/" + std::string(name_of(codec))) {
    controls_.add({.name = "kbps", .min = 50, .max = 100'000, .preset = std::clamp(options_.kbps, 50.0, 100'000.0)}, kbps_)
        .add({.name = "fps", .min = 1, .max = 240, .preset = std::clamp(options_.fps, 1.0, 240.0)}, fps_);
  }

  [[nodiscard]] std::string_view media_type() const noexcept override { return media_; }
  void want_key() noexcept override { want_key_.store(true, std::memory_order_relaxed); }
  Controls &controls() override { return controls_; }

  Result<void> encode(const Frame &frame, Packet &out) override {
    if (!frame) return failed(std::errc::invalid_argument);
    auto even = frame.crop({.x = 0, .y = 0, .width = frame.width() & ~1U, .height = frame.height() & ~1U});
    if (!even) return std::unexpected(even.error());
    auto i420 = i420_(std::move(*even));
    if (!i420) return std::unexpected(i420.error());
    if (const auto r = begin(*i420, frame.taken); !r) return r;

    const Av<AVFrame> in(av_frame_alloc());
    if (!in) return failed(std::errc::not_enough_memory);
    in->format = AV_PIX_FMT_YUV420P;
    in->width = static_cast<int>(i420->width());
    in->height = static_cast<int>(i420->height());
    in->color_range = i420->full_range ? AVCOL_RANGE_JPEG : AVCOL_RANGE_MPEG;
    // Times must grow, whatever the frames say.
    const auto us = std::chrono::duration_cast<std::chrono::microseconds>(frame.taken.time_since_epoch()).count();
    time_ = std::max<int64_t>(us, time_ + 1);
    in->pts = time_ - began_;
    in->duration = static_cast<int64_t>(1e6 / set_fps_);
    const bool key = want_key_.exchange(false, std::memory_order_relaxed);
    in->pict_type = key ? AV_PICTURE_TYPE_I : AV_PICTURE_TYPE_NONE;
    // The encoder reads our memory: it holds a handle for as long as it needs it.
    auto held = std::make_unique<Frame>(*i420);
    for (std::size_t i = 0; i < 3; ++i) {
      const auto p = held->plane(i);
      in->data[i] = const_cast<uint8_t *>(p.data); // NOLINT(cppcoreguidelines-pro-type-const-cast): it is marked as read only
      in->linesize[i] = static_cast<int>(p.stride);
    }
    const auto p = held->plane();
    in->buf[0] = av_buffer_create(in->data[0], p.stride * p.rows, [](void *f, uint8_t *) { delete static_cast<Frame *>(f); }, held.get(), AV_BUFFER_FLAG_READONLY);
    if (in->buf[0] == nullptr) return failed(std::errc::not_enough_memory);
    (void)held.release(); // NOLINT(bugprone-unused-return-value): the buffer has it now

    if (const int e = avcodec_send_frame(context_.get(), in.get()); e < 0) return broken(e);
    if (const int e = avcodec_receive_packet(context_.get(), packet_.get()); e < 0) {
      if (e == AVERROR(EAGAIN)) context_.reset(); // one that keeps pictures back is of no use here
      return broken(e);
    }
    out.bytes.assign(packet_->data, packet_->data + packet_->size);
    out.key = (packet_->flags & AV_PKT_FLAG_KEY) != 0;
    av_packet_unref(packet_.get());
    return {};
  }

private:
  Result<void> broken(int e) {
    context_.reset(); // a new one can do it perhaps
    return failed_av(e);
  }

  void rate(AVCodecContext &c) const noexcept {
    c.bit_rate = static_cast<int64_t>(set_kbps_ * 1000);
    c.rc_max_rate = c.bit_rate;
    if (known_ == nullptr || !known_->changes) c.rc_min_rate = c.bit_rate;     // that is how the others know that it is to be constant
    c.rc_buffer_size = static_cast<int>(std::min<int64_t>(c.bit_rate, INT32_MAX)); // a second
  }

  Result<void> begin(const Frame &f, Frame::Clock::time_point now) {
    const double kbps = kbps_.load(std::memory_order_relaxed);
    const double fps = fps_.load(std::memory_order_relaxed);
    bool again = !context_ || context_->width != static_cast<int>(f.width()) || context_->height != static_cast<int>(f.height()) || full_ != f.full_range;
    if (!again && kbps != set_kbps_) {
      if (known_ != nullptr && known_->changes) {
        set_kbps_ = kbps;
        rate(*context_);
      } else if (std::abs(kbps - set_kbps_) > set_kbps_ / 10 && (now - opened_ > 1s || now < opened_)) {
        again = true;
      }
    }
    if (!again && std::abs(fps - set_fps_) > set_fps_ / 10 && (now - opened_ > 1s || now < opened_)) again = true;
    if (!again) return {};

    set_kbps_ = kbps;
    set_fps_ = fps;
    full_ = f.full_range;
    opened_ = now;
    began_ = std::chrono::duration_cast<std::chrono::microseconds>(now.time_since_epoch()).count();
    time_ = began_ - 1;
    context_.reset(avcodec_alloc_context3(av_));
    if (!packet_) packet_.reset(av_packet_alloc());
    if (!context_ || !packet_) return failed(std::errc::not_enough_memory);
    AVCodecContext &c = *context_;
    c.width = static_cast<int>(f.width());
    c.height = static_cast<int>(f.height());
    c.pix_fmt = AV_PIX_FMT_YUV420P;
    c.color_range = full_ ? AVCOL_RANGE_JPEG : AVCOL_RANGE_MPEG;
    c.time_base = {.num = 1, .den = 1'000'000};
    c.framerate = av_d2q(fps, 1000);
    c.max_b_frames = 0;
    c.gop_size = std::max(1, static_cast<int>(fps * options_.key_every));
    c.thread_count = options_.threads > 0 ? options_.threads : f.height() < 720 ? 1 : f.height() < 1080 ? 2 : 4;
    rate(c);
    if (known_ != nullptr)
      for (const auto &[name, value] : known_->options)
        if (name != nullptr) (void)av_opt_set(c.priv_data, name, value, 0);
    if (known_ != nullptr && known_->codec == Codec::H265) { // for FFmpeg these are pictures at the same time, which come later then
      (void)av_opt_set(c.priv_data, "x265-params", ("pools=" + std::to_string(c.thread_count) + ":" + known_->options[3][1]).c_str(), 0);
      c.thread_count = 1;
    }
    if (const int e = avcodec_open2(context_.get(), av_, nullptr); e < 0) return broken(e);
    return {};
  }

  Codec codec_;
  EncoderOptions options_;
  const AVCodec *av_;
  const Known *known_;
  std::string media_;
  std::atomic<double> kbps_{0};
  std::atomic<double> fps_{0};
  ControlSet controls_;
  std::atomic<bool> want_key_{false};
  Convert i420_{Pixels::I420};

  Av<AVPacket> packet_;
  Av<AVCodecContext> context_;
  double set_kbps_ = 0;
  double set_fps_ = 0;
  bool full_ = false;
  int64_t began_ = 0;
  int64_t time_ = 0;
  Frame::Clock::time_point opened_{};
};

// ─── Reader ───────────────────────────────────────────────────────────────────

bool is_network(std::string_view what) noexcept { return what.find("://") != std::string_view::npos && !what.starts_with("file://"); }

class FfmpegReader final : public Reader {
public:
  explicit FfmpegReader(std::chrono::milliseconds stall) : stall_(stall) {}

  Result<void> begin(const std::string &what, const Options &o) {
    const bool live = is_network(what);
    AVFormatContext *f = avformat_alloc_context();
    if (f == nullptr) return failed(std::errc::not_enough_memory);
    f->interrupt_callback = {.callback = [](void *me) { return static_cast<FfmpegReader *>(me)->is_enough() ? 1 : 0; }, .opaque = this};
    if (live) {
      f->max_analyze_duration = AV_TIME_BASE; // what is read meanwhile is given later: AVFMT_FLAG_NOBUFFER would lose the first key
    } else {
      stall_ = 0ms; // a pipe may take its time
    }
    AVDictionary *how = nullptr;
    if (what.starts_with("rtsp")) av_dict_set(&how, "rtsp_transport", "tcp", 0); // whole pictures, also through a NAT
    patience();
    int e = avformat_open_input(&f, what.c_str(), nullptr, &how); // frees it if that fails
    av_dict_free(&how);
    if (e < 0) return ended(e);
    input_.reset(f);
    patience();
    if (e = avformat_find_stream_info(f, nullptr); e < 0) return ended(e);
    const AVCodec *av = nullptr;
    stream_ = av_find_best_stream(f, AVMEDIA_TYPE_VIDEO, -1, -1, &av, 0);
    if (stream_ < 0) return ended(stream_);
    for (unsigned i = 0; i < f->nb_streams; ++i)
      if (static_cast<int>(i) != stream_) f->streams[i]->discard = AVDISCARD_ALL;
    const AVStream &s = *f->streams[stream_];
    const AVRational rate = av_guess_frame_rate(f, f->streams[stream_], nullptr);
    fps_ = rate.num > 0 && rate.den > 0 ? av_q2d(rate) : 0;
    decoder_.reset(avcodec_alloc_context3(av));
    packet_.reset(av_packet_alloc());
    decoded_.reset(av_frame_alloc());
    if (!decoder_ || !packet_ || !decoded_) return failed(std::errc::not_enough_memory);
    if (e = avcodec_parameters_to_context(decoder_.get(), s.codecpar); e < 0) return ended(e);
    decoder_->thread_count = 0;
    if (live) {
      decoder_->flags |= AV_CODEC_FLAG_LOW_DELAY;
      decoder_->thread_type = FF_THREAD_SLICE; // one picture for each thread would be one more picture late for each
    }
    if (e = avcodec_open2(decoder_.get(), av, nullptr); e < 0) return ended(e);
    if (decoder_->width <= 0 || decoder_->height <= 0) return failed(std::errc::bad_message);
    auto pool = FramePool::make({.width = static_cast<uint32_t>(decoder_->width), .height = static_cast<uint32_t>(decoder_->height), .pixels = Pixels::Nv12},
                                std::clamp<std::size_t>(o.buffers, 2, FramePool::kMost));
    if (!pool) return std::unexpected(pool.error());
    pool_ = std::move(*pool);
    return {};
  }

  [[nodiscard]] Format format() const override { return pool_->format(); }
  [[nodiscard]] double fps() const override { return fps_; }

  Result<Frame> read() override {
    while (true) {
      const int got = avcodec_receive_frame(decoder_.get(), decoded_.get());
      if (got == 0) {
        auto f = copy();
        av_frame_unref(decoded_.get());
        return f;
      }
      if (got == AVERROR_EOF) return Frame();
      if (got != AVERROR(EAGAIN)) return give_up(got);
      patience();
      const int e = av_read_frame(input_.get(), packet_.get());
      if (e == AVERROR_EOF) {
        (void)avcodec_send_packet(decoder_.get(), nullptr); // what is still in there
        continue;
      }
      if (e < 0) return give_up(e);
      // Something broken is left out: the decoder finds its way again at the next key.
      if (packet_->stream_index == stream_) {
        const int s = avcodec_send_packet(decoder_.get(), packet_.get());
        if (s < 0 && s != AVERROR_INVALIDDATA) {
          av_packet_unref(packet_.get());
          return give_up(s);
        }
      }
      av_packet_unref(packet_.get());
    }
  }

  Result<void> rewind() override {
    const int64_t begin = input_->start_time == AV_NOPTS_VALUE ? 0 : input_->start_time;
    if (avformat_seek_file(input_.get(), -1, INT64_MIN, begin, begin, 0) < 0 && avformat_seek_file(input_.get(), -1, INT64_MIN, 0, 0, AVSEEK_FLAG_BYTE) < 0)
      return failed(std::errc::not_supported);
    avcodec_flush_buffers(decoder_.get());
    return {};
  }

  void cancel() noexcept override {
    cancelled_.store(true);
    if (pool_) pool_->close();
  }

private:
  void patience() noexcept { until_.store(stall_ > 0ms ? (std::chrono::steady_clock::now() + stall_).time_since_epoch().count() : INT64_MAX, std::memory_order_relaxed); }
  [[nodiscard]] bool is_late() const noexcept { return std::chrono::steady_clock::now().time_since_epoch().count() > until_.load(std::memory_order_relaxed); }
  [[nodiscard]] bool is_enough() const noexcept { return cancelled_.load(std::memory_order_relaxed) || is_late(); }
  Result<void> ended(int e) const {
    if (!cancelled_ && e == AVERROR_EXIT) return failed(std::errc::timed_out);
    return failed_av(e);
  }
  Result<Frame> give_up(int e) const { return std::unexpected(ended(e).error()); }

  /// Decoders keep their pictures to make the next ones of them, so this one is copied.
  Result<Frame> copy() {
    Frame f = pool_->get();
    if (!f) return failed(std::errc::operation_canceled);
    const AVFrame &in = *decoded_;
    f.taken = Frame::Clock::now();
    const bool same = in.width == static_cast<int>(f.width()) && in.height == static_cast<int>(f.height());
    const Plane y = f.edit(0);
    const Plane c = f.edit(1);
    const auto plane = [&](int i, uint32_t row) { return in.data[i] + static_cast<std::ptrdiff_t>(row) * in.linesize[i]; };
    if (same && (in.format == AV_PIX_FMT_YUV420P || in.format == AV_PIX_FMT_YUVJ420P || in.format == AV_PIX_FMT_NV12)) {
      f.full_range = in.color_range == AVCOL_RANGE_JPEG || in.format == AV_PIX_FMT_YUVJ420P;
      for (uint32_t r = 0; r < y.rows; ++r) std::memcpy(y.row(r), plane(0, r), y.row_bytes);
      for (uint32_t r = 0; r < c.rows; ++r) {
        uint8_t *to = c.row(r);
        if (in.format == AV_PIX_FMT_NV12) {
          std::memcpy(to, plane(1, r), c.row_bytes);
          continue;
        }
        const uint8_t *cb = plane(1, r);
        const uint8_t *cr = plane(2, r);
        for (std::size_t x = 0; x < c.row_bytes / 2; ++x) {
          to[2 * x] = cb[x];
          to[2 * x + 1] = cr[x];
        }
      }
      return f;
    }
    // Other pixels, or another size than in the beginning.
    scale_.reset(sws_getCachedContext(scale_.release(), in.width, in.height, static_cast<AVPixelFormat>(in.format), static_cast<int>(f.width()),
                                      static_cast<int>(f.height()), AV_PIX_FMT_NV12, SWS_BILINEAR, nullptr, nullptr, nullptr));
    if (!scale_) return failed(std::errc::not_supported);
    const std::array<uint8_t *, 4> to{y.data, c.data, nullptr, nullptr};
    const std::array<int, 4> strides{static_cast<int>(y.stride), static_cast<int>(c.stride), 0, 0};
    if (sws_scale(scale_.get(), in.data, in.linesize, 0, in.height, to.data(), strides.data()) <= 0) return failed(std::errc::io_error);
    f.full_range = false;
    return f;
  }

  std::chrono::milliseconds stall_;
  std::atomic<int64_t> until_{INT64_MAX};
  std::atomic<bool> cancelled_{false};
  Av<AVFormatContext> input_; // calls is_enough(), so it goes before those above
  Av<AVCodecContext> decoder_;
  Av<AVPacket> packet_;
  Av<AVFrame> decoded_;
  Av<SwsContext> scale_;
  std::optional<FramePool> pool_;
  int stream_ = -1;
  double fps_ = 0;
};

/// What to give to FFmpeg, if it is for that.
std::optional<std::string> for_ffmpeg(const std::string &what) {
  if (what.starts_with("ffmpeg:")) return what.substr(7);
  for (const std::string_view s : {"rtsp://", "rtsps://", "rtmp://", "srt://", "udp://", "rtp://", "http://", "https://"})
    if (what.starts_with(s)) return what;
  const std::size_t dot = what.rfind('.');
  if (dot == std::string::npos || what.find("://") != std::string::npos) return std::nullopt;
  std::string end = what.substr(dot + 1);
  std::ranges::transform(end, end.begin(), [](char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c + 32) : c; });
  for (const std::string_view s : {"mkv", "webm", "ts", "avi", "flv", "ivf", "h264", "h265",
#ifndef __APPLE__
                                   "mp4", "mov", "m4v"
#endif
       })
    if (end == s) return what;
  return std::nullopt;
}

} // namespace

Result<std::unique_ptr<Encoder>> ffmpeg_encoder(Codec codec, const EncoderOptions &options) {
  if (!options.name.empty()) {
    const AVCodec *av = avcodec_find_encoder_by_name(options.name.c_str());
    if (av == nullptr || av->id != id_of(codec)) return failed(std::errc::not_supported);
    const auto it = std::ranges::find_if(kKnown, [&](const Known &k) { return options.name == k.name; });
    return std::make_unique<FfmpegEncoder>(codec, options, av, it == kKnown.end() ? nullptr : &*it);
  }
  for (const Known &k : kKnown)
    if (k.codec == codec)
      if (const AVCodec *av = avcodec_find_encoder_by_name(k.name); av != nullptr) return std::make_unique<FfmpegEncoder>(codec, options, av, &k);
  return failed(std::errc::not_supported);
}

Result<std::unique_ptr<Reader>> read_ffmpeg(const std::string &what, const Options &options) {
  auto r = std::make_unique<FfmpegReader>(options.stall);
  if (const auto ok = r->begin(what, options); !ok) return std::unexpected(ok.error());
  return r;
}

void use_ffmpeg() {
  static std::once_flag once;
  std::call_once(once, [] {
    if (av_log_get_level() == AV_LOG_INFO) av_log_set_level(AV_LOG_ERROR);
    for (const Codec c : {Codec::H264, Codec::H265, Codec::Vp8, Codec::Vp9, Codec::Av1})
      add_encoder(c, [c, own = can_encode(c)](const EncoderOptions &o) -> Result<std::unique_ptr<Encoder>> {
        if (own && o.name.empty()) return failed(std::errc::not_supported); // then that one is asked
        return ffmpeg_encoder(c, o);
      });
    add_opener([](const std::string &what, const Options &options) -> std::optional<Result<SourcePtr>> {
      const auto name = for_ffmpeg(what);
      if (!name) return std::nullopt;
      auto reader = read_ffmpeg(*name, options);
      if (!reader) return std::unexpected(reader.error());
      Options o = options;
      if (is_network(*name)) o.real_time = o.loop = false; // it comes when it comes
      return play(what, std::move(*reader), o);
    });
  });
}

} // namespace qbuem::video
