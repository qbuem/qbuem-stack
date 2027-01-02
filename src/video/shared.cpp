// Two pieces of shared memory: one with the pictures and who has them, and a channel with the numbers of those that are sent.

#include <qbuem/video/shared.hpp>

#include "internal.hpp"

#include <qbuem/core/cancel.hpp>
#include <qbuem/shm/process_id.hpp>
#include <qbuem/shm/shm_channel.hpp>
#include <qbuem/shm/shm_segment.hpp>

#include <array>
#include <cstring>
#include <type_traits>
#include <vector>

namespace qbuem::video {

using detail::failed;

namespace {

constexpr uint64_t kMagic = 0x3230'4F45'4449'5651; // changes with the layout
constexpr uint32_t kSender = 1;   ///< The sender uses it.
constexpr uint32_t kReceiver = 2; ///< It is on its way to the receiver, or in use there.

struct Place {
  std::atomic<uint32_t> users; ///< kSender, kReceiver, both, or 0: free.
  std::atomic<uint32_t> round; ///< Counts how often it has been used, so that an old Note is recognized.
};

struct Header {
  std::atomic<uint64_t> magic; ///< Written last.
  uint32_t width;
  uint32_t height;
  uint32_t pixels;
  uint32_t count;
  uint64_t each;
  uint64_t first; ///< Where the pictures begin.
  shm::detail::User sender;
  shm::detail::User receiver;
  std::array<Place, FramePool::kMost> places;
};
static_assert(std::is_standard_layout_v<Header> && std::atomic<uint64_t>::is_always_lock_free);

struct Note {
  uint32_t index;
  uint32_t round;
  uint64_t number;
  int64_t taken;
  uint32_t bytes; ///< Of a Jpeg.
  bool full_range;
  bool standby; ///< Where there was nothing before, so one of an older version has it as 0.
};
using Notes = shm::SHMChannel<Note>;

std::string pixels_of_name(std::string_view name) { return "qv." + std::string(name); }
std::string notes_of_name(std::string_view name) { return "qn." + std::string(name); }

void let_go(Header &h, uint32_t index, uint32_t who) noexcept { h.places[index].users.fetch_and(~who, std::memory_order_acq_rel); }

/// What a receiver that has ended had. The channel may still have notes; their pictures are not theirs any more.
void forget_receiver(Header &h, std::size_t count) noexcept {
  for (uint32_t i = 0; i < count; ++i) let_go(h, i, kReceiver);
}

} // namespace

// ─── Sender ───────────────────────────────────────────────────────────────────

struct SharedOutput::State : std::enable_shared_from_this<SharedOutput::State> {
  struct Slot final : Buffer {
    State *home = nullptr;
    uint32_t index = 0;
    std::shared_ptr<State> keep;
    void release() noexcept override {
      const auto state = std::move(keep);
      let_go(*state->header, index, kSender);
    }
  };

  State() = default;
  State(const State &) = delete;
  State &operator=(const State &) = delete;
  ~State() {
    if (header == nullptr) return;
    if (notes) notes->close();
    shm::detail::leave_user(header->sender);
    // Only the names: a receiver may be looking at the last pictures.
    (void)shm::SHMSegment::unlink(pixels_name);
    (void)Notes::unlink(notes_name);
  }
  [[nodiscard]] uint8_t *memory(uint32_t i) const noexcept {
    return static_cast<uint8_t *>(segment.base()) + first + i * each;
  }

  std::string pixels_name;
  std::string notes_name;
  shm::SHMSegment segment;
  Header *header = nullptr;
  Notes::Ptr notes;
  // Not read from the memory again: the other process could have damaged it.
  Format format{};
  std::size_t first = 0;
  std::size_t each = 0;
  std::vector<Slot> slots;
  std::atomic<uint64_t> dropped{0};
};

Result<SharedOutput> SharedOutput::create(std::string_view name, const Format &format, uint32_t pictures) {
  if (name.empty() || !format.valid() || pictures < 2 || pictures > FramePool::kMost) return failed(std::errc::invalid_argument);
  const std::string pixels = pixels_of_name(name);
  if (const auto old = shm::SHMSegment::open(pixels)) {
    const auto *h = static_cast<const Header *>(old->base());
    if (old->size() >= sizeof(Header) && h->magic.load() == kMagic && h->sender.who.load() != 0 && !shm::detail::user_has_ended(h->sender))
      return failed(std::errc::device_or_resource_busy);
  }
  (void)shm::SHMSegment::unlink(pixels);
  (void)Notes::unlink(notes_of_name(name));

  const std::size_t each = FramePool::bytes_each(format);
  const std::size_t first = FramePool::bytes_each({.width = static_cast<uint32_t>(sizeof(Header)), .height = 1, .pixels = Pixels::Gray}); // whole pages
  auto segment = shm::SHMSegment::create(pixels, first + each * pictures);
  if (!segment) return std::unexpected(segment.error());
  auto notes = Notes::create(notes_of_name(name), std::size_t{2} * pictures);
  if (!notes) {
    (void)shm::SHMSegment::unlink(pixels);
    return std::unexpected(notes.error());
  }
  auto s = std::make_shared<State>();
  s->pixels_name = pixels;
  s->notes_name = notes_of_name(name);
  s->segment = std::move(*segment);
  s->notes = std::move(*notes);
  s->format = format;
  s->first = first;
  s->each = each;
  auto *h = static_cast<Header *>(s->segment.base()); // all 0 so far
  h->width = format.width;
  h->height = format.height;
  h->pixels = static_cast<uint32_t>(format.pixels);
  h->count = pictures;
  h->each = each;
  h->first = first;
  (void)shm::detail::become_user(h->sender);
  s->header = h;
  s->slots = std::vector<State::Slot>(pictures);
  for (uint32_t i = 0; i < pictures; ++i) {
    s->slots[i].home = s.get();
    s->slots[i].index = i;
  }
  h->magic.store(kMagic);
  return SharedOutput(std::move(s));
}

Frame SharedOutput::room() noexcept {
  State &s = *state_;
  bool forgotten = false;
  for (std::size_t look = 0; look < 2 + s.slots.size(); ++look) {
    for (State::Slot &slot : s.slots) {
      Place &p = s.header->places[slot.index];
      uint32_t none = 0;
      if (p.users.load(std::memory_order_relaxed) != 0 || !p.users.compare_exchange_strong(none, kSender, std::memory_order_acq_rel)) continue;
      p.round.fetch_add(1, std::memory_order_relaxed);
      slot.keep = state_;
      return {slot, s.format, planes_at(s.memory(slot.index), s.format)};
    }
    // Perhaps the receiver has ended with all of them, or left while one was sent.
    if (has_receiver() && !shm::detail::user_has_ended(s.header->receiver)) {
      if (!drop_oldest()) break; // it has all of them in use
    } else {
      if (std::exchange(forgotten, true)) break;
      forget_receiver(*s.header, s.slots.size());
    }
  }
  return {};
}

/// The receiver has not looked at it yet, and now it will not. What it has taken stays as it is.
bool SharedOutput::drop_oldest() noexcept {
  State &s = *state_;
  const auto note = s.notes->try_recv();
  if (!note) return false;
  const Note &n = *note->get();
  if (n.index < s.slots.size() && s.header->places[n.index].round.load(std::memory_order_relaxed) == n.round) let_go(*s.header, n.index, kReceiver);
  s.dropped.fetch_add(1, std::memory_order_relaxed);
  return true;
}

bool SharedOutput::send(const Frame &frame) noexcept {
  State &s = *state_;
  if (!frame || frame.format() != s.format || !has_receiver()) return false;
  const auto at = reinterpret_cast<uintptr_t>(frame.plane().data);
  const auto begin = reinterpret_cast<uintptr_t>(s.memory(0));
  Frame ours;
  if (at >= begin && at < begin + s.each * s.slots.size()) {
    ours = frame;
  } else {
    ours = room();
    if (!ours) {
      s.dropped.fetch_add(1, std::memory_order_relaxed);
      return false;
    }
    for (int i = 0; i < s.format.planes(); ++i) {
      const auto from = frame.plane(static_cast<std::size_t>(i));
      const auto to = ours.edit(static_cast<std::size_t>(i));
      if (from.stride == to.stride && from.stride == from.row_bytes) std::memcpy(to.data, from.data, from.stride * from.rows);
      else
        for (uint32_t y = 0; y < from.rows; ++y) std::memcpy(to.row(y), from.row(y), from.row_bytes);
    }
  }
  const auto index = static_cast<uint32_t>((reinterpret_cast<uintptr_t>(ours.plane().data) - begin) / s.each);
  Place &p = s.header->places[index];
  const bool again = (p.users.fetch_or(kReceiver, std::memory_order_acq_rel) & kReceiver) != 0; // the same picture as before
  const Note note{.index = index,
                  .round = p.round.load(std::memory_order_relaxed),
                  .number = frame.number,
                  .taken = frame.taken.time_since_epoch().count(),
                  .bytes = frame.plane().row_bytes,
                  .full_range = frame.full_range,
                  .standby = frame.standby};
  if (s.notes->try_send(note)) return true;
  if (!again) let_go(*s.header, index, kReceiver);
  s.dropped.fetch_add(1, std::memory_order_relaxed);
  return false;
}

bool SharedOutput::has_receiver() const noexcept { return state_->header->receiver.who.load(std::memory_order_relaxed) != 0; }
const Format &SharedOutput::format() const noexcept { return state_->format; }
uint64_t SharedOutput::dropped() const noexcept { return state_->dropped.load(std::memory_order_relaxed); }

// ─── Receiver ─────────────────────────────────────────────────────────────────

namespace {

/// The memory as the receiver sees it. Lives until the last of its pictures is gone.
struct Received {
  struct Slot final : Buffer {
    Slot() noexcept : Buffer(true) {}
    uint32_t index = 0;
    std::shared_ptr<Received> keep;
    void release() noexcept override {
      const auto all = std::move(keep);
      all->busy.fetch_and(~(uint64_t{1} << index));
      let_go(*all->header, index, kReceiver);
    }
  };

  Received() = default;
  Received(const Received &) = delete;
  Received &operator=(const Received &) = delete;
  ~Received() {
    if (header == nullptr) return;
    forget_receiver(*header, count);
    shm::detail::leave_user(header->receiver);
  }

  shm::SHMSegment segment;
  Header *header = nullptr;
  // Checked once, and not read again: the other process could change them.
  Format format{};
  uint32_t count = 0;
  std::size_t each = 0;
  std::size_t first = 0;
  std::vector<Slot> slots;
  std::atomic<uint64_t> busy{0}; ///< Those with a Frame here.
};

class SharedSource final : public detail::Base {
public:
  SharedSource(std::string name, std::shared_ptr<Received> all, Notes::Ptr notes, const Options &o)
      : name_(std::move(name)), all_(std::move(all)), notes_(std::move(notes)), newest_(o.newest), stall_(o.stall) {}
  ~SharedSource() override { notes_->stop(); }

  [[nodiscard]] std::string name() const override { return name_; }
  [[nodiscard]] Format format() const override { return all_->format; }
  Result<void> start() override { return {}; }
  Step<std::optional<Frame>> next() override {
    if (!stopped_.load(std::memory_order_relaxed))
      if (auto f = take()) return std::optional<Frame>(count(std::move(*f)));
    return wait();
  }
  void stop() noexcept override {
    stopped_.store(true);
    notes_->stop();
  }
  Controls &controls() override { return controls_; }

private:
  /// Of those that are there, the one to give.
  std::optional<Frame> take() {
    std::optional<Frame> newest;
    while (const auto note = notes_->try_recv()) {
      auto f = understand(*note->get());
      if (!f) continue;
      if (newest) drop();
      newest = std::move(f);
      if (!newest_) break;
    }
    return newest;
  }

  std::optional<Frame> understand(const Note &n) {
    if (n.index >= all_->count) return std::nullopt;
    const Place &p = all_->header->places[n.index];
    // Of an earlier receiver, or the sender does not do what it should.
    if ((p.users.load(std::memory_order_acquire) & kReceiver) == 0 || p.round.load(std::memory_order_relaxed) != n.round) return std::nullopt;
    const uint64_t bit = uint64_t{1} << n.index;
    if ((all_->busy.fetch_or(bit) & bit) != 0) return std::nullopt;
    auto &slot = all_->slots[n.index];
    slot.keep = all_;
    auto *memory = static_cast<uint8_t *>(all_->segment.base()) + all_->first + n.index * all_->each;
    auto planes = planes_at(memory, all_->format);
    if (all_->format.pixels == Pixels::Jpeg) planes[0].row_bytes = std::min(planes[0].row_bytes, n.bytes);
    Frame f(slot, all_->format, planes);
    f.number = n.number;
    f.taken = Frame::Clock::time_point(Frame::Clock::duration(n.taken));
    f.full_range = n.full_range;
    f.standby = n.standby;
    return f;
  }

  Task<std::optional<Frame>> wait() {
    detail::Patience patience(stall_);
    while (!stopped_.load(std::memory_order_relaxed)) {
      auto r = co_await with_timeout(receive(*notes_), patience.quarter());
      if (!r && r.error() == std::errc::timed_out && patience.goes_on()) continue;
      if (!r) co_return stopped_.load() ? std::nullopt : fail(r.error());
      if (!*r) break; // the sender has ended
      auto f = understand(**r);
      if (newest_)
        if (auto newer = take()) {
          if (f) drop();
          f = std::move(newer);
        }
      if (f) co_return count(std::move(*f));
    }
    co_return std::nullopt;
  }
  static Task<std::optional<Note>> receive(Notes &notes) {
    const auto n = co_await notes.recv();
    if (!n) co_return std::nullopt;
    co_return *n->get();
  }

  std::string name_;
  std::shared_ptr<Received> all_;
  Notes::Ptr notes_;
  bool newest_;
  std::chrono::milliseconds stall_;
  std::atomic<bool> stopped_{false};
  ControlSet controls_;
};

} // namespace

std::optional<Result<SourcePtr>> detail::open_shared(const std::string &what, const Options &options) {
  if (!what.starts_with("shm:")) return std::nullopt;
  const std::string name = what.substr(4);
  auto segment = shm::SHMSegment::open(pixels_of_name(name));
  if (!segment) return std::unexpected(segment.error());
  auto all = std::make_shared<Received>();
  all->segment = std::move(*segment);
  if (all->segment.size() < sizeof(Header)) return failed(std::errc::bad_message);
  auto *h = static_cast<Header *>(all->segment.base());
  if (h->magic.load() != kMagic) return failed(std::errc::bad_message);
  all->format = {.width = h->width, .height = h->height, .pixels = static_cast<Pixels>(std::min<uint32_t>(h->pixels, 255))};
  all->count = h->count;
  all->each = h->each;
  all->first = h->first;
  if (all->format.pixels > Pixels::Jpeg || !all->format.valid() || all->count == 0 || all->count > FramePool::kMost ||
      all->each < all->format.bytes() || all->first < sizeof(Header) || all->first > all->segment.size() ||
      (all->segment.size() - all->first) / all->count < all->each)
    return failed(std::errc::bad_message);
  auto notes = Notes::open(notes_of_name(name));
  if (!notes) return std::unexpected(notes.error());
  if (!shm::detail::become_user(h->receiver)) return failed(std::errc::device_or_resource_busy);
  all->header = h; // which leaves again, whatever happens
  forget_receiver(*h, all->count); // of the one before
  while ((*notes)->try_recv()) {}
  all->slots = std::vector<Received::Slot>(all->count);
  for (uint32_t i = 0; i < all->count; ++i) all->slots[i].index = i;
  return std::make_shared<SharedSource>(what, std::move(all), std::move(*notes), options);
}

} // namespace qbuem::video
