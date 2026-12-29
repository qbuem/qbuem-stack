#pragma once

/**
 * @file qbuem/video/record.hpp
 * @brief Keep live pictures in MP4 files: all the time, or around the moments that matter, with what was before them.
 * @ingroup qbuem_video
 *
 * @code
 * video::Recorder recorder(live, threads, {.directory = "/var/recordings", .profile = "high", .before = 5s, .after = 10s,
 *                                          .most_bytes = 20'000'000'000});
 * dispatcher.spawn(recorder.run());
 *
 * recorder.trigger("door");        // from any thread: a file that begins 5 s ago
 * @endcode
 *
 * - Nothing is compressed again: the files have the pictures of a profile of Live, as the viewers get them. While `before` is
 *   more than 0 the profile is compressed all the time, and its last seconds are kept in memory.
 * - A profile only for recordings: `most_viewers = 0`. Limits for viewers and bandwidth do not count the recorder.
 * - Neither the pipeline nor a viewer waits for the disk. If that is too slow pictures are lost, and Numbers::lost says so.
 * - If the program dies a file can be played up to a second or two before.
 */

#include <qbuem/core/offload_pool.hpp>
#include <qbuem/core/task.hpp>
#include <qbuem/video/live.hpp>

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <system_error>

namespace qbuem::video {

/**
 * @brief Writes compressed pictures into an MP4 file. Blocks. For one thread at a time.
 *
 * Once a second what has come goes into the file, in a form that can be played even if finish() is never called. finish() makes
 * a usual MP4 of it, without copying. Pictures have 8 bits and 4:2:0, otherwise `not_supported`.
 *
 * H264, H265, VP9 and AV1 play almost everywhere. Not every player takes VP8 or JPEG in MP4.
 */
class Mp4File {
public:
  /// `file_exists` if there is one of that name.
  static Result<std::unique_ptr<Mp4File>> create(const std::string &path, Codec codec, uint32_t width, uint32_t height);
  /// Calls finish().
  ~Mp4File();
  Mp4File(const Mp4File &) = delete;
  Mp4File &operator=(const Mp4File &) = delete;

  /**
   * @param picture As an Encoder gives it. The first must be a key.
   * @param taken Any clock, but always the same. If it goes back the picture comes right after the one before.
   * @param keeper Keeps `picture` until it is written.
   *
   * `invalid_argument` if a key needs a new file, because the size or something else in its header is different; or without a key
   * at first. After an error of the disk the file ends with what is safe, and only finish() makes sense.
   */
  Result<void> write(std::span<const uint8_t> picture, std::chrono::microseconds taken, bool key, std::shared_ptr<const void> keeper);
  /// Write the rest and close it.
  Result<void> finish() noexcept;

  /// Pictures that have been written.
  [[nodiscard]] uint64_t pictures() const noexcept;
  /// As far as they are in the file.
  [[nodiscard]] uint64_t bytes() const noexcept;
  /// From the first picture to the end of the last one.
  [[nodiscard]] std::chrono::microseconds length() const noexcept;

private:
  Result<void> write_rest();
  struct State;
  explicit Mp4File(std::unique_ptr<State> state) noexcept;
  std::unique_ptr<State> state_;
};

/// A file that is complete.
struct Recording {
  /// Where it is.
  std::string path;
  std::string why;                    ///< What trigger() was told; several with ", " between them.
  std::chrono::system_clock::time_point begin;
  /// How long it plays.
  std::chrono::microseconds length{0};
  /// Pictures in it.
  uint64_t pictures = 0;
  /// Bytes of the file.
  uint64_t bytes = 0;
};

/// Settings of a Recorder.
struct RecorderOptions {
  std::string directory = ".";        ///< Is made if it does not exist.
  std::string profile{};              ///< Of Live. Empty: its first.
  bool always = false;                ///< Control `always`.
  std::chrono::milliseconds before{5'000}; ///< Before a trigger. Up to a key more, as a file begins with one. Control `before`, in seconds.
  std::chrono::milliseconds after{5'000};  ///< After the last trigger. Control `after`.
  std::chrono::seconds piece{600};    ///< Then the next file begins, at a key.
  /// Of the recordings of this profile in the directory. The oldest are deleted when there are more. 0: no limit.
  uint64_t most_bytes = 0;
  std::size_t most_waiting = 64U << 20U; ///< Bytes for the disk. If there are more, pictures are left out up to the next key.
  std::function<void(const Recording &)> on_file{}; ///< One is finished. In a thread of the pool.
};

/// See the top of this file. The files are called `PROFILE-20261225-134502.123.mp4`, by the time (UTC) of the first picture.
class Recorder {
public:
  /// What it is given must live longer.
  Recorder(Live &live, OffloadPool &threads, RecorderOptions options);
  Recorder(const Recorder &) = delete;
  Recorder &operator=(const Recorder &) = delete;
  /// Waits for the disk.
  ~Recorder();

  /// Until stop(), or the end of Live. Once.
  /// @returns An error if there is no such profile, or no such directory. Troubles with the disk later do not end it: see error().
  Task<Result<void>> run();
  /// run() ends when the last file is complete.
  void stop() noexcept;

  /// Something has happened. The recording that is under way goes on for longer, otherwise there is a new one.
  void trigger(const std::string &why = {});

  /// What has happened so far.
  struct Numbers {
    /// Is a file being written?
    bool recording = false;
    uint64_t files = 0; ///< Finished.
    uint64_t pictures = 0; ///< Pictures in all files.
    uint64_t bytes = 0; ///< Bytes of all files.
    uint64_t lost = 0;         ///< Pictures that are missing, because of the disk.
    std::size_t in_memory = 0; ///< Bytes: from before, and for the disk.
  };
  /// The numbers so far.
  [[nodiscard]] Numbers numbers() const noexcept;
  /// What went wrong last with a file.
  [[nodiscard]] std::error_code error() const noexcept;
  /// `always`, `trigger`, `before`, `after`; to read `recording`, `files`, `lost`.
  [[nodiscard]] Controls &controls() noexcept;

private:
  struct State;
  std::shared_ptr<State> state_;
  Live &live_;
  OffloadPool &threads_;
};

} // namespace qbuem::video
