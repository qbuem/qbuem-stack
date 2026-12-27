#include <qbuem/video/live.hpp>

#include "internal.hpp"

#include <qbuem/core/cancel.hpp>
#include <qbuem/core/number.hpp>
#include <qbuem/video/filter.hpp>

#include <algorithm>
#include <condition_variable>
#include <format>
#include <stdexcept>

namespace qbuem::video {

using detail::failed;
using namespace std::chrono_literals;

Result<Profile> profile_of(std::string_view text) {
  Profile p;
  p.name.clear();
  while (!text.empty()) {
    const std::string_view word = text.substr(0, text.find(' '));
    text.remove_prefix(std::min(word.size() + 1, text.size()));
    if (word.empty()) continue;
    const std::size_t is = word.find('=');
    if (is == std::string_view::npos) return failed(std::errc::invalid_argument);
    const std::string_view what = word.substr(0, is);
    const std::string_view value = word.substr(is + 1);
    const double n = qbuem::detail::parse_double(value).value_or(-1);
    const bool number = n >= 0 && n <= 1e6;
    if (what == "name") {
      p.name = value;
    } else if (what == "encoder") {
      p.encoder = value;
    } else if (what == "codec") {
      const auto c = codec_of(value);
      if (!c) return failed(std::errc::invalid_argument);
      p.codec = *c;
    } else if (!number) {
      return failed(std::errc::invalid_argument);
    } else if (what == "height") {
      p.height = static_cast<uint32_t>(n);
    } else if (what == "fps") {
      p.fps = n;
    } else if (what == "kbps") {
      p.kbps = n;
    } else if (what == "quality") {
      p.quality = static_cast<int>(n);
    } else if (what == "most_viewers") {
      p.most_viewers = static_cast<std::size_t>(n);
    } else {
      return failed(std::errc::invalid_argument);
    }
  }
  if (p.name.empty()) return failed(std::errc::invalid_argument);
  return p;
}

std::vector<Profile> usual_profiles(Codec codec) {
  std::vector<Profile> all;
  if (codec != Codec::Jpeg && can_encode(codec)) {
    const double part = codec == Codec::H264 || codec == Codec::Vp8 ? 1 : 0.7; // the newer ones need less for the same
    all.push_back({.name = "high", .codec = codec, .height = 1080, .fps = 30, .kbps = 4000 * part});
    all.push_back({.name = "mid", .codec = codec, .height = 720, .fps = 30, .kbps = 2000 * part});
    all.push_back({.name = "low", .codec = codec, .height = 360, .fps = 15, .kbps = 500 * part});
  }
  all.push_back({.name = "mjpeg", .codec = Codec::Jpeg, .height = 480, .fps = 15, .kbps = 5000, .most_viewers = 100});
  return all;
}

// ─── Ladder ───────────────────────────────────────────────────────────────────

Ladder::Ladder(std::size_t steps, std::size_t at, const LadderOptions &options) noexcept
    : options_(options), steps_(std::max<std::size_t>(steps, 1)), at_(std::min(at, steps_ - 1)) {
  constexpr std::chrono::milliseconds kForEver = std::chrono::years(10); // twice that fits into nanoseconds
  for (auto *t : {&options_.settle, &options_.up_after, &options_.up_most}) *t = std::min(*t, kForEver);
  wait_ = options_.up_after;
}

void Ladder::wait_longer() noexcept { wait_ = std::min(wait_ * 2, options_.up_most); }

std::size_t Ladder::update(TimePoint now, bool trouble) noexcept {
  if (!changed_) {
    changed_ = now - options_.settle; // trouble in the beginning is believed at once
    calm_since_ = now;
  }
  if (trouble) {
    calm_since_ = now;
    if (at_ + 1 < steps_ && now - *changed_ >= options_.settle) {
      if (tried_) wait_longer();
      tried_ = false;
      ++at_;
      changed_ = now;
    }
    return at_;
  }
  if (tried_ && now - *changed_ >= options_.up_after) { // it was good
    tried_ = false;
    wait_ = options_.up_after;
  }
  if (at_ > 0 && now - calm_since_ >= wait_) {
    --at_;
    tried_ = true;
    changed_ = calm_since_ = now;
  }
  return at_;
}

void Ladder::refuse(std::size_t at, TimePoint now) noexcept {
  if (at > at_) wait_longer();
  at_ = std::min(at, steps_ - 1);
  tried_ = false;
  changed_ = calm_since_ = now;
}

// ─── Live ─────────────────────────────────────────────────────────────────────

namespace {

void put(std::vector<uint8_t> &to, std::size_t at, uint64_t value, std::size_t bytes) {
  for (std::size_t i = 0; i < bytes; ++i) to[at + i] = static_cast<uint8_t>(value >> (8 * i));
}

} // namespace

struct Live::State {
  struct Lane {
    explicit Lane(Profile p) : profile(std::move(p)) {}
    const Profile profile;
    std::atomic<double> on{1};
    std::atomic<double> fps{0};
    std::atomic<double> kbps{0};
    std::atomic<double> quality{0};
    std::atomic<double> most{0};
    ControlSet controls;
    Broadcast out;
    std::atomic<std::size_t> seats{0}; ///< Changed with the mutex.
    std::atomic<std::size_t> locals{0};
    std::atomic<int64_t> others_until{0};
    std::atomic<bool> key_wish{false};
    std::atomic<uint64_t> pictures{0};
    std::atomic<uint64_t> skipped{0};
    // Measured by who publishes.
    std::atomic<double> kbps_now{0};
    std::atomic<double> fps_now{0};
    std::atomic<double> bits_each{0};
    TimeSource::TimePoint window{};
    uint64_t window_bytes = 0;
    uint64_t window_count = 0;
  };

  std::shared_ptr<TimeSource> time;
  std::vector<std::unique_ptr<Lane>> lanes;
  std::atomic<double> most_mbps{0};
  ControlSet own;
  Panel panel;
  std::atomic<uint64_t> number{0};
  std::atomic<uint64_t> refused{0};
  std::atomic<double> squeeze{1};
  std::atomic<bool> closed{false};
  mutable std::mutex mutex;
  std::shared_ptr<const std::function<void(std::size_t, const PacketPtr &)>> tap; ///< By the mutex.

  /// What one viewer of it needs when nothing is squeezed.
  [[nodiscard]] static double cost(const Lane &l) noexcept {
    if (l.profile.codec != Codec::Jpeg) return l.kbps;
    const double each = l.bits_each;
    return each > 0 ? each * l.fps / 1000 : l.profile.kbps;
  }
  [[nodiscard]] double all() const noexcept {
    double sum = 0;
    for (const auto &l : lanes) sum += static_cast<double>(l->seats.load()) * cost(*l);
    return sum;
  }
  static constexpr double kLeast = 0.5;
  void squeeze_now() noexcept {
    const double most = most_mbps * 1000;
    const double need = all();
    squeeze = most <= 0 || need <= most ? 1.0 : std::max(kLeast, most / need);
  }
  /// `from`: the seat that is given back in exchange. Not counted.
  bool sit(std::size_t i, std::optional<std::size_t> from = {}) {
    const std::scoped_lock lock(mutex);
    Lane &l = *lanes[i];
    if (closed || l.on == 0 || static_cast<double>(l.seats.load()) >= l.most) return false;
    const double most = most_mbps * 1000;
    if (most > 0 && (all() + cost(l) - (from ? cost(*lanes[*from]) : 0)) * kLeast > most) {
      // One who takes less than before is always welcome.
      if (!from || cost(l) > cost(*lanes[*from])) return false;
    }
    ++l.seats;
    squeeze_now();
    return true;
  }
  void stand_up(std::size_t i) {
    const std::scoped_lock lock(mutex);
    --lanes[i]->seats;
    squeeze_now();
  }

  void send(std::size_t i, const PacketPtr &message) {
    Lane &l = *lanes[i];
    l.pictures.fetch_add(1, std::memory_order_relaxed);
    const auto now = time->now();
    if (now - l.window > 2s) { // the first after a break
      l.window = now;
      l.window_bytes = l.window_count = 0;
    }
    l.window_bytes += message->bytes.size();
    ++l.window_count;
    if (const double s = std::chrono::duration<double>(now - l.window).count(); s >= 1) {
      l.kbps_now = static_cast<double>(l.window_bytes) * 8 / 1000 / s;
      l.fps_now = static_cast<double>(l.window_count) / s;
      l.bits_each = static_cast<double>(l.window_bytes) * 8 / static_cast<double>(l.window_count);
      l.window = now;
      l.window_bytes = l.window_count = 0;
      const std::scoped_lock lock(mutex);
      squeeze_now();
    }
    std::shared_ptr<const std::function<void(std::size_t, const PacketPtr &)>> also;
    {
      const std::scoped_lock lock(mutex);
      also = tap;
    }
    l.out.publish(message);
    if (also) (*also)(i, message);
  }
  /// Of a lane where nothing has been published for a while nobody corrects them.
  [[nodiscard]] bool is_quiet(const Lane &l) const noexcept { return l.seats == 0 && l.locals == 0 && l.others_until.load() < time->now().time_since_epoch().count(); }
};

Live::Live(std::vector<Profile> profiles, const LiveOptions &options) : state_(std::make_shared<State>()) {
  if (profiles.empty() || profiles.size() > kMostProfiles) throw std::invalid_argument("Live: 1 to 16 profiles");
  State &s = *state_;
  s.time = options.time ? options.time : system_time();
  s.own.add({.name = "most_mbps", .min = 0, .max = 1'000'000, .preset = std::max(0.0, options.most_mbps)}, [&s] { return Result<double>(s.most_mbps.load()); },
            [&s](double v) {
              s.most_mbps = v;
              const std::scoped_lock lock(s.mutex);
              s.squeeze_now();
              return Result<void>{};
            });
  s.most_mbps = std::max(0.0, options.most_mbps);
  s.panel.add("all", s.own);
  for (auto &p : profiles) {
    const bool twice = std::ranges::any_of(s.lanes, [&](const auto &l) { return l->profile.name == p.name; });
    if (p.name.empty() || p.name == "auto" || p.name == "all" || p.name.find('.') != std::string::npos || twice)
      throw std::invalid_argument("Live: a name that cannot be used: " + p.name);
    auto lane = std::make_unique<State::Lane>(std::move(p));
    State::Lane &l = *lane;
    const Profile &q = l.profile;
    using Kind = Control::Kind;
    l.controls.add({.name = "on", .kind = Kind::Toggle, .preset = 1}, l.on)
        .add({.name = "fps", .min = 1, .max = 240, .preset = std::clamp(q.fps, 1.0, 240.0)}, l.fps)
        .add({.name = "most_viewers", .kind = Kind::Integer, .min = 0, .max = 1'000'000, .preset = std::min(1e6, static_cast<double>(q.most_viewers))}, l.most);
    if (q.codec != Codec::Jpeg) l.controls.add({.name = "kbps", .min = 50, .max = 100'000, .preset = std::clamp(q.kbps, 50.0, 100'000.0)}, l.kbps);
    else l.controls.add({.name = "quality", .kind = Kind::Integer, .min = 1, .max = 100, .preset = static_cast<double>(std::clamp(q.quality, 1, 100))}, l.quality);
    l.controls.add({.name = "viewers", .kind = Kind::Integer, .max = 1e9, .read_only = true}, [&l] { return Result<double>(static_cast<double>(l.seats.load())); })
        .add({.name = "kbps_now", .max = 1e9, .read_only = true}, [&s, &l] { return Result<double>(s.is_quiet(l) ? 0 : l.kbps_now.load()); })
        .add({.name = "fps_now", .max = 1e9, .read_only = true}, [&s, &l] { return Result<double>(s.is_quiet(l) ? 0 : l.fps_now.load()); });
    s.panel.add(q.name, l.controls);
    s.lanes.push_back(std::move(lane));
  }
}

Live::~Live() { close(); }

void Live::close() noexcept {
  state_->closed = true;
  for (const auto &l : state_->lanes) l->out.close();
}

std::vector<Profile> Live::profiles() const {
  std::vector<Profile> all;
  for (const auto &l : state_->lanes) {
    Profile p = l->profile;
    p.fps = l->fps;
    if (p.codec != Codec::Jpeg) p.kbps = l->kbps;
    else p.quality = static_cast<int>(l->quality);
    p.most_viewers = static_cast<std::size_t>(l->most);
    all.push_back(std::move(p));
  }
  return all;
}

Live::Numbers Live::numbers(std::size_t profile) const {
  const auto &l = *state_->lanes.at(profile);
  const bool quiet = state_->is_quiet(l);
  return {.viewers = l.seats, .kbps = quiet ? 0 : l.kbps_now.load(), .fps = quiet ? 0 : l.fps_now.load(), .pictures = l.pictures, .skipped = l.skipped};
}
std::size_t Live::viewers() const noexcept {
  std::size_t n = 0;
  for (const auto &l : state_->lanes) n += l->seats;
  return n;
}
uint64_t Live::refused() const noexcept { return state_->refused; }
double Live::squeezed() const noexcept { return state_->squeeze; }
Controls &Live::controls() noexcept { return state_->panel; }

std::string Live::json() const {
  std::string out = std::format(R"({{"viewers":{},"refused":{},"squeezed":{:.2f},"most_mbps":{},"profiles":[)", viewers(), refused(), squeezed(), state_->most_mbps.load());
  const auto all = profiles();
  for (std::size_t i = 0; i < all.size(); ++i) {
    const Profile &p = all[i];
    const Numbers n = numbers(i);
    std::string name;
    for (const char c : p.name) {
      if (c == '"' || c == '\\') name += '\\';
      if (static_cast<unsigned char>(c) >= 0x20) name += c;
    }
    out += std::format(R"({}{{"name":"{}","codec":"{}","height":{},"fps":{},"kbps":{},"on":{},"viewers":{},"most_viewers":{},"kbps_now":{:.0f},"fps_now":{:.1f},"pictures":{},"skipped":{}}})",
                       i == 0 ? "" : ",", name, name_of(p.codec), p.height, p.fps, p.kbps, state_->lanes[i]->on != 0, n.viewers, p.most_viewers, n.kbps, n.fps, n.pictures, n.skipped);
  }
  return out + "]}";
}

bool Live::is_wanted(std::size_t profile) const noexcept {
  const auto &l = *state_->lanes[profile];
  return l.on != 0 && !state_->is_quiet(l);
}
bool Live::take_key_wish(std::size_t profile) noexcept { return state_->lanes[profile]->key_wish.exchange(false); }
void Live::want_key(std::size_t profile) noexcept { state_->lanes[profile]->key_wish = true; }
void Live::count_skipped(std::size_t profile) noexcept { state_->lanes[profile]->skipped.fetch_add(1, std::memory_order_relaxed); }

void Live::publish(std::size_t profile, std::shared_ptr<Packet> packet) { // NOLINT(performance-unnecessary-value-param)
  State &s = *state_;
  packet->number = ++s.number;
  auto &b = packet->bytes;
  if (packet->width > 0xFFFF || packet->height > 0xFFFF) packet->width = packet->height = 0;
  b.insert(b.begin(), LiveMessage::kHeader, 0);
  b[0] = 'Q';
  b[1] = 'V';
  b[2] = static_cast<uint8_t>(s.lanes.at(profile)->profile.codec);
  b[3] = packet->key ? 1 : 0;
  put(b, 4, profile, 4);
  put(b, 8, packet->number, 8);
  const auto age = s.time->now() - packet->taken;
  const auto taken = std::chrono::system_clock::now() - std::chrono::duration_cast<std::chrono::system_clock::duration>(age);
  put(b, 16, static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(taken.time_since_epoch()).count()), 8);
  put(b, 24, packet->width, 2);
  put(b, 26, packet->height, 2);
  s.send(profile, packet);
}

void Live::pass_on(std::size_t profile, PacketPtr message) { // NOLINT(performance-unnecessary-value-param)
  if (profile < state_->lanes.size() && message && message->bytes.size() >= LiveMessage::kHeader) state_->send(profile, message);
}

void Live::set_tap(std::function<void(std::size_t, const PacketPtr &)> tap) {
  auto p = tap ? std::make_shared<const std::function<void(std::size_t, const PacketPtr &)>>(std::move(tap)) : nullptr;
  const std::scoped_lock lock(state_->mutex);
  state_->tap = std::move(p);
}

void Live::want_for_others(uint64_t profiles, TimeSource::TimePoint until) noexcept {
  for (std::size_t i = 0; i < state_->lanes.size(); ++i)
    if ((profiles >> i & 1) != 0) state_->lanes[i]->others_until = until.time_since_epoch().count();
}

// ─── Viewer ───────────────────────────────────────────────────────────────────

struct Live::Viewer::Self {
  using TimePoint = TimeSource::TimePoint;

  /// A place at one of the profiles.
  struct Seat {
    std::shared_ptr<State> live;
    std::size_t lane;
    Broadcast::Viewer from;
    bool local;
    Seat(std::shared_ptr<State> s, std::size_t i, bool is_local)
        : live(std::move(s)), lane(i), from(live->lanes[i]->out.subscribe(is_local ? 64 : live->lanes[i]->profile.codec != Codec::Jpeg ? 8 : 2)), local(is_local) {
      live->lanes[i]->key_wish = true;
    }
    Seat(const Seat &) = delete;
    Seat &operator=(const Seat &) = delete;
    ~Seat() {
      if (local) --live->lanes[lane]->locals;
      else live->stand_up(lane);
    }
  };
  struct Sent {
    uint64_t number;
    TimePoint when;
  };

  std::shared_ptr<State> live;
  JoinOptions options;
  std::vector<std::size_t> steps; ///< The profiles that it can have, the best first. One if it stays with that.
  std::optional<Ladder> ladder;
  std::unique_ptr<Seat> seat;
  std::unique_ptr<Seat> next_seat; ///< Where it goes when a key has come there.
  TimePoint asked{};               ///< Since when.
  uint64_t missed_there = 0;       ///< Of `seat`, as far as it has been looked at.
  uint64_t missed = 0;
  uint64_t next_missed = 0; ///< Of `next_seat`.
  bool withheld = false; ///< Pictures are missing: only a key makes sense.
  std::deque<Sent> under_way;
  std::optional<std::chrono::nanoseconds> fastest;
  std::chrono::nanoseconds round_trip{0};

  [[nodiscard]] bool is_late(TimePoint now) const noexcept {
    return options.acknowledges && !under_way.empty() && now - under_way.front().when > options.late + fastest.value_or(0ns);
  }
  [[nodiscard]] std::size_t step_of(std::size_t lane) const noexcept {
    const auto it = std::ranges::find(steps, lane);
    return it == steps.end() ? 0 : static_cast<std::size_t>(it - steps.begin());
  }

  [[nodiscard]] bool sit(std::size_t lane, std::optional<std::size_t> from) const {
    if (!options.local) return live->sit(lane, from);
    if (live->closed || live->lanes[lane]->on == 0) return false;
    ++live->lanes[lane]->locals;
    return true;
  }

  /// Null if there is no room.
  [[nodiscard]] std::unique_ptr<Seat> take_seat(std::size_t lane, std::optional<std::size_t> from) const {
    if (!sit(lane, from)) return nullptr;
    try {
      return std::make_unique<Seat>(live, lane, options.local);
    } catch (...) { // it was counted, and would be for ever
      if (options.local) --live->lanes[lane]->locals;
      else live->stand_up(lane);
      throw;
    }
  }

  static std::vector<std::size_t> steps_for(const State &s, const JoinOptions &o) {
    std::vector<std::size_t> all;
    for (std::size_t i = 0; i < s.lanes.size(); ++i)
      if (o.codecs.empty() || std::ranges::contains(o.codecs, s.lanes[i]->profile.codec)) all.push_back(i);
    if (all.empty()) return all;
    // One codec only, so that a player need not change it.
    const auto first = std::ranges::find_if(all, [&](std::size_t i) { return s.lanes[i]->on != 0; });
    const Codec codec = s.lanes[first == all.end() ? all[0] : *first]->profile.codec;
    std::erase_if(all, [&](std::size_t i) { return s.lanes[i]->profile.codec != codec; });
    const auto lines = [&](std::size_t i) { return s.lanes[i]->profile.height == 0 ? UINT32_MAX : s.lanes[i]->profile.height; };
    std::ranges::stable_sort(all, [&](std::size_t a, std::size_t b) { return std::pair(lines(a), s.cost(*s.lanes[a])) > std::pair(lines(b), s.cost(*s.lanes[b])); });
    // The smallest that has enough lines is the best that makes sense.
    if (o.height > 0)
      while (all.size() > 1 && lines(all[1]) >= o.height) all.erase(all.begin());
    return all;
  }

  Result<void> choose(const std::string &profile) {
    std::vector<std::size_t> wanted;
    if (profile == "auto") {
      wanted = steps_for(*live, options);
      if (wanted.empty()) return failed(std::errc::not_supported);
    } else {
      const auto it = std::ranges::find_if(live->lanes, [&](const auto &l) { return l->profile.name == profile; });
      if (it == live->lanes.end()) return failed(std::errc::no_such_file_or_directory);
      wanted = {static_cast<std::size_t>(it - live->lanes.begin())};
    }
    const std::optional<std::size_t> now = seat ? std::optional(seat->lane) : std::nullopt;
    for (std::size_t i = 0; i < wanted.size(); ++i) {
      if (now == wanted[i]) {
        next_seat.reset();
      } else {
        auto s = take_seat(wanted[i], now);
        if (!s) continue;
        if (seat) {
          next_seat = std::move(s);
          asked = live->time->now();
        } else {
          seat = std::move(s);
        }
      }
      options.profile = profile;
      steps = std::move(wanted);
      ladder.emplace(steps.size(), i, options.ladder);
      return {};
    }
    ++live->refused;
    return failed(std::errc::device_or_resource_busy);
  }

  /// Another profile if the connection, or somebody who controls it, wants that.
  void adapt(TimePoint now) {
    const uint64_t m = seat->from.missed();
    const bool lost = m > missed_there && !(seat->from.is_over());
    if (started) missed += m - missed_there;
    missed_there = m;
    if (lost) live->lanes[seat->lane]->key_wish = true; // nothing makes sense before the next one
    if (options.profile != "auto" || next_seat) return;
    const std::size_t from = step_of(seat->lane);
    std::size_t to = ladder->update(now, (lost && started) || is_late(now));
    if (live->lanes[seat->lane]->on == 0 && to == from) to = from + 1 < steps.size() ? from + 1 : from - 1; // may wrap
    if (to == from) return;
    // Down: the first with room. Up: that one or none.
    for (std::size_t i = to; i < steps.size() && i != from; ++i) {
      if (auto s = take_seat(steps[i], seat->lane)) {
        next_seat = std::move(s);
        asked = now;
        return;
      }
      if (to < from) break;
    }
    ladder->refuse(from, now);
  }
  bool started = false; ///< Something has been given: before that, what is missed is what came before the first key.

  LiveMessage give(PacketPtr p, TimePoint now) {
    started = true;
    withheld = true; // if the next line throws, this one is missing
    if (options.acknowledges) under_way.push_back({.number = p->number, .when = now});
    withheld = false;
    return LiveMessage(std::move(p));
  }

  bool over = false;
  std::nullopt_t end() noexcept {
    over = true;
    return std::nullopt;
  }

  void move() {
    seat = std::move(next_seat);
    missed_there = seat->from.missed();
    started = false;
    if (ladder && steps.size() > 1 && ladder->at() != step_of(seat->lane)) ladder->refuse(step_of(seat->lane), live->time->now());
  }
};

Live::Viewer::Viewer(std::unique_ptr<Self> self) noexcept : self_(std::move(self)) {}
Live::Viewer::Viewer(Viewer &&) noexcept = default;
Live::Viewer &Live::Viewer::operator=(Viewer &&) noexcept = default;
Live::Viewer::~Viewer() = default;

Result<Live::Viewer> Live::join(const JoinOptions &options) {
  auto self = std::make_unique<Viewer::Self>();
  self->live = state_;
  self->options = options;
  if (state_->closed) return failed(std::errc::operation_canceled);
  if (const auto r = self->choose(options.profile); !r) return std::unexpected(r.error());
  return Viewer(std::move(self));
}

Task<std::optional<LiveMessage>> Live::Viewer::next() { return next_for(std::chrono::nanoseconds::max()); }
bool Live::Viewer::is_over() const noexcept { return self_->over; }

Task<std::optional<LiveMessage>> Live::Viewer::next_for(std::chrono::nanoseconds patience) {
  Self &s = *self_;
  const auto begin = s.live->time->now();
  while (true) {
    const auto now = s.live->time->now();
    if (now - begin >= patience) co_return std::nullopt;
    if (s.is_late(now) && now - s.under_way.front().when > s.options.gone) co_return s.end();
    s.adapt(now);
    if (s.next_seat) {
      // Not while it is late: the key would be taken and then not be given.
      if (auto p = s.is_late(now) ? std::nullopt : s.next_seat->from.try_next()) {
        s.move();
        co_return s.give(std::move(*p), now);
      }
      if (const uint64_t m = s.next_seat->from.missed(); m != s.next_missed) { // the key has gone meanwhile
        s.next_missed = m;
        s.live->lanes[s.next_seat->lane]->key_wish = true;
      }
      if (now - s.asked > 5s) { // nobody fills it
        s.next_seat.reset();
        if (s.steps.size() > 1) s.ladder->refuse(s.step_of(s.seat->lane), now);
      }
    }
    if (!s.next_seat && s.live->lanes[s.seat->lane]->on == 0) co_return s.end();
    auto coming = s.seat->from.next_until(std::chrono::steady_clock::now() + 100ms);
    auto p = co_await coming;
    if (!p) {
      if (s.seat->from.is_over()) co_return s.end();
      continue;
    }
    const auto then = s.live->time->now();
    if (s.is_late(then)) {
      s.withheld = true;
      ++s.missed;
      continue;
    }
    if (s.withheld && !(*p)->key) {
      ++s.missed;
      s.live->lanes[s.seat->lane]->key_wish = true;
      continue;
    }
    co_return s.give(std::move(*p), then);
  }
}

void Live::Viewer::acknowledge(uint64_t number) noexcept {
  Self &s = *self_;
  const auto it = std::ranges::find(s.under_way, number, &Self::Sent::number);
  if (it == s.under_way.end()) return; // twice, or nonsense
  s.round_trip = s.live->time->now() - it->when;
  s.fastest = std::min(s.fastest.value_or(s.round_trip), s.round_trip);
  s.under_way.erase(s.under_way.begin(), it + 1);
}

Result<void> Live::Viewer::choose(const std::string &profile) { return self_->choose(profile); }
std::size_t Live::Viewer::profile() const noexcept { return self_->seat->lane; }
uint64_t Live::Viewer::missed() const noexcept { return self_->missed; }
std::chrono::milliseconds Live::Viewer::round_trip() const noexcept { return std::chrono::duration_cast<std::chrono::milliseconds>(self_->round_trip); }

// ─── LiveEncoder ──────────────────────────────────────────────────────────────

struct LiveEncoder::Lane {
  Profile profile;
  // Of the reactor.
  Frame::Clock::time_point due{};
  // Of whoever has set `busy`.
  std::unique_ptr<Encoder> encoder;
  std::optional<Resize> resize;
  Format from{};
  std::optional<Frame::Clock::time_point> last_key;
  bool key_wish = false;
  bool wanted_before = false;
  std::atomic<bool> busy{false};
};

struct LiveEncoder::State {
  std::vector<std::unique_ptr<Lane>> lanes;
  Maker maker;
  std::mutex mutex;
  std::condition_variable idle;
  int busy = 0; // By the mutex, as the next.
  std::error_code error;

  /// @returns false if the picture could not be used.
  Result<void> encode(Live &live, std::size_t i, Frame frame, const Profile &now, double squeeze) {
    Lane &l = *lanes[i];
    if (!l.encoder) {
      auto e = maker(now);
      if (!e) return std::unexpected(e.error());
      l.encoder = std::move(*e);
    }
    // The size: never larger than it is, and with the same proportions.
    if (!l.resize || l.from != frame.format()) {
      l.from = frame.format();
      const uint32_t h = now.height == 0 ? frame.height() : std::min(now.height, frame.height());
      const auto w = static_cast<uint32_t>(uint64_t{frame.width()} * h / frame.height());
      l.resize.emplace(std::max(2U, (w + 1) & ~1U), std::max(2U, h & ~1U));
    }
    const auto taken = frame.taken;
    auto small = (*l.resize)(std::move(frame));
    if (!small) return std::unexpected(small.error());

    Controls &c = l.encoder->controls();
    if (now.codec != Codec::Jpeg) {
      (void)c.set("kbps", now.kbps * squeeze);
      (void)c.set("fps", now.fps);
    } else {
      (void)c.set("quality", now.quality);
    }
    // Many who come one after the other share a key.
    l.key_wish = live.take_key_wish(i) || l.key_wish;
    if (l.key_wish && (!l.last_key || taken - *l.last_key >= 500ms)) {
      l.key_wish = false;
      l.encoder->want_key();
    }
    const auto packet = std::make_shared<Packet>();
    packet->taken = taken;
    if (const auto r = l.encoder->encode(*small, *packet); !r) {
      l.key_wish = true;
      return r;
    }
    packet->width = small->width();
    packet->height = small->height();
    if (packet->key) l.last_key = taken;
    small->reset();
    live.publish(i, packet);
    return {};
  }
};

LiveEncoder::LiveEncoder(Live &live, OffloadPool &threads, Maker maker) : state_(std::make_shared<State>()), live_(live), threads_(threads) {
  state_->maker = maker ? std::move(maker) : [](const Profile &p) -> Result<std::unique_ptr<Encoder>> {
    return make_encoder(p.codec, {.kbps = p.kbps, .fps = p.fps, .quality = p.quality, .name = p.encoder});
  };
  for (auto &p : live.profiles()) {
    state_->lanes.push_back(std::make_unique<Lane>());
    state_->lanes.back()->profile = std::move(p);
  }
}

LiveEncoder::~LiveEncoder() {
  std::unique_lock lock(state_->mutex);
  state_->idle.wait(lock, [this] { return state_->busy == 0; });
}

Frame LiveEncoder::operator()(Frame frame) {
  if (!frame) return frame;
  std::vector<Profile> now; // only if somebody looks
  const double squeeze = live_.squeezed();
  for (std::size_t i = 0; i < state_->lanes.size(); ++i) {
    Lane &l = *state_->lanes[i];
    const bool wanted = live_.is_wanted(i);
    if (wanted && !std::exchange(l.wanted_before, wanted)) live_.want_key(i); // what it has seen last is long ago
    l.wanted_before = wanted;
    if (!wanted) continue;
    if (now.empty()) now = live_.profiles();
    // JPEG cannot be told how much it may be, so there are fewer.
    if (now[i].codec == Codec::Jpeg) now[i].fps *= squeeze;
    const auto each = std::chrono::duration_cast<Frame::Clock::duration>(std::chrono::duration<double>(1 / now[i].fps));
    // A little early is in time: cameras are not exact.
    if (frame.taken + each / 4 < l.due && l.due - frame.taken < 2 * each) continue;
    if (l.busy.exchange(true)) {
      live_.count_skipped(i);
      continue;
    }
    l.due = std::max(l.due + each, frame.taken + each / 2);
    if (l.due - frame.taken > 2 * each) l.due = frame.taken + each; // the clock of the source has begun again
    {
      const std::scoped_lock lock(state_->mutex);
      ++state_->busy;
    }
    const auto over = [](State &s, Lane &lane, std::error_code e) {
      lane.busy = false;
      const std::scoped_lock lock(s.mutex);
      if (e) s.error = e;
      if (--s.busy == 0) s.idle.notify_all();
    };
    bool taken = false;
    std::error_code why = std::make_error_code(std::errc::operation_canceled);
    try {
      taken = threads_.submit([state = state_, live = &live_, i, frame, profile = now[i], squeeze, over]() mutable {
      std::error_code e;
      try {
        if (const auto r = state->encode(*live, i, std::move(frame), profile, squeeze); !r) e = r.error();
      } catch (...) {
        e = qbuem::detail::error_of(std::current_exception());
      }
      over(*state, *state->lanes[i], e);
    });
    } catch (const std::bad_alloc &) { // this picture is left out, and the next one is not
      why = std::make_error_code(std::errc::not_enough_memory);
    }
    if (!taken) over(*state_, l, why);
  }
  return frame;
}

std::error_code LiveEncoder::error() const noexcept {
  const std::scoped_lock lock(state_->mutex);
  return state_->error;
}

} // namespace qbuem::video
