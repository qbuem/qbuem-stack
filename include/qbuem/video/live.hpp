#pragma once

/**
 * @file qbuem/video/live.hpp
 * @brief Live pictures in several qualities, for as many as there is room for, each with what its connection can take.
 * @ingroup qbuem_video
 *
 * @code
 * video::Live live(video::usual_profiles());             // high, mid, low; or your own list
 * video::LiveEncoder encoder(live, threads);             // threads: an OffloadPool
 *
 *   .add([&](video::Frame f) { return encoder(std::move(f)); })      // a stage that lets the picture pass
 *
 * auto viewer = live.join({.profile = "auto"});          // or "mid". An error if there is no room
 * while (auto message = co_await viewer->next()) send(message->bytes());
 * @endcode
 *
 * - Each profile is compressed once, however many look, and not at all while nobody does.
 * - Who has asked for "auto" gets the best profile that the connection can take, and another one when that changes.
 * - With a limit for the whole bandwidth, first all profiles get less, down to a half. Then nobody else is let in.
 * - All of it can be controlled while it runs: see Live::controls().
 *
 * For browsers see web_live.hpp. To have the viewers in other processes than the encoder see shared_live.hpp.
 */

#include <qbuem/core/offload_pool.hpp>
#include <qbuem/core/task.hpp>
#include <qbuem/video/control.hpp>
#include <qbuem/video/frame.hpp>
#include <qbuem/video/source.hpp>
#include <qbuem/video/stream.hpp>

#include <chrono>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace qbuem::video {

// ─── Profiles ─────────────────────────────────────────────────────────────────

/// A quality that viewers can have.
struct Profile {
  /// For JoinOptions::profile and the controls.
  std::string name;
  /// How it is compressed.
  Codec codec = Codec::Jpeg;
  uint32_t height = 480;            ///< The width follows. 0, or more than the source has: as the source.
  double fps = 30;                  ///< At most.
  double kbps = 2000;               ///< Aimed at. Jpeg: a guess, until it is measured.
  int quality = 75;                 ///< Jpeg.
  std::size_t most_viewers = 1000; ///< More are turned away.
  std::string encoder{};            ///< EncoderOptions::name. Empty: the first that can do it.
};
/// From words, as in a configuration or on a command line: `name=hd codec=h265 height=1080 fps=30 kbps=3000`. Also `quality`,
/// `most_viewers` and `encoder`. What is left out is as in Profile. `invalid_argument` for anything else.
[[nodiscard]] Result<Profile> profile_of(std::string_view text);
/// `high`, `mid` and `low` with 1080, 720 and 360 lines, and `mjpeg` with 480. Without an encoder for `codec` only that.
/// To offer several codecs join several lists, with names of their own: who joins gets the first codec that it can play.
[[nodiscard]] std::vector<Profile> usual_profiles(Codec codec = Codec::H264);

// ─── Which one ────────────────────────────────────────────────────────────────

/// Settings of a Ladder.
struct LadderOptions {
  std::chrono::milliseconds settle{2000};      ///< Not one step down after the other: the first must have had its effect.
  std::chrono::milliseconds up_after{10'000};  ///< So long without trouble, then a step up is tried.
  std::chrono::milliseconds up_most{160'000};  ///< Each try that fails doubles that, up to here.
};

/// Decides which of several qualities a connection can take. Only that: it knows no clock and no network.
class Ladder {
public:
  /// The clock is that of whoever calls it.
  using TimePoint = TimeSource::TimePoint;
  /// 0 is the best of `steps`, `at` is where it begins.
  Ladder(std::size_t steps, std::size_t at, const LadderOptions &options = {}) noexcept;
  /// Call it often. `trouble`: the connection does not keep up at the moment. @returns The step to use.
  std::size_t update(TimePoint now, bool trouble) noexcept;
  /// The step that was to be used cannot be: back to `at`, and a try up counts as failed.
  void refuse(std::size_t at, TimePoint now) noexcept;
  /// The step in use.
  [[nodiscard]] std::size_t at() const noexcept { return at_; }

private:
  void wait_longer() noexcept;
  LadderOptions options_;
  std::size_t steps_;
  std::size_t at_;
  std::chrono::milliseconds wait_;
  std::optional<TimePoint> changed_;
  TimePoint calm_since_;
  bool tried_ = false; ///< The last step was up, and nobody knows yet whether that was good.
};

// ─── Live ─────────────────────────────────────────────────────────────────────

/// A compressed picture with what a player needs to know, as it goes over the network:
/// `QV`, codec, flags (1: key), profile (4 bytes), number (8), when it was taken in microseconds since 1970 (8), width (2),
/// height (2), all of them little endian, and then the picture.
class LiveMessage {
public:
  /// Bytes before the picture.
  static constexpr std::size_t kHeader = 28;
  /// @param p As Live makes them.
  explicit LiveMessage(PacketPtr p) noexcept : packet_(std::move(p)) {}
  /// All of it, to be sent.
  [[nodiscard]] std::span<const uint8_t> bytes() const noexcept { return packet_->bytes; }
  /// The compressed picture.
  [[nodiscard]] std::span<const uint8_t> picture() const noexcept { return bytes().subspan(kHeader); }
  /// The number of the picture.
  [[nodiscard]] uint64_t number() const noexcept { return packet_->number; }
  /// Can it be understood without those before it?
  [[nodiscard]] bool key() const noexcept { return packet_->key; }
  /// How it is compressed.
  [[nodiscard]] Codec codec() const noexcept { return static_cast<Codec>(packet_->bytes[2]); }
  /// Which one of Live::profiles().
  [[nodiscard]] std::size_t profile() const noexcept { return packet_->bytes[4]; }
  /// When it was taken, since 1970.
  [[nodiscard]] std::chrono::microseconds taken() const noexcept { return std::chrono::microseconds(static_cast<int64_t>(read(16, 8))); }
  /// 0 if who has compressed it did not say.
  [[nodiscard]] uint32_t width() const noexcept { return static_cast<uint32_t>(read(24, 2)); }
  /// 0 if who has compressed it did not say.
  [[nodiscard]] uint32_t height() const noexcept { return static_cast<uint32_t>(read(26, 2)); }

private:
  [[nodiscard]] uint64_t read(std::size_t at, std::size_t n) const noexcept {
    uint64_t v = 0;
    while (n-- > 0) v = v << 8U | packet_->bytes[at + n];
    return v;
  }
  PacketPtr packet_;
};

/// Settings of a Live.
struct LiveOptions {
  double most_mbps = 0; ///< For all viewers together. 0: no limit. Control `most_mbps`.
  std::shared_ptr<TimeSource> time{}; ///< Null: system_time().
};

/// What a viewer wants.
struct JoinOptions {
  std::string profile = "auto";  ///< Or the name of one, which it stays with.
  uint32_t height = 0;           ///< "auto": no more lines than needed for so many. 0: as many as there are.
  /// "auto": what the player can do. Empty: everything. Of the profiles for these the first one says which codec it is.
  std::vector<Codec> codecs{};
  /// The player answers each message: Viewer::acknowledge(). Then the network is seen at once, and not only when all buffers
  /// on the way are full.
  bool acknowledges = false;
  std::chrono::milliseconds late{400}; ///< An answer that comes so much later than the fastest one is trouble.
  /// With `acknowledges`: who has not answered for so long has gone, and next() ends. A connection can break without a word.
  std::chrono::nanoseconds gone = std::chrono::seconds(10);
  /// For "auto": when to change.
  LadderOptions ladder{};
  /// In this process and not over the network, such as a Recorder: no limit counts it, and it is not among the viewers.
  bool local = false;
};

/// The qualities and who looks at them. From any thread.
class Live {
public:
  /// Most profiles that there can be.
  static constexpr std::size_t kMostProfiles = 16;

  /// @throws std::invalid_argument without profiles, with too many, or with two of the same name.
  explicit Live(std::vector<Profile> profiles, const LiveOptions &options = {});
  Live(const Live &) = delete;
  Live &operator=(const Live &) = delete;
  /// Ends all viewers. They may live longer.
  ~Live();

  class Viewer;
  /// `no_such_file_or_directory` if there is no such profile, `device_or_resource_busy` if there is no room,
  /// `not_supported` if there is nothing that the player can do.
  Result<Viewer> join(const JoinOptions &options = {});
  /// No more. next() of all viewers gives nothing.
  void close() noexcept;

  /// As they are now.
  [[nodiscard]] std::vector<Profile> profiles() const;
  /// What happens in a profile.
  struct Numbers {
    /// Who look at it now.
    std::size_t viewers = 0;
    double kbps = 0; ///< Of one viewer, over the last second or so.
    double fps = 0; ///< Pictures in a second, over the last second or so.
    uint64_t pictures = 0; ///< Pictures so far.
    uint64_t skipped = 0; ///< Because the one before was still being compressed.
  };
  /// Those of a profile.
  [[nodiscard]] Numbers numbers(std::size_t profile) const;
  /// Of all profiles.
  [[nodiscard]] std::size_t viewers() const noexcept;
  /// How many have been turned away.
  [[nodiscard]] uint64_t refused() const noexcept;
  /// 1, or less while the limit makes all profiles smaller: 0.5 to 1.
  [[nodiscard]] double squeezed() const noexcept;
  /// `most_mbps`, and for each profile `NAME.on`, `.fps`, `.kbps` or `.quality`, `.most_viewers`; to read `.viewers`, `.kbps_now`, `.fps_now`.
  [[nodiscard]] Controls &controls() noexcept;
  /// All of that, for a page.
  [[nodiscard]] std::string json() const;

  // For what fills it: LiveEncoder, or a source of your own.

  /// Whether anybody looks.
  [[nodiscard]] bool is_wanted(std::size_t profile) const noexcept;
  /// Whether somebody needs a key. Asks once.
  [[nodiscard]] bool take_key_wish(std::size_t profile) noexcept;
  /// The next picture is to be a key.
  void want_key(std::size_t profile) noexcept;
  /// `packet` has the compressed picture only. For each profile one thread at a time.
  void publish(std::size_t profile, std::shared_ptr<Packet> packet);
  /// A picture was left out because the one before was still being compressed.
  void count_skipped(std::size_t profile) noexcept;

  // For shared_live.hpp.

  /// Gets every message, in the thread that publishes it.
  void set_tap(std::function<void(std::size_t profile, const PacketPtr &message)> tap);
  /// Somebody elsewhere looks at these (a bit for each) until then.
  void want_for_others(uint64_t profiles, TimeSource::TimePoint until) noexcept;
  /// `message` as it came out of another Live.
  void pass_on(std::size_t profile, PacketPtr message);

private:
  struct State;
  std::shared_ptr<State> state_;
};

/// One who looks. For one thread.
class Live::Viewer {
public:
  Viewer(Viewer &&) noexcept;
  Viewer &operator=(Viewer &&) noexcept;
  Viewer(const Viewer &) = delete;
  Viewer &operator=(const Viewer &) = delete;
  ~Viewer();

  /// Nothing at the end, and when its profile is switched off and it does not want another one.
  /// Pictures that the connection cannot take are left out, up to the next key.
  Task<std::optional<LiveMessage>> next();
  /// The same, but also nothing if there is none for about so long. Then is_over() is false.
  Task<std::optional<LiveMessage>> next_for(std::chrono::nanoseconds patience);
  /// next() has given nothing, and will not give anything any more.
  [[nodiscard]] bool is_over() const noexcept;
  /// The player has got that message.
  void acknowledge(uint64_t number) noexcept;
  /// Another profile, or "auto". Errors as for join(); it stays where it is then.
  Result<void> choose(const std::string &profile);

  /// The one it gets now, of Live::profiles().
  [[nodiscard]] std::size_t profile() const noexcept;
  /// Pictures left out for this one.
  [[nodiscard]] uint64_t missed() const noexcept;
  /// How long the last answer took.
  [[nodiscard]] std::chrono::milliseconds round_trip() const noexcept;

private:
  friend class Live;
  struct Self;
  explicit Viewer(std::unique_ptr<Self> self) noexcept;
  std::unique_ptr<Self> self_;
};

/**
 * @brief Stage that lets pictures pass, and compresses them for all profiles that somebody looks at.
 *
 * Each profile has a thread of `threads` at a time, and leaves out pictures while it is busy. For one reactor. What it is
 * given must live longer.
 */
class LiveEncoder {
public:
  /// Makes the encoder of a profile.
  using Maker = std::function<Result<std::unique_ptr<Encoder>>(const Profile &)>;
  /// @param maker For an encoder of your own. Its controls `kbps` and `fps`, or `quality`, are set if it has them.
  LiveEncoder(Live &live, OffloadPool &threads, Maker maker = {});
  LiveEncoder(const LiveEncoder &) = delete;
  LiveEncoder &operator=(const LiveEncoder &) = delete;
  /// Waits for those that are being compressed.
  ~LiveEncoder();

  /// Returns at once.
  Frame operator()(Frame frame);
  /// What went wrong last.
  [[nodiscard]] std::error_code error() const noexcept;

private:
  struct Lane;
  struct State;
  std::shared_ptr<State> state_;
  Live &live_;
  OffloadPool &threads_;
};

} // namespace qbuem::video
