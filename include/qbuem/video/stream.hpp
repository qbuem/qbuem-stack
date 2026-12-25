#pragma once

/**
 * @file qbuem/video/stream.hpp
 * @brief Compress pictures, and give them to however many want to see them.
 * @ingroup qbuem_video
 *
 * @code
 * video::Broadcast live;
 * video::Streamer streamer(video::jpeg_encoder(80), live, threads);   // threads: an OffloadPool
 *
 *   .add([&](video::Frame f) { return streamer(std::move(f)); })     // a stage that lets the picture pass
 *
 * auto viewer = live.subscribe();                                     // one for each who looks
 * while (auto packet = co_await viewer.next()) send(packet->bytes);
 * @endcode
 *
 * Nobody waits for anybody: the pipeline goes on while a picture is compressed, a viewer that is slow misses pictures, and
 * without viewers nothing is compressed. For HTTP see web.hpp.
 */

#include <qbuem/core/offload_pool.hpp>
#include <qbuem/core/task.hpp>
#include <qbuem/pipeline/async_channel.hpp>
#include <qbuem/video/control.hpp>
#include <qbuem/video/frame.hpp>

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

namespace qbuem::video {

// ─── JPEG ─────────────────────────────────────────────────────────────────────

/// Baseline, with the colours at half the width and height. `quality` from 1 to 100. Replaces what is in `out`.
/// The colours are taken as BT.601, which is what JPEG means; those of BT.709 come out slightly wrong.
Result<void> encode_jpeg(const Frame &frame, int quality, std::vector<uint8_t> &out);
/// The size of a JPEG picture, and what decode_jpeg() makes of it: I420, or Gray.
Result<Format> jpeg_format(std::span<const uint8_t> jpeg);
/// @param out Of exactly that format. What is in it after an error is undefined.
/// `not_supported` for progressive ones, and other rare kinds. `bad_message` if it is damaged.
Result<void> decode_jpeg(std::span<const uint8_t> jpeg, Frame &out);

// ─── Encoders ─────────────────────────────────────────────────────────────────

/// A compressed picture.
struct Packet {
  std::vector<uint8_t> bytes{};
  uint64_t number = 0; ///< Of the frame.
  Frame::Clock::time_point taken{};
  bool key = true; ///< Can be understood without those before it.
};
using PacketPtr = std::shared_ptr<const Packet>;

/// For one thread at a time, but the controls are for all.
class Encoder {
public:
  Encoder() = default;
  Encoder(const Encoder &) = delete;
  Encoder &operator=(const Encoder &) = delete;
  virtual ~Encoder() = default;
  /// For HTTP, such as `image/jpeg`.
  [[nodiscard]] virtual std::string_view media_type() const noexcept = 0;
  virtual Result<void> encode(const Frame &frame, Packet &out) = 0;
  /// The next one must be a key: somebody new is looking.
  virtual void want_key() noexcept {}
  virtual Controls &controls() = 0;
};
/// With the control `quality`.
[[nodiscard]] std::unique_ptr<Encoder> jpeg_encoder(int quality = 80);

// ─── To everybody ─────────────────────────────────────────────────────────────

/// Gives each packet to all viewers. From any thread.
class Broadcast {
  struct Seat {
    explicit Seat(std::size_t capacity) : waiting(capacity) {}
    AsyncChannel<PacketPtr> waiting;
    bool lost = true; ///< Nothing makes sense before the next key. By the mutex of the broadcast.
    std::atomic<uint64_t> missed{0};
  };
  struct State {
    std::mutex mutex;
    std::vector<std::shared_ptr<Seat>> seats;
    bool closed = false;
    std::atomic<std::size_t> viewers{0};
    std::atomic<uint64_t> joined{0};
  };

public:
  /// One who looks, until this is destroyed. For one thread.
  class Viewer {
  public:
    Viewer(Viewer &&) noexcept = default;
    Viewer &operator=(Viewer &&o) noexcept;
    Viewer(const Viewer &) = delete;
    Viewer &operator=(const Viewer &) = delete;
    ~Viewer() { leave(); }

    /// `co_await` gives a std::optional: nothing when the broadcast is over.
    [[nodiscard]] auto next() noexcept { return seat_->waiting.recv(); }
    /// How many have been left out because this one was too slow.
    [[nodiscard]] uint64_t missed() const noexcept { return seat_->missed.load(std::memory_order_relaxed); }

  private:
    friend class Broadcast;
    Viewer(std::shared_ptr<State> state, std::shared_ptr<Seat> seat) noexcept : state_(std::move(state)), seat_(std::move(seat)) {}
    void leave() noexcept;
    std::shared_ptr<State> state_;
    std::shared_ptr<Seat> seat_;
  };

  Broadcast() : state_(std::make_shared<State>()) {}
  Broadcast(const Broadcast &) = delete;
  Broadcast &operator=(const Broadcast &) = delete;
  ~Broadcast() { close(); }

  /// @param waiting How many packets may wait for this one. When there are more, all of them are left out, up to the next
  ///                key. Little for what is live.
  [[nodiscard]] Viewer subscribe(std::size_t waiting = 2);
  void publish(PacketPtr packet);
  /// No more. Those that wait are given nothing.
  void close() noexcept;

  [[nodiscard]] std::size_t viewers() const noexcept { return state_->viewers.load(std::memory_order_relaxed); }
  /// How many have come, also those that have left.
  [[nodiscard]] uint64_t joined() const noexcept { return state_->joined.load(std::memory_order_relaxed); }

private:
  std::shared_ptr<State> state_;
};

/**
 * @brief Stage that lets pictures pass and gives a compressed copy to a Broadcast.
 *
 * It compresses in a thread of `threads`, one picture at a time. Pictures that come meanwhile are left out of the stream.
 * All that it is given must live longer. For one reactor.
 */
class Streamer {
public:
  Streamer(std::unique_ptr<Encoder> encoder, Broadcast &to, OffloadPool &threads);
  Streamer(const Streamer &) = delete;
  Streamer &operator=(const Streamer &) = delete;
  /// Waits for the picture that is being compressed.
  ~Streamer();

  /// Returns at once.
  Frame operator()(Frame frame);

  /// Those of the encoder.
  [[nodiscard]] Controls &controls() noexcept;
  [[nodiscard]] std::string_view media_type() const noexcept;
  /// Pictures that have been left out because one was still being compressed.
  [[nodiscard]] uint64_t skipped() const noexcept;
  /// What the encoder said last when it could not do it.
  [[nodiscard]] std::error_code error() const noexcept;

private:
  struct State;
  std::shared_ptr<State> state_;
  Broadcast &to_;
  OffloadPool &threads_;
};

} // namespace qbuem::video
