// The coroutine of run() decides what belongs into which file, and gives that to a thread as a list of orders.

#include <qbuem/video/record.hpp>

#include "internal.hpp"

#include <qbuem/core/awaiters.hpp>

#include <algorithm>
#include <array>
#include <condition_variable>
#include <cstdio>
#include <ctime>
#include <deque>
#include <filesystem>
#include <format>
#include <mutex>
#include <optional>
#include <utility>
#include <tuple>
#include <unordered_map>
#include <vector>

namespace qbuem::video {

using detail::failed;
using namespace std::chrono_literals;
using std::chrono::microseconds;
using std::chrono::system_clock;

namespace {

microseconds now_us() { return std::chrono::duration_cast<microseconds>(system_clock::now().time_since_epoch()); }

/// `-20261225-134502.123`
std::string stamp(microseconds t) {
  const auto ms = std::chrono::floor<std::chrono::milliseconds>(t).count();
  const auto s = static_cast<std::time_t>(ms / 1000);
  std::tm parts{};
  ::gmtime_r(&s, &parts);
  return std::format("-{:04}{:02}{:02}-{:02}{:02}{:02}.{:03}", parts.tm_year + 1900, parts.tm_mon + 1, parts.tm_mday, parts.tm_hour, parts.tm_min, parts.tm_sec, ms % 1000);
}
/// Whether `name` is one that stamp() has made for `prefix`: nothing else is ever deleted.
bool is_ours(std::string_view name, std::string_view prefix) {
  constexpr std::string_view kShape = "-########-######.###";
  if (!name.starts_with(prefix) || !name.ends_with(".mp4")) return false;
  name.remove_prefix(prefix.size());
  name.remove_suffix(4);
  if (name.size() < kShape.size()) return false;
  const auto digit = [](char c) { return c >= '0' && c <= '9'; };
  for (std::size_t i = 0; i < kShape.size(); ++i)
    if (kShape[i] == '#' ? !digit(name[i]) : name[i] != kShape[i]) return false;
  name.remove_prefix(kShape.size());
  return name.empty() || (name.size() > 1 && name[0] == '-' && std::ranges::all_of(name.substr(1), digit));
}

/// Times whose differences are right also when somebody sets the clock of the machine: the times of the pictures, moved by what
/// the clock has jumped.
class OneClock {
  using Steady = std::chrono::steady_clock;

public:
  microseconds of(microseconds taken) {
    const auto came = steady();
    auto t = taken + moved_;
    if (last_ && t < *last_ - 100ms) { // pictures come one after the other
      moved_ += *last_ + kUsual - t;
      t = *last_ + kUsual;
    } else if (ahead_ && t - came > *ahead_ + 1s) { // nobody gets a picture before it is taken
      moved_ -= t - came - *ahead_;
      t = came + *ahead_;
    }
    ahead_ = std::max(ahead_.value_or(t - came), t - came);
    last_ = t;
    return t;
  }
  [[nodiscard]] microseconds now() const { return ahead_ ? steady() + *ahead_ : now_us(); }

private:
  static constexpr microseconds kUsual = 33ms;
  [[nodiscard]] static microseconds steady() { return std::chrono::duration_cast<microseconds>(Steady::now().time_since_epoch()); }
  microseconds moved_{0};
  std::optional<microseconds> last_;
  std::optional<microseconds> ahead_; ///< Of the steady clock, with the shortest way so far.
};

/// A picture and its time by OneClock.
struct Timed {
  LiveMessage message;
  microseconds at;
};

struct Order {
  enum class Kind : uint8_t { Begin, Picture, Why, End } kind;
  std::optional<Timed> message{};
  std::string why{};
};

} // namespace

struct Recorder::State {
  RecorderOptions options;
  std::string prefix;
  std::atomic<double> always{0};
  std::atomic<double> before{0};
  std::atomic<double> after{0};
  ControlSet controls;
  std::atomic<bool> stopping{false};

  std::mutex asking;
  std::vector<std::string> whys; ///< New triggers, by that mutex.
  std::optional<std::chrono::steady_clock::time_point> asked;

  std::atomic<bool> recording{false};
  std::atomic<uint64_t> files{0};
  std::atomic<uint64_t> pictures{0};
  std::atomic<uint64_t> bytes{0};
  std::atomic<uint64_t> lost{0};
  std::atomic<std::size_t> ring_bytes{0};
  std::atomic<std::size_t> queued_bytes{0};

  mutable std::mutex mutex;
  std::condition_variable idle;
  std::vector<Order> orders; // By that mutex, as the next two.
  bool busy = false;
  std::error_code error;

  // Of the thread that is busy.
  std::unique_ptr<Mp4File> file;
  Recording about;
  bool want_file = false;
  bool wait_for_key = false;
  std::unordered_map<std::string, uint64_t> made; ///< The files of this run that may still be there, numbered from 1.
  uint64_t last_made = 0;

  // ─── In a thread of the pool ────────────────────────────────────────────────

  void work() noexcept {
    std::vector<Order> now;
    while (true) {
      now.clear();
      {
        const std::scoped_lock lock(mutex);
        if (orders.empty()) {
          busy = false;
          idle.notify_all();
          return;
        }
        now.swap(orders);
      }
      for (Order &o : now) {
        try {
          obey(o);
        } catch (...) { // no memory, for example
          fail(qbuem::detail::error_of(std::current_exception()));
          if (o.message) {
            ++lost;
            wait_for_key = true;
          }
        }
        if (o.message) queued_bytes -= o.message->message.bytes().size();
        o.message.reset();
      }
    }
  }
  void fail(std::error_code e) noexcept {
    const std::scoped_lock lock(mutex);
    error = e;
  }

  void obey(Order &o) {
    switch (o.kind) {
    case Order::Kind::Begin:
      end();
      want_file = wait_for_key = true;
      about = {};
      about.why = std::move(o.why);
      break;
    case Order::Kind::Why:
      if (!o.why.empty() && about.why.size() < 1000) about.why += (about.why.empty() ? "" : ", ") + o.why;
      break;
    case Order::Kind::End: end(); break;
    case Order::Kind::Picture: write(o.message->message, o.message->at); break;
    }
  }

  void write(const LiveMessage &m, microseconds at) {
    if (!want_file) return;
    if (wait_for_key && !m.key()) {
      if (file || about.pictures > 0) ++lost;
      return;
    }
    for (int attempt = 0; attempt < 2; ++attempt) {
      if (!file && !begin(m)) return;
      const auto r = file->write(m.picture(), at, m.key(), keep(m));
      if (r) {
        wait_for_key = false;
        return;
      }
      const bool other = r.error() == std::errc::invalid_argument && m.key() && file->bytes() > 0;
      if (!other) fail(r.error());
      const std::string why = about.why;
      end(); // what is in it stays
      want_file = wait_for_key = true;
      about.why = why;
      if (!other) break; // the next key tries again with a new one
    }
    ++lost;
  }
  static std::shared_ptr<const void> keep(const LiveMessage &m) { return std::make_shared<const LiveMessage>(m); }

  bool begin(const LiveMessage &m) {
    std::string path;
    const std::string base = options.directory + "/" + prefix + stamp(m.taken());
    Result<std::unique_ptr<Mp4File>> f = failed(std::errc::file_exists);
    for (int i = 1; i < 100 && !f && f.error() == std::errc::file_exists; ++i) {
      path = base + (i == 1 ? "" : std::format("-{}", i)) + ".mp4";
      f = Mp4File::create(path, m.codec(), m.width(), m.height());
    }
    if (!f) {
      fail(f.error());
      ++lost;
      return false;
    }
    file = std::move(*f);
    about.path = path;
    if (options.most_bytes != 0) made[std::filesystem::path(path).filename().string()] = ++last_made;
    about.begin = system_clock::time_point(std::chrono::duration_cast<system_clock::duration>(m.taken()));
    return true;
  }

  void end() noexcept {
    want_file = false;
    if (!file) return;
    if (const auto r = file->finish(); !r) fail(r.error());
    about.length = file->length();
    about.pictures = file->pictures();
    about.bytes = file->bytes();
    file.reset();
    try {
      ended();
    } catch (...) { // the next file must not suffer from it
      fail(qbuem::detail::error_of(std::current_exception()));
    }
  }
  void ended() {
    if (about.pictures == 0) { // not even one could be written
      std::error_code e;
      std::filesystem::remove(about.path, e);
      return;
    }
    pictures += about.pictures;
    bytes += about.bytes;
    ++files;
    make_room();
    if (!options.on_file) return;
    try {
      options.on_file(about);
    } catch (...) { // the next file must not suffer from it
      fail(std::make_error_code(std::errc::operation_canceled));
    }
  }

  /// Delete the oldest until the rest is small enough. Never the one that was written last.
  void make_room() {
    if (options.most_bytes == 0) return;
    // Those of this run are later than all others, whatever the clock has said: a machine may begin in 1970 and hear the time
    // from others afterwards, and by its name the newest would be the oldest.
    struct Old {
      uint64_t made;
      std::string name;
      uint64_t size;
    };
    std::vector<Old> all;
    uint64_t sum = 0;
    std::error_code e;
    for (std::filesystem::directory_iterator i(options.directory, e), none; !e && i != none; i.increment(e)) {
      std::string name = i->path().filename().string();
      std::error_code bad;
      if (!is_ours(name, prefix) || !i->is_regular_file(bad)) continue;
      const uint64_t size = i->file_size(bad);
      if (bad) continue;
      sum += size;
      const auto i_made = made.find(name);
      all.push_back({.made = i_made == made.end() ? 0 : i_made->second, .name = std::move(name), .size = size});
    }
    std::ranges::sort(all, {}, [](const Old &o) { return std::tie(o.made, o.name); });
    if (!e) std::erase_if(made, [&](const auto &m) { return std::ranges::none_of(all, [&](const Old &o) { return o.made == m.second; }); });
    for (const auto &[_, name, size] : all) {
      if (sum <= options.most_bytes) break;
      const std::string path = options.directory + "/" + name;
      if (path == about.path) continue;
      std::error_code bad;
      if (std::filesystem::remove(path, bad)) sum -= size;
    }
  }

  // ─── In run() ───────────────────────────────────────────────────────────────

  OneClock clock;
  std::deque<Timed> ring; ///< The last seconds. Begins with a key.
  std::vector<Order> mine;      ///< Not given to the thread yet.
  bool open = false;
  microseconds begun{0};        ///< The first picture of the file.
  std::optional<microseconds> until; ///< Nothing: as long as `always` is on.
  bool skipping = false;        ///< Up to the next key, since the disk is too slow.

  void order(Order o) {
    mine.push_back(std::move(o));
    if (const auto &m = mine.back().message) queued_bytes += m->message.bytes().size();
  }
  void picture(const Timed &m) {
    if (queued_bytes > options.most_waiting) skipping = true;
    else if (m.message.key()) skipping = false;
    if (skipping) ++lost;
    else order({.kind = Order::Kind::Picture, .message = m});
  }
  /// Not for each picture: a thread need not wake up so often.
  void give(OffloadPool &threads, const std::shared_ptr<State> &self, bool now) {
    if (mine.empty() || (!now && mine.size() < 15)) return;
    {
      const std::scoped_lock lock(mutex);
      if (orders.capacity() < orders.size() + mine.size()) orders.reserve(2 * (orders.size() + mine.size())); // all, or none
      std::ranges::move(mine, std::back_inserter(orders));
      mine.clear();
      if (std::exchange(busy, true)) return;
    }
    bool taken = false;
    try {
      taken = threads.submit([self] { self->work(); });
    } catch (const std::bad_alloc &) {} // NOLINT(bugprone-empty-catch): see below
    if (!taken) self->work(); // the pool has ended, or there is no memory: here, then
  }

  void keep_in_ring(const Timed &m) {
    if (before <= 0) {
      ring.clear();
      ring_bytes = 0;
      return;
    }
    if (ring.empty() && !m.message.key()) return;
    ring.push_back(m);
    ring_bytes += m.message.bytes().size();
    // A group of pictures can go when the one after it begins early enough.
    const auto from = m.at - std::chrono::duration_cast<microseconds>(std::chrono::duration<double>(before.load()));
    while (true) {
      const auto next = std::find_if(ring.begin() + 1, ring.end(), [](const Timed &r) { return r.message.key(); });
      if (next == ring.end() || next->at > from) break;
      for (auto i = ring.begin(); i != next; ++i) ring_bytes -= i->message.bytes().size();
      ring.erase(ring.begin(), next);
    }
  }

  void begin_file(std::string why, bool with_past) {
    order({.kind = Order::Kind::Begin, .why = std::move(why)});
    open = recording = true;
    skipping = false;
    begun = ring.empty() || !with_past ? clock.now() : ring.front().at;
    if (with_past)
      for (const Timed &m : ring) picture(m);
  }
  void end_file() {
    if (!open) return;
    order({.kind = Order::Kind::End});
    open = recording = false;
    until.reset();
  }
};

Recorder::Recorder(Live &live, OffloadPool &threads, RecorderOptions options) : state_(std::make_shared<State>()), live_(live), threads_(threads) {
  State &s = *state_;
  s.options = std::move(options);
  if (s.options.profile.empty()) s.options.profile = live.profiles().at(0).name;
  for (const char c : s.options.profile)
    s.prefix += (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || c == '-' ? c : '_';
  const auto seconds = [](std::chrono::milliseconds t) { return std::clamp(std::chrono::duration<double>(t).count(), 0.0, 3600.0); };
  using Kind = Control::Kind;
  s.controls.add({.name = "always", .kind = Kind::Toggle, .preset = s.options.always ? 1.0 : 0.0}, s.always)
      .add({.name = "trigger", .kind = Kind::Button}, [] { return Result<double>(0); },
           [this](double) {
             trigger("by hand");
             return Result<void>{};
           })
      .add({.name = "before", .max = 3600, .preset = seconds(s.options.before)}, s.before)
      .add({.name = "after", .max = 3600, .preset = seconds(s.options.after)}, s.after)
      .add({.name = "recording", .kind = Kind::Toggle, .read_only = true}, [&s] { return Result<double>(s.recording ? 1 : 0); })
      .add({.name = "files", .kind = Kind::Integer, .max = 1e15, .read_only = true}, [&s] { return Result<double>(static_cast<double>(s.files.load())); })
      .add({.name = "lost", .kind = Kind::Integer, .max = 1e15, .read_only = true}, [&s] { return Result<double>(static_cast<double>(s.lost.load())); });
}

Recorder::~Recorder() {
  stop();
  State &s = *state_;
  std::unique_lock lock(s.mutex);
  s.idle.wait(lock, [&] { return !s.busy; });
}

void Recorder::stop() noexcept { state_->stopping = true; }

void Recorder::trigger(const std::string &why) {
  const std::scoped_lock lock(state_->asking);
  if (state_->whys.size() < 100) state_->whys.push_back(why);
  state_->asked = std::chrono::steady_clock::now();
}

Task<Result<void>> Recorder::run() {
  const std::shared_ptr<State> self = state_;
  State &s = *self;
  const auto all = live_.profiles();
  if (std::ranges::none_of(all, [&](const Profile &p) { return p.name == s.options.profile; })) co_return failed(std::errc::no_such_file_or_directory);
  const auto made = co_await threads_.run([directory = s.options.directory]() -> Result<void> {
    std::error_code e;
    std::filesystem::create_directories(directory, e);
    if (e) return std::unexpected(e);
    if (!std::filesystem::is_directory(directory, e)) return failed(std::errc::not_a_directory);
    return {};
  });
  if (!made) co_return std::unexpected(made.error());

  std::optional<Live::Viewer> viewer;
  while (!s.stopping) {
    std::optional<Timed> m;
    std::optional<std::chrono::steady_clock::time_point> asked;
    bool no_memory = false;
    bool was_open = false;
    try {
    // It only looks, and so has it compressed, while there is a reason.
    const bool wanted = s.always != 0 || s.before > 0 || s.open || [&] {
      const std::scoped_lock lock(s.asking);
      return s.asked.has_value();
    }();
    if (!wanted) {
      viewer.reset();
      s.ring.clear();
      s.ring_bytes = 0;
    } else if (!viewer) {
      auto v = live_.join({.profile = s.options.profile, .local = true});
      if (v) viewer.emplace(std::move(*v));
      else if (v.error() == std::errc::operation_canceled) break; // Live has ended
    }
    if (viewer) {
      auto next = co_await viewer->next_for(100ms);
      if (next) {
        const auto at = s.clock.of(next->taken());
        m.emplace(Timed{.message = std::move(*next), .at = at});
      }
      if (!m && viewer->is_over()) viewer.reset(); // switched off, or the end
    }
    if (!viewer) co_await sleep(20ms);
    if (m) s.keep_in_ring(*m);

    std::vector<std::string> whys;
    {
      const std::scoped_lock lock(s.asking);
      whys.swap(s.whys);
      asked = std::exchange(s.asked, std::nullopt);
    }
    was_open = s.open;
    const bool always = s.always != 0;
    if (asked) {
      std::string why;
      for (const auto &w : whys)
        if (!w.empty()) why += (why.empty() ? "" : ", ") + w;
      const auto ago = std::chrono::duration_cast<microseconds>(std::chrono::steady_clock::now() - *asked);
      const auto until = s.clock.now() - ago + std::chrono::duration_cast<microseconds>(std::chrono::duration<double>(s.after.load()));
      if (s.open) s.order({.kind = Order::Kind::Why, .why = std::move(why)});
      else s.begin_file(std::move(why), true);
      s.until = std::max(s.until.value_or(until), until);
      asked.reset();
    } else if (always && !s.open) {
      s.begin_file({}, true);
    }
    const auto now = m ? m->at : s.clock.now() - 1s; // pictures may be on their way
    if (s.open && !always && now >= s.until.value_or(now)) {
      s.end_file();
    } else if (s.open && m) {
      if (m->message.key() && m->at - s.begun >= std::min<std::chrono::seconds>(s.options.piece, std::chrono::years(10))) {
        const auto until = s.until;
        s.end_file();
        s.begin_file({}, false);
        s.begun = m->at;
        s.until = until;
        s.picture(*m);
      } else if (was_open || s.ring.empty()) { // otherwise it has come with the past
        s.picture(*m);
      }
    }
    s.give(threads_, self, s.open != was_open);
    } catch (const std::bad_alloc &) { // it goes on with the next key, and what was asked for is still to be done
      s.fail(std::make_error_code(std::errc::not_enough_memory));
      no_memory = true;
      s.ring.clear();
      s.ring_bytes = 0;
      if (s.open) s.skipping = true;
      if (s.open && m) ++s.lost;
      if (asked) {
        const std::scoped_lock lock(s.asking);
        if (!s.asked) s.asked = asked;
      }
    }
    if (no_memory) co_await sleep(10ms);
  }
  s.ring.clear();
  s.ring_bytes = 0;
  for (bool done = false; !done;) { // the last pictures must get to the disk
    try {
      s.end_file();
      s.give(threads_, self, true);
      done = true;
    } catch (const std::bad_alloc &) {} // NOLINT(bugprone-empty-catch): it tries again
    if (!done) co_await sleep(10ms);
  }
  while (true) { // the coroutine may be destroyed here; the thread goes on
    {
      const std::scoped_lock lock(s.mutex);
      if (!s.busy) break;
    }
    co_await sleep(2ms);
  }
  co_return Result<void>{};
}

Recorder::Numbers Recorder::numbers() const noexcept {
  const State &s = *state_;
  return {.recording = s.recording, .files = s.files, .pictures = s.pictures, .bytes = s.bytes, .lost = s.lost, .in_memory = s.ring_bytes + s.queued_bytes};
}
std::error_code Recorder::error() const noexcept {
  const std::scoped_lock lock(state_->mutex);
  return state_->error;
}
Controls &Recorder::controls() noexcept { return state_->controls; }

} // namespace qbuem::video
