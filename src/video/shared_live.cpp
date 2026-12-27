// Three things in shared memory: what profiles there are, the pictures in pieces, and what the others want.

#include <qbuem/video/shared_live.hpp>

#include "internal.hpp"

#include <qbuem/core/awaiters.hpp>
#include <qbuem/core/cancel.hpp>
#include <qbuem/shm/shm_broadcast.hpp>
#include <qbuem/shm/shm_channel.hpp>
#include <qbuem/shm/shm_segment.hpp>

#include <algorithm>
#include <cstring>

namespace qbuem::video {

using detail::failed;
using namespace std::chrono_literals;

namespace {

constexpr uint64_t kMagic = 0x3130'4556'494C'5651; // changes with the layout

struct ProfileNote {
  std::array<char, 32> name;
  uint32_t codec;
  uint32_t height;
  double fps;
  double kbps;
  int32_t quality;
  uint32_t most_viewers;
};
struct About {
  std::atomic<uint64_t> magic; ///< Written last.
  uint64_t count;
  std::array<ProfileNote, Live::kMostProfiles> profiles;
};

/// A part of a message.
struct Piece {
  static constexpr std::size_t kBytes = 2016;
  uint64_t number;
  uint32_t profile;
  uint32_t size; ///< Of the whole.
  uint32_t at;
  uint32_t key;
  std::array<uint8_t, kBytes> bytes;
};

struct Wish {
  uint64_t looked_at; ///< A bit for each profile.
  uint64_t keys;
};

std::string about_name(std::string_view name) { return "ql." + std::string(name); }
std::string pieces_name(std::string_view name) { return "qp." + std::string(name); }
std::string wishes_name(std::string_view name) { return "qw." + std::string(name); }

constexpr auto kWishLasts = 2s; ///< Then the process that had it has ended.
constexpr auto kWishAgain = 500ms;
constexpr std::size_t kMostBytes = std::size_t{64} << 20; ///< Of one picture.

void describe(const Live &live, About &a) {
  a.profiles = {};
  const auto all = live.profiles();
  a.count = all.size();
  for (std::size_t i = 0; i < all.size(); ++i) {
    const Profile &p = all[i];
    ProfileNote &n = a.profiles[i];
    p.name.copy(n.name.data(), n.name.size() - 1);
    n.codec = static_cast<uint32_t>(p.codec);
    n.height = p.height;
    n.fps = p.fps;
    n.kbps = p.kbps;
    n.quality = p.quality;
    n.most_viewers = static_cast<uint32_t>(p.most_viewers);
  }
}

/// Nothing if it makes no sense.
std::vector<Profile> understand(const About &about) {
  std::vector<Profile> all;
  if (about.magic.load() != kMagic || about.count == 0 || about.count > Live::kMostProfiles) return all;
  for (std::size_t i = 0; i < about.count; ++i) {
    const ProfileNote &n = about.profiles[i];
    if (n.codec > static_cast<uint32_t>(Codec::Av1)) return {};
    all.push_back({.name = std::string(n.name.data(), ::strnlen(n.name.data(), n.name.size())),
                   .codec = static_cast<Codec>(n.codec),
                   .height = n.height,
                   .fps = n.fps,
                   .kbps = n.kbps,
                   .quality = n.quality,
                   .most_viewers = n.most_viewers});
  }
  return all;
}
/// What a player must know. The rest can change while it runs.
bool are_same(const std::vector<Profile> &a, const std::vector<Profile> &b) {
  return std::ranges::equal(a, b, [](const Profile &x, const Profile &y) { return x.name == y.name && x.codec == y.codec && x.height == y.height; });
}

} // namespace

// ─── The one that has them ────────────────────────────────────────────────────

struct SharedLiveOutput::State {
  Live *live = nullptr;
  shm::SHMSegment about;
  std::mutex mutex; ///< Profiles are published by several threads, and there is one ring.
  shm::SHMPublisher<Piece>::Ptr pieces;
  shm::SHMChannel<Wish>::Ptr wishes;
  std::atomic<bool> stopped{false};

  void send(std::size_t profile, const PacketPtr &message) {
    const auto &all = message->bytes;
    Piece p;
    p.number = message->number;
    p.profile = static_cast<uint32_t>(profile);
    p.size = static_cast<uint32_t>(all.size());
    p.key = message->key ? 1 : 0;
    const std::scoped_lock lock(mutex);
    for (std::size_t at = 0; at < all.size(); at += Piece::kBytes) {
      p.at = static_cast<uint32_t>(at);
      const std::size_t n = std::min(Piece::kBytes, all.size() - at);
      std::memcpy(p.bytes.data(), all.data() + at, n);
      if (n < Piece::kBytes) std::memset(p.bytes.data() + n, 0, Piece::kBytes - n);
      pieces->publish(p);
    }
  }
};

SharedLiveOutput::SharedLiveOutput(std::shared_ptr<State> state) noexcept : state_(std::move(state)) {}
SharedLiveOutput::SharedLiveOutput(SharedLiveOutput &&) noexcept = default;
SharedLiveOutput &SharedLiveOutput::operator=(SharedLiveOutput &&o) noexcept {
  std::swap(state_, o.state_);
  return *this;
}
SharedLiveOutput::~SharedLiveOutput() {
  if (!state_) return;
  stop(); // The tap stays, and does nothing without the state: there may be another output's by now.
}

Result<SharedLiveOutput> SharedLiveOutput::create(std::string_view name, Live &live, std::size_t bytes) {
  if (name.empty() || bytes < sizeof(Piece) || std::ranges::any_of(live.profiles(), [](const Profile &p) { return p.name.size() >= 32; }))
    return failed(std::errc::invalid_argument);
  auto s = std::make_shared<State>();
  s->live = &live;
  auto pieces = shm::SHMPublisher<Piece>::create(pieces_name(name), bytes / sizeof(Piece)); // only one can have it
  if (!pieces) return std::unexpected(pieces.error());
  s->pieces = std::move(*pieces);
  auto wishes = shm::SHMChannel<Wish>::open_or_create(wishes_name(name), 256);
  if (!wishes) return std::unexpected(wishes.error());
  s->wishes = std::move(*wishes);
  auto about = shm::SHMSegment::open(about_name(name));
  if (!about || about->size() < sizeof(About)) { // none, or somebody was killed who made it: we are the only one now
    (void)shm::SHMSegment::unlink(about_name(name));
    about = shm::SHMSegment::create(about_name(name), sizeof(About));
  }
  if (!about) return std::unexpected(about.error());
  s->about = std::move(*about);
  auto *a = static_cast<About *>(s->about.base());
  a->magic.store(0);
  describe(live, *a);
  a->magic.store(kMagic);
  live.set_tap([weak = std::weak_ptr(s)](std::size_t profile, const PacketPtr &message) {
    if (const auto state = weak.lock()) state->send(profile, message);
  });
  return SharedLiveOutput(std::move(s));
}

Task<void> SharedLiveOutput::run() {
  const auto s = state_;
  const std::size_t count = s->live->profiles().size();
  while (!s->stopped) {
    auto coming = s->wishes->recv();
    const auto wish = co_await coming;
    if (!wish) break;
    const Wish w = *wish->get();
    s->live->want_for_others(w.looked_at, std::chrono::steady_clock::now() + kWishLasts);
    for (std::size_t i = 0; i < count; ++i)
      if ((w.keys >> i & 1) != 0) s->live->want_key(i);
  }
}

void SharedLiveOutput::stop() noexcept {
  state_->stopped = true;
  state_->wishes->stop();
}

// ─── Those that want them ─────────────────────────────────────────────────────

struct SharedLive::State {
  shm::SHMSegment about;
  shm::SHMSubscriber<Piece>::Ptr pieces;
  shm::SHMChannel<Wish>::Ptr wishes;
  std::unique_ptr<Live> live;
  std::vector<Profile> profiles;
  std::stop_source stopping;
  std::atomic<uint64_t> lost{0};

  struct Message {
    std::shared_ptr<Packet> packet;
    std::size_t have = 0;
    bool broken = true; ///< Something is missing: only a key makes sense.
  };
  std::array<Message, Live::kMostProfiles> coming;

  void take(const Piece &p) {
    if (p.profile >= profiles.size() || p.size > kMostBytes || p.size < LiveMessage::kHeader) return;
    Message &m = coming[p.profile];
    if (p.at == 0) {
      if (m.packet) m.broken = true; // the end of the one before never came
      m.packet = std::make_shared<Packet>();
      m.packet->number = p.number;
      m.packet->key = p.key != 0;
      m.packet->taken = Frame::Clock::now();
      m.packet->bytes.reserve(p.size);
      m.have = 0;
    }
    if (!m.packet || m.packet->number != p.number || p.at != m.have) {
      m.packet = nullptr;
      m.broken = true;
      return;
    }
    const std::size_t n = std::min<std::size_t>(Piece::kBytes, p.size - p.at);
    m.packet->bytes.insert(m.packet->bytes.end(), p.bytes.begin(), p.bytes.begin() + static_cast<std::ptrdiff_t>(n));
    m.have += n;
    if (m.have < p.size) return;
    const auto whole = std::exchange(m.packet, nullptr);
    if (m.broken && !whole->key) {
      live->want_key(p.profile);
      return;
    }
    m.broken = false;
    live->pass_on(p.profile, whole);
  }

  static Task<void> receive(State &s, std::stop_token stopping) { // NOLINT(performance-unnecessary-value-param)
    uint64_t before = 0;
    while (!stopping.stop_requested()) {
      auto next = s.pieces->recv();
      const auto piece = co_await next;
      if (!piece) break;
      if (const uint64_t lost = s.pieces->lost(); lost != before) {
        s.lost = before = lost;
        for (Message &m : s.coming) {
          m.packet = nullptr;
          m.broken = true;
        }
      }
      try {
        s.take(*piece);
      } catch (const std::bad_alloc &) { // the next key makes it whole again
        if (piece->profile < s.coming.size()) s.coming[piece->profile] = {};
      }
    }
  }
};

SharedLive::SharedLive(std::shared_ptr<State> state) noexcept : state_(std::move(state)) {}
SharedLive::SharedLive(SharedLive &&) noexcept = default;
SharedLive &SharedLive::operator=(SharedLive &&) noexcept = default;
SharedLive::~SharedLive() {
  if (state_) stop();
}

Result<SharedLive> SharedLive::open(std::string_view name, const LiveOptions &options) {
  auto s = std::make_shared<State>();
  auto about = shm::SHMSegment::open(about_name(name));
  if (!about) return std::unexpected(about.error());
  if (about->size() < sizeof(About)) return failed(std::errc::bad_message);
  s->about = std::move(*about);
  s->profiles = understand(*static_cast<const About *>(s->about.base()));
  if (s->profiles.empty()) return failed(std::errc::bad_message);
  auto pieces = shm::SHMSubscriber<Piece>::open(pieces_name(name));
  if (!pieces) return std::unexpected(pieces.error());
  s->pieces = std::move(*pieces);
  auto wishes = shm::SHMChannel<Wish>::open(wishes_name(name));
  if (!wishes) return std::unexpected(wishes.error());
  s->wishes = std::move(*wishes);
  try {
    s->live = std::make_unique<Live>(s->profiles, options);
  } catch (const std::invalid_argument &) {
    return failed(std::errc::bad_message);
  }
  return SharedLive(std::move(s));
}

Live &SharedLive::live() noexcept { return *state_->live; }
uint64_t SharedLive::lost() const noexcept { return state_->lost; }
void SharedLive::stop() noexcept {
  state_->stopping.request_stop();
  state_->pieces->stop();
}

Task<Result<void>> SharedLive::run() {
  const auto s = state_;
  const auto stopping = s->stopping.get_token();
  auto receiving = State::receive(*s, stopping);
  (void)receiving.start();
  // What is wanted here: at once when it changes, and again and again, since nobody tells the other when this process ends.
  uint64_t told = 0;
  auto last = std::chrono::steady_clock::time_point{};
  Result<void> result;
  while (!stopping.stop_requested()) {
    Wish w{};
    for (std::size_t i = 0; i < s->profiles.size(); ++i) {
      if (!s->live->is_wanted(i)) continue;
      w.looked_at |= uint64_t{1} << i;
      if (s->live->take_key_wish(i)) w.keys |= uint64_t{1} << i;
    }
    const auto now = std::chrono::steady_clock::now();
    const bool again = now - last >= kWishAgain;
    if (w.keys != 0 || w.looked_at != told || (again && w.looked_at != 0)) {
      if (!s->wishes->try_send(w)) // nobody reads them: there is no other process at the moment
        for (std::size_t i = 0; i < s->profiles.size(); ++i)
          if ((w.keys >> i & 1) != 0) s->live->want_key(i);
      told = w.looked_at;
    }
    if (again) {
      last = now;
      std::vector<Profile> there;
      try {
        there = understand(*static_cast<const About *>(s->about.base()));
      } catch (const std::bad_alloc &) {} // NOLINT(bugprone-empty-catch): it looks again soon
      if (!there.empty() && !are_same(there, s->profiles)) {
        result = failed(std::errc::protocol_error);
        break;
      }
    }
    bool no_memory = false;
    try {
      (void)co_await with_stop(sleep(10ms), stopping);
    } catch (const std::bad_alloc &) {
      no_memory = true;
    }
    if (no_memory) co_await sleep(10ms); // needs none
  }
  s->pieces->stop();
  co_await receiving;
  s->live->close();
  co_return result;
}

} // namespace qbuem::video
