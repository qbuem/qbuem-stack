#pragma once

/**
 * @file qbuem/video/frame.hpp
 * @brief A picture that many can look at without copying it, and memory for pictures.
 * @defgroup qbuem_video Video
 *
 * Link to `qbuem-stack::video`.
 *
 * A Frame is a handle: copying one costs an atomic increment, whatever the size of the picture. When the last handle is
 * gone the memory goes back to where it came from: to a FramePool, to the driver of the camera, or to another process.
 * So send the same Frame to a neural network, to an encoder and to a recorder, and none of them copies anything.
 */

#include <qbuem/common.hpp>

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <format>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>

namespace qbuem::video {

/// How the pixels lie in memory.
enum class Pixels : uint8_t {
  Gray, ///< 1 byte each.
  I420, ///< Gray, then the colours in two planes of half the width and height.
  Nv12, ///< Gray, then the colours in one plane of half the height, Cb and Cr by turns. What cameras and decoders like.
  Yuyv, ///< Y Cb Y Cr for two pixels. What simple USB cameras send.
  Rgb,  ///< 3 bytes each.
  Bgra, ///< 4 bytes each.
  Jpeg, ///< Compressed. One plane with one row; see decode_jpeg() in stream.hpp.
};
/// In lower case, such as "nv12".
[[nodiscard]] std::string_view name_of(Pixels p) noexcept;
/// The other way. `invalid_argument` if there is none of that name.
[[nodiscard]] Result<Pixels> pixels_of(std::string_view name) noexcept;

/// Size and pixels of a picture.
struct Format {
  /// In pixels.
  uint32_t width = 0;
  /// In pixels.
  uint32_t height = 0;
  /// How they are stored.
  Pixels pixels = Pixels::Nv12;

  /// The largest width and height.
  static constexpr uint32_t kLargest = 16384;
  bool operator==(const Format &) const = default;
  /// Not empty, not larger than kLargest, and an even width for Yuyv.
  [[nodiscard]] bool valid() const noexcept;
  /// Without gaps between the rows. For Jpeg the most that a picture may have.
  [[nodiscard]] std::size_t bytes() const noexcept;
  /// How many pieces of memory it consists of.
  [[nodiscard]] int planes() const noexcept { return pixels == Pixels::I420 ? 3 : pixels == Pixels::Nv12 ? 2 : 1; }
};

/// Rows of bytes, `stride` apart.
template <typename Byte>
struct BasicPlane {
  /// The first row.
  Byte *data = nullptr;
  /// Bytes from one row to the next.
  std::size_t stride = 0;
  /// Bytes of a row that belong to the picture.
  uint32_t row_bytes = 0;
  /// How many there are.
  uint32_t rows = 0;

  /// A row, from 0.
  [[nodiscard]] Byte *row(std::size_t y) const noexcept { return data + y * stride; }
};
/// One that can be written.
using Plane = BasicPlane<uint8_t>;
/// One that can only be read.
using ConstPlane = BasicPlane<const uint8_t>;

/// A part of a picture, in pixels.
struct Rect {
  /// From the left.
  uint32_t x = 0;
  /// From above.
  uint32_t y = 0;
  /// To the right.
  uint32_t width = 0;
  /// Downwards.
  uint32_t height = 0;
  bool operator==(const Rect &) const = default;
};

/// Counts the handles of some memory. For sources of your own: give the memory back in release().
class Buffer {
public:
  /// @param shared Somebody that is not known here may look at it, too, so nobody may write into it.
  explicit Buffer(bool shared = false) noexcept : shared_(shared) {}
  Buffer(const Buffer &) = delete;
  Buffer &operator=(const Buffer &) = delete;

protected:
  ~Buffer() = default;
  /// The last handle is gone. Called by whichever thread had it. May destroy the buffer.
  virtual void release() noexcept = 0;

private:
  friend class Frame;
  std::atomic<uint32_t> users_{0};
  const bool shared_;
};

/// A picture. Different handles of the same one may be used by different threads.
class Frame {
public:
  /// For `taken`.
  using Clock = std::chrono::steady_clock;
  /// Most planes that a picture has.
  static constexpr std::size_t kPlanes = 3;

  Frame() = default;
  /// For sources: the first handle. The buffer must not have another one.
  Frame(Buffer &buffer, Format format, const std::array<Plane, kPlanes> &planes) noexcept
      : buffer_(&buffer), format_(format), planes_(planes) {
    buffer.users_.store(1, std::memory_order_relaxed);
  }
  Frame(const Frame &o) noexcept
      : number(o.number), taken(o.taken), full_range(o.full_range), standby(o.standby), buffer_(o.buffer_), format_(o.format_), planes_(o.planes_) {
    if (buffer_ != nullptr) buffer_->users_.fetch_add(1, std::memory_order_relaxed);
  }
  Frame(Frame &&o) noexcept
      : number(o.number), taken(o.taken), full_range(o.full_range), standby(o.standby), buffer_(std::exchange(o.buffer_, nullptr)),
        format_(o.format_), planes_(o.planes_) {}
  Frame &operator=(Frame o) noexcept {
    number = o.number;
    taken = o.taken;
    full_range = o.full_range;
    standby = o.standby;
    std::swap(buffer_, o.buffer_);
    format_ = o.format_;
    planes_ = o.planes_;
    return *this;
  }
  ~Frame() { reset(); }

  /// Is there a picture?
  [[nodiscard]] explicit operator bool() const noexcept { return buffer_ != nullptr; }
  /// Let go of the picture.
  void reset() noexcept {
    if (Buffer *b = std::exchange(buffer_, nullptr); b != nullptr && b->users_.fetch_sub(1, std::memory_order_acq_rel) == 1) b->release();
  }

  /// Size and pixels.
  [[nodiscard]] const Format &format() const noexcept { return format_; }
  /// In pixels.
  [[nodiscard]] uint32_t width() const noexcept { return format_.width; }
  /// In pixels.
  [[nodiscard]] uint32_t height() const noexcept { return format_.height; }
  /// How they are stored.
  [[nodiscard]] Pixels pixels() const noexcept { return format_.pixels; }
  /// One of its planes, to be read.
  [[nodiscard]] ConstPlane plane(std::size_t i = 0) const noexcept {
    const Plane &p = planes_[i];
    return {.data = p.data, .stride = p.stride, .row_bytes = p.row_bytes, .rows = p.rows};
  }
  /// To write. Only while nobody else looks at it: see unique().
  [[nodiscard]] Plane edit(std::size_t i = 0) noexcept { return planes_[i]; }
  /// No other handle has this picture, and no other process.
  [[nodiscard]] bool unique() const noexcept { return buffer_ != nullptr && !buffer_->shared_ && buffer_->users_.load(std::memory_order_acquire) == 1; }

  /// A part of the picture, without copying. The corner is moved to an even place if the colours need it.
  /// `invalid_argument` if it is not inside, or for Jpeg.
  [[nodiscard]] Result<Frame> crop(Rect r) const;

  uint64_t number = 0;        ///< Counted by the source. A gap means that pictures were lost.
  Clock::time_point taken{};  ///< When the picture was taken, or as near to that as the source knows.
  bool full_range = false;    ///< Black is 0 and white 255, not 16 and 235. Of no meaning for Rgb and Bgra.
  bool standby = false;       ///< Not from the source, which gives nothing: see with_standby(). Nothing to be found in it.

private:
  Buffer *buffer_ = nullptr;
  Format format_{};
  std::array<Plane, kPlanes> planes_{};
};

/// The planes of a picture that lies at `memory` without gaps. Null: their distances from the beginning.
[[nodiscard]] std::array<Plane, Frame::kPlanes> planes_at(uint8_t *memory, const Format &format) noexcept;
/// The same with rows of the first plane `stride` bytes apart, as drivers do it.
[[nodiscard]] std::array<Plane, Frame::kPlanes> planes_at(uint8_t *memory, const Format &format, std::size_t stride) noexcept;

/**
 * @brief Memory for some pictures, allocated once. May be used by several threads.
 *
 * The memory lives as long as the pool or one of its pictures. Each picture begins at a page, so a GPU can use it where
 * it is.
 */
class FramePool {
public:
  /// Most pictures that a pool can have.
  static constexpr std::size_t kMost = 64;

  /// @param count At most kMost.
  static Result<FramePool> make(Format format, std::size_t count);
  /// In memory of your own, such as shared memory. `keep` is held as long as it is used.
  /// `invalid_argument` if it has less than `count * bytes_each(format)` bytes.
  static Result<FramePool> over(Format format, std::span<std::byte> memory, std::size_t count, std::shared_ptr<const void> keep = {});
  /// Whole pages.
  [[nodiscard]] static std::size_t bytes_each(const Format &format) noexcept;

  /// Empty if all are in use. What it holds is what the last one has left.
  [[nodiscard]] Frame try_get() const noexcept;
  /// Wait for one. Blocks, so not in a reactor. Empty after close().
  [[nodiscard]] Frame get() const;
  /// Nobody gets one any more.
  void close() const noexcept;

  /// Of all its pictures.
  [[nodiscard]] const Format &format() const noexcept;
  /// Pictures that it has, free or not.
  [[nodiscard]] std::size_t count() const noexcept;
  /// Of interest for statistics only.
  [[nodiscard]] std::size_t free() const noexcept;
  /// Which one of the pool it is, from 0, or -1 if it is not from here. For memory that has been prepared for each,
  /// such as a context of accel::Engine.
  [[nodiscard]] int index_of(const Frame &frame) const noexcept;

private:
  struct State;
  explicit FramePool(std::shared_ptr<State> state) noexcept : state_(std::move(state)) {}
  std::shared_ptr<State> state_;
};

} // namespace qbuem::video

/// "1280x720 nv12". With width and alignment as for text.
template <>
struct std::formatter<qbuem::video::Format> : std::formatter<std::string> {
  /// For std::format().
  template <typename Context>
  auto format(const qbuem::video::Format &f, Context &ctx) const {
    return std::formatter<std::string>::format(std::format("{}x{} {}", f.width, f.height, name_of(f.pixels)), ctx);
  }
};
