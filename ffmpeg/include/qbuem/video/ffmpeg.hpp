#pragma once

/**
 * @file qbuem/video/ffmpeg.hpp
 * @brief More codecs, and cameras and files that need them, with FFmpeg.
 * @ingroup qbuem_video
 *
 * Its own module, since it needs another library: build with `-DQBUEM_FFMPEG=ON` and link to `qbuem-stack::video-ffmpeg`.
 *
 * @code
 * video::use_ffmpeg();                                              // once, in the beginning
 * auto camera = video::open("rtsp://10.0.0.7/stream");              // open() knows more now
 * video::Live live(video::usual_profiles(video::Codec::Vp9));       // and so does make_encoder()
 * @endcode
 *
 * What there is depends on how FFmpeg was built. Its licence is that of the parts it was built with: with x264 and x265 it is the
 * GPL, which then holds for your program as well. FFmpeg 5.1 or newer.
 */

#include <qbuem/video/source.hpp>
#include <qbuem/video/stream.hpp>

#include <memory>
#include <string>

namespace qbuem::video {

/**
 * For the whole process. More than once is no mistake.
 *
 * - make_encoder(): H264, H265, Vp8, Vp9, Av1. What the system has itself is preferred, unless `EncoderOptions::name` says another.
 * - open(): `rtsp://`, `rtsps://`, `rtmp://`, `srt://`, `udp://`, `rtp://`, `http://`, `https://`, and files that end in mkv, webm,
 *   ts, avi, flv, ivf, h264, h265, mp4, mov, m4v (the last three on macOS by the system). `ffmpeg:` before anything else.
 *
 * FFmpeg says only errors on stderr from then on, unless you have chosen another level.
 */
void use_ffmpeg();

/// The first of those that this library knows, or the one with that `name`: it has to give each picture before it takes the next
/// one, and to take I420. `not_supported` if FFmpeg has none. The frames may have any pixels but Jpeg.
/// A new `kbps` holds from the next picture on with x264. Others are opened again, which costs a key, and so is done once a
/// second at most and only if it has changed by a tenth.
[[nodiscard]] Result<std::unique_ptr<Encoder>> ffmpeg_encoder(Codec codec, const EncoderOptions &options = {});

/// Reads whatever FFmpeg can read, as Nv12. For play(), which does it in a thread of its own. Blocks until it is known what it is.
/// From a network it takes what comes as it comes, for little delay, and `Options::stall` is how long it may be silent.
[[nodiscard]] Result<std::unique_ptr<Reader>> read_ffmpeg(const std::string &what, const Options &options = {});

} // namespace qbuem::video
