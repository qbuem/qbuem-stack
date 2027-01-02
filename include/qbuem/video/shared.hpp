#pragma once

/**
 * @file qbuem/video/shared.hpp
 * @brief Pictures from one process to another, through shared memory and without copying.
 * @ingroup qbuem_video
 *
 * @code
 * // The process with the camera
 * auto out = video::SharedOutput::create("front", {1280, 720, video::Pixels::Nv12});
 * out->send(frame);
 *
 * // The process that looks. Everything else is as with a camera.
 * auto source = video::open("shm:front");
 * @endcode
 *
 * One process sends and one receives; for more use one SharedOutput for each. The sender never waits: if there is no room, the
 * oldest picture that the receiver has not taken is dropped. If it has all of them in use, the new one is. If the receiver ends or crashes, what it had is free again, and another one can come.
 */

#include <qbuem/common.hpp>
#include <qbuem/video/frame.hpp>

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

namespace qbuem::video {

/// For one thread at a time; its pictures are for all.
class SharedOutput {
public:
  /// @param pictures How many there is room for, 2 to FramePool::kMost.
  /// Takes the place of what a process has left that was not ended properly. `device_or_resource_busy` if it still runs.
  static Result<SharedOutput> create(std::string_view name, const Format &format, uint32_t pictures = 8);
  SharedOutput(SharedOutput &&) noexcept = default;
  SharedOutput &operator=(SharedOutput &&) noexcept = default;
  SharedOutput(const SharedOutput &) = delete;
  SharedOutput &operator=(const SharedOutput &) = delete;
  /// The receiver gets what has been sent, and then the end.
  ~SharedOutput() = default;

  /// Memory that the other process sees. What is written there need not be copied by send(). Drops the oldest picture that waits if there
  /// is no other. Empty if the receiver has all of them in use.
  [[nodiscard]] Frame room() noexcept;
  /// False if nobody receives, there is no room, or the format is another one. Copies, unless the picture is from room();
  /// do not change that any more then.
  bool send(const Frame &frame) noexcept;

  /// Does somebody have it open?
  [[nodiscard]] bool has_receiver() const noexcept;
  /// What all pictures have.
  [[nodiscard]] const Format &format() const noexcept;
  /// Pictures that have been dropped since there was no room.
  [[nodiscard]] uint64_t dropped() const noexcept;

private:
  struct State;
  bool drop_oldest() noexcept;
  explicit SharedOutput(std::shared_ptr<State> state) noexcept : state_(std::move(state)) {}
  std::shared_ptr<State> state_;
};

} // namespace qbuem::video
