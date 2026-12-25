#pragma once

/**
 * @file qbuem/video/shared_live.hpp
 * @brief The compressed pictures of one process, for viewers in many others.
 * @ingroup qbuem_video
 *
 * @code
 * // The process that has the camera and compresses
 * auto out = video::SharedLiveOutput::create("front", live);
 * dispatcher.spawn(out->run());
 *
 * // Each process that serves viewers. If one of them crashes, nobody else notices.
 * auto in = video::SharedLive::open("front");
 * dispatcher.spawn(in->run());
 * video::serve_live(app, "/live", in->live());
 * @endcode
 *
 * Nothing is compressed twice, and a profile that nobody looks at in any process is not compressed at all. How many viewers
 * there may be, and how much they may use, is decided in each process for itself.
 */

#include <qbuem/core/task.hpp>
#include <qbuem/video/live.hpp>

#include <cstdint>
#include <memory>
#include <string_view>

namespace qbuem::video {

/// Gives what a Live publishes to other processes.
class SharedLiveOutput {
public:
  /// @param name At most 23 characters on macOS, no '/'.
  /// @param bytes How much there is room for. Who is further behind misses pictures, up to the next key.
  /// Takes the place of one that has ended. `address_in_use` if that still runs. `live` must live longer.
  static Result<SharedLiveOutput> create(std::string_view name, Live &live, std::size_t bytes = std::size_t{8} << 20);
  SharedLiveOutput(SharedLiveOutput &&) noexcept;
  SharedLiveOutput &operator=(SharedLiveOutput &&) noexcept;
  SharedLiveOutput(const SharedLiveOutput &) = delete;
  SharedLiveOutput &operator=(const SharedLiveOutput &) = delete;
  /// The others wait for the next one of that name.
  ~SharedLiveOutput();

  /// Listens to what the others want, until stop(). Without it nothing is compressed for them.
  Task<void> run();
  /// From any thread.
  void stop() noexcept;

private:
  struct State;
  explicit SharedLiveOutput(std::shared_ptr<State> state) noexcept;
  std::shared_ptr<State> state_;
};

/// A Live whose pictures come from another process.
class SharedLive {
public:
  /// `no_such_file_or_directory` if there has never been a SharedLiveOutput of that name.
  static Result<SharedLive> open(std::string_view name, const LiveOptions &options = {});
  SharedLive(SharedLive &&) noexcept;
  SharedLive &operator=(SharedLive &&) noexcept;
  SharedLive(const SharedLive &) = delete;
  SharedLive &operator=(const SharedLive &) = delete;
  ~SharedLive();

  /// With the profiles of the other process. Join it, and limit it, as any other.
  [[nodiscard]] Live &live() noexcept;
  /// Receives, until stop(). If the other process ends it waits for the next one. If that has other profiles this ends, with
  /// the viewers, and `errc::protocol_error`: open it again.
  Task<Result<void>> run();
  /// From any thread.
  void stop() noexcept;
  /// Pieces that were lost because this process was too slow.
  [[nodiscard]] uint64_t lost() const noexcept;

private:
  struct State;
  explicit SharedLive(std::shared_ptr<State> state) noexcept;
  std::shared_ptr<State> state_;
};

} // namespace qbuem::video
