#include <qbuem/core/cpu_hints.hpp>
#include <qbuem/core/reactor_base.hpp>
#include <qbuem/core/task.hpp>
#include <qbuem/core/ticks.hpp>

#include <algorithm>
#include <cerrno>
#include <csignal>
#include <limits>
#include <new>
#include <thread>
#include <utility>

namespace qbuem {

namespace {

constexpr int kMaxSignal = 64;

struct SignalOwner {
  std::atomic<ReactorBase *> reactor{nullptr};
  struct sigaction previous{};
};
std::array<SignalOwner, kMaxSignal> g_signals;
std::atomic<int> g_in_handler{0};
std::atomic<uint32_t> g_next_id{1};
static_assert(std::atomic<ReactorBase *>::is_always_lock_free && std::atomic<uint64_t>::is_always_lock_free,
              "used in a signal handler");

constexpr size_t index_of(EventType type) noexcept { return type == EventType::Read ? 0 : 1; }

std::unexpected<std::error_code> error(std::errc e) { return std::unexpected(std::make_error_code(e)); }

} // namespace

bool detail::Pace::look(uint64_t position) noexcept {
  const auto again_after = [&](uint64_t items) {
    step_.store(items, std::memory_order_relaxed);
    look_at_.store(position + items, std::memory_order_relaxed);
  };
  Turn &t = t_turn;
  const uint64_t step = step_.load(std::memory_order_relaxed);
  if (t.is_endless || Reactor::current() == nullptr) {
    look_at_.store(position + 1024, std::memory_order_relaxed);
    return false;
  }
  const uint64_t now = Ticks::now();
  if (t.began == 0) { // the first look in this turn
    t.began = t.looked = now;
    again_after(std::min<uint64_t>(step * 2, 64));
    return false;
  }
  const uint64_t all = Ticks::rough_ns(now - t.began);
  const uint64_t last = std::max<uint64_t>(Ticks::rough_ns(now - t.looked), 1);
  if (all >= Turn::kLongest) {
    step_.store(std::clamp<uint64_t>(step * Turn::kLongest / last / 2, 1, step), std::memory_order_relaxed); // asked again, it says the same
    return true;
  }
  // As many as there is time for if they take as long as the last ones, but not many more than those.
  t.looked = now;
  again_after(std::clamp<uint64_t>(step * (Turn::kLongest - all) / last, 1, std::min<uint64_t>(step * 4, 1024)));
  return false;
}

bool detail::look_at_io_time() noexcept {
  Turn &t = t_turn;
  if (t_immediate_io >= kMaxImmediateIo) return true;
  if (Reactor::current() == nullptr) return false;
  const uint64_t now = Ticks::now();
  if (t.began == 0) {
    t.began = now;
  } else if (const uint64_t all = Ticks::rough_ns(now - t.began); all >= Turn::kLongest) {
    t.io_step = std::max(t.io_step / 2, 1);
    t.io_look_at = 0; // the next turn begins with a look
    return true;
  } else {
    t.io_step = all < Turn::kLongest / 4 ? std::min(t.io_step * 2, 16) : 1;
  }
  t.io_look_at = t_immediate_io + t.io_step;
  return false;
}

ReactorBase::ReactorBase(bool keeps_interest)
    : keeps_interest_(keeps_interest), id_(g_next_id.fetch_add(1, std::memory_order_relaxed)) {
  injected_.reserve(kMaxEvents); // from then on there is hardly ever a need for more
}

ReactorBase::~ReactorBase() {
  while (!signals_.empty()) (void)unregister_signal(signals_.back()->sig);
}

size_t ReactorBase::run_leftovers() noexcept {
  Reactor *const previous = Reactor::current();
  Reactor::set_current(this);
  detail::t_turn.is_endless = true;
  size_t n = 0;
  begin_turn();
  // Of those that throw each is reported, and the others still have their turn.
  for (int failed = 0; failed < 4096; ++failed) {
    if (detail::guarded([&] {
          while ((soon_ != nullptr || inbox_.load(std::memory_order_relaxed) != nullptr) && n < 4096) n += static_cast<size_t>(run_soon_list());
          n += static_cast<size_t>(run_posted());
        }))
      break;
    ++n;
  }
  detail::t_turn.is_endless = false;
  Reactor::set_current(previous);
  return n;
}

/// What another thread has posted may already have run, and have led to the end of this reactor,
/// while that thread is still on its way out of post().
void ReactorBase::wait_for_posters() noexcept {
  { const std::lock_guard lock(post_mutex_); }
  while (waking_.load(std::memory_order_acquire) != 0) std::this_thread::yield();
}

void ReactorBase::shutdown() noexcept {
  wait_for_posters();
  unlink();
  for (int round = 0; round < 64 && run_leftovers() > 0; ++round) {}
  if (Reactor::current() == this) Reactor::set_current(nullptr);
}

/// What a callback holds may use the reactor when it is destroyed, and even ask for another callback.
void ReactorBase::drop_callbacks() noexcept {
  for (int round = 0; round < 64 && (callbacks_ != 0 || timers_.count() != 0); ++round) {
    for (size_t c = 0; c < watches_.size(); ++c) {
      if (!watches_[c]) continue;
      for (size_t k = 0; k < kChunk; ++k) {
        Watch &w = (*watches_[c])[k]; // stays where it is if there come to be more
        for (const size_t i : {size_t{0}, size_t{1}})
          if (w.callback[i]) set_callback(w, i, nullptr);
      }
    }
    for (uint32_t i = 0; i < timers_.capacity(); ++i)
      if (timers_.callback_at(i) != nullptr) timers_.cancel(timers_.id_at(i));
  }
}

void ReactorBase::end() noexcept {
  shutdown();
  while (!signals_.empty()) (void)unregister_signal(signals_.back()->sig);
  drop_callbacks();
  for (int round = 0; round < 64 && run_leftovers() > 0; ++round) {} // of those that were in the callbacks
  close_all();
}

// ─── File descriptors ────────────────────────────────────────────────────────

ReactorBase::Watch *ReactorBase::find(int fd) noexcept {
  const auto chunk = static_cast<size_t>(fd) / kChunk;
  if (fd < 0 || chunk >= watches_.size() || !watches_[chunk]) return nullptr;
  return &(*watches_[chunk])[static_cast<size_t>(fd) % kChunk];
}

/// Null if there is no memory.
ReactorBase::Watch *ReactorBase::find_or_create(int fd) noexcept {
  const auto chunk = static_cast<size_t>(fd) / kChunk;
  try {
    if (chunk >= watches_.size()) watches_.resize(chunk + 1);
    if (!watches_[chunk]) watches_[chunk] = std::make_unique<Chunk>();
  } catch (const std::bad_alloc &) {
    return nullptr;
  }
  return &(*watches_[chunk])[static_cast<size_t>(fd) % kChunk];
}

void ReactorBase::set_callback(Watch &w, size_t i, EventCallback fn) {
  callbacks_ += static_cast<size_t>(static_cast<bool>(fn)) - static_cast<size_t>(static_cast<bool>(w.callback[i]));
  // The old one goes last: what it holds may use the reactor when it is destroyed.
  const EventCallback old = std::exchange(w.callback[i], std::move(fn));
}

uint32_t ReactorBase::next_generation() noexcept {
  // 0 and the largest value are left to the backends.
  if (++generation_ == std::numeric_limits<uint32_t>::max()) generation_ = 1;
  return generation_;
}

std::error_code ReactorBase::start(int fd, Watch &w, size_t i, bool repeated) {
  const auto side = static_cast<Side>(1U << i);
  const uint32_t generation = next_generation();
  // Also if it has no callback at the moment: whoever holds its ticket relies on it.
  const auto others = static_cast<uint8_t>(w.armed & ~side);
  uint8_t changed = side;
  // Registered again without having been removed. io_uring would go on with the old poll as well,
  // which keeps the file open after close().
  if (!keeps_interest_ && (w.armed & side) != 0) disarm(fd, side, others, w.generation[i]);
  const std::error_code ec = arm(
      {.fd = fd, .side = side, .others = others, .known = w.armed != 0, .repeated = repeated, .generation = generation},
      changed);
  if (ec == std::errc::operation_not_permitted) {
    // epoll does not take regular files: they are always ready.
    w.generation[i] = generation;
    w.ticket[i] = 0;
    // Later, when it is done again after each callback, there may be no memory. So there is room for one from everybody.
    if (const size_t most = injected_.size() + callbacks_ + 1; !repeated && injected_.capacity() < most) injected_.reserve(2 * most);
    inject_event({.fd = fd, .generation = generation, .sides = side, .forced = true});
    return {};
  }
  if (ec) {
    w.armed &= static_cast<uint8_t>(~side);
    return ec;
  }
  if (!repeated) w.ticket[i] = generation; // else it is the same wait, and somebody may hold its ticket
  if ((changed & 1U) != 0) w.generation[0] = generation;
  if ((changed & 2U) != 0) w.generation[1] = generation;
  if ((changed & kReplaced) != 0) {
    w.armed = side;
    w.changed[1 - i] = true;
    set_callback(w, 1 - i, nullptr); // it belongs to the file that is gone
  } else {
    w.armed |= side;
  }
  return {};
}

void ReactorBase::arm_all_again() {
  for (size_t c = 0; c < watches_.size(); ++c) {
    if (!watches_[c]) continue;
    for (size_t k = 0; k < kChunk; ++k) {
      Watch &w = (*watches_[c])[k];
      if (w.armed == 0) continue;
      w.armed = 0;
      for (const size_t i : {size_t{0}, size_t{1}})
        if (w.callback[i]) (void)start(static_cast<int>(c * kChunk + k), w, i);
    }
  }
}

void ReactorBase::stop_watching(int fd, Watch &w, size_t i) {
  const auto side = static_cast<Side>(1U << i);
  if ((w.armed & side) == 0) return;
  w.armed &= static_cast<uint8_t>(~side);
  disarm(fd, side, w.armed, w.generation[i]);
}

Result<void> ReactorBase::register_event(int fd, EventType type, EventCallback callback) {
  if (fd < 0) return error(std::errc::bad_file_descriptor);
  if (type == EventType::Error) return error(std::errc::invalid_argument);
  if (!callback) return unregister_event(fd, type);

  Watch *const watch = find_or_create(fd);
  if (watch == nullptr) return error(std::errc::not_enough_memory);
  Watch &w = *watch;
  const size_t i = index_of(type);
  w.changed[i] = true;
  EventCallback old = std::exchange(w.callback[i], std::move(callback));
  if (!old) ++callbacks_;
  if (const std::error_code ec = start(fd, w, i)) {
    set_callback(w, i, nullptr);
    return std::unexpected(ec);
  }
  return {};
}

Result<void> ReactorBase::wait_event(int fd, EventType type, EventCallback callback, uint64_t &ticket) {
  const size_t i = index_of(type);
  if (callback && is_watching(fd, type, ticket)) {
    Watch &w = *find(fd);
    w.changed[i] = true;
    set_callback(w, i, std::move(callback));
    return {};
  }
  ticket = 0;
  auto r = register_event(fd, type, std::move(callback));
  if (const Watch *w = find(fd); r && w != nullptr && w->ticket[i] != 0)
    ticket = uint64_t{id_} << 32 | w->ticket[i];
  return r;
}

bool ReactorBase::is_watching(int fd, EventType type, uint64_t ticket) noexcept {
  if (ticket == 0) return false;
  const Watch *w = find(fd);
  const size_t i = index_of(type);
  return w != nullptr && (w->armed >> i & 1U) != 0 && (uint64_t{id_} << 32 | w->ticket[i]) == ticket;
}

Result<void> ReactorBase::unregister_event(int fd, EventType type) {
  Watch *w = find(fd);
  if (w == nullptr || type == EventType::Error) return {};
  const size_t i = index_of(type);
  w->changed[i] = true;
  EventCallback old = std::exchange(w->callback[i], nullptr); // destroyed at the end
  if (old) --callbacks_;
  if (!keeps_interest_) stop_watching(fd, *w, i);
  return {};
}

void ReactorBase::forget(int fd) noexcept {
  Watch *w = find(fd);
  if (w == nullptr) return;
  for (const size_t i : {size_t{0}, size_t{1}}) {
    w->changed[i] = true;
    EventCallback old = std::exchange(w->callback[i], nullptr); // destroyed at the end
    if (old) --callbacks_;
    stop_watching(fd, *w, i);
  }
}

int ReactorBase::deliver(const Event &e, size_t i) {
  const auto side = static_cast<uint8_t>(1U << i);
  Watch *w = find(e.fd);
  // Another generation: the event is from before the last registration. If it is still true, the
  // kernel has reported it again.
  if (w == nullptr || (e.sides & side) == 0 || w->generation[i] != e.generation) return 0;
  if (!e.forced && (w->armed & side) == 0) return 0;
  if (!w->callback[i]) {
    stop_watching(e.fd, *w, i);
    return 0;
  }
  if (e.ended) w->ticket[i] = 0;
  if (e.rearm || e.forced) w->armed &= static_cast<uint8_t>(~side);

  // The callback runs from the stack, because it may remove or replace itself. If it did
  // neither, it goes back, also when it throws, and is called for the next event as well.
  struct Running {
    ReactorBase &r;
    const Event &e;
    Watch &w;
    size_t i;
    EventCallback fn;
    Running(ReactorBase &reactor, const Event &event, Watch &watch, size_t index)
        : r(reactor), e(event), w(watch), i(index), fn(std::move(watch.callback[index])) {
      w.changed[i] = false;
      --r.callbacks_;
    }
    Running(const Running &) = delete;
    Running &operator=(const Running &) = delete;
    ~Running() {
      if (w.changed[i]) return;
      w.callback[i] = std::move(fn);
      ++r.callbacks_;
      if (e.rearm && w.callback[i]) (void)r.start(e.fd, w, i, true);
    }
  };
  {
    Running run(*this, e, *w, i);
    detail::t_immediate_io = 0;
    detail::t_turn.began = 0;
    detail::t_turn.io_look_at = 0;
    run.fn(e.fd);
  }
  return 1;
}

int ReactorBase::dispatch_events() {
  int n = 0;
  while (event_next_ < event_count_) {
    const Event e = events_[event_next_];
    // One side at a time: if its callback throws, the other one still has its turn, in the next round.
    const auto side = static_cast<uint8_t>(e.sides & (~e.sides + 1U));
    events_[event_next_].sides = static_cast<uint8_t>(e.sides & ~side);
    if (events_[event_next_].sides == 0) ++event_next_;
    if (side != 0) n += deliver(e, side == kRead ? 0 : 1);
  }
  return n;
}

// ─── Timers ──────────────────────────────────────────────────────────────────

uint64_t ReactorBase::now_ns() const noexcept {
  return static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - origin_).count());
}

// Who cancels a timer that is over must not hit another one that has the same number, so each of the 2^31 comes back as late
// as possible: the lowest bits are the index, only as many as are needed now, and the others count how often it has been used.
// When one bit more is needed all numbers begin above those that there have been. Never 0, never negative.
int ReactorBase::number_for(uint64_t id) noexcept {
  constexpr uint32_t kAll = std::numeric_limits<int>::max();
  const auto index = static_cast<uint32_t>(id);
  if (const int bits = std::bit_width(timers_.capacity() - 1); bits != index_bits_) {
    index_bits_ = bits;
    first_round_ = (largest_number_ >> static_cast<uint32_t>(bits)) + 1;
  }
  const auto number = [&] { return ((static_cast<uint32_t>(id >> 32U) + first_round_) << static_cast<uint32_t>(index_bits_) | index) & kAll; };
  if (number() == 0) ++first_round_;
  largest_number_ = std::max(largest_number_, number());
  return static_cast<int>(number());
}

Result<int> ReactorBase::register_timer(int timeout_ms, EventCallback callback) {
  return register_timer(std::chrono::nanoseconds(int64_t{timeout_ms} * 1'000'000), std::move(callback));
}

Result<int> ReactorBase::register_timer(std::chrono::nanoseconds delay, EventCallback callback) {
  constexpr uint64_t kUnit = uint64_t{1} << kUnitShift;
  constexpr int64_t kLongest = std::numeric_limits<int64_t>::max() / 2;
  const uint64_t now = now_ns();
  // The wheel's clock stands still while the loop waits, so count from the real time. Without
  // timers nothing keeps it up to date.
  if (timers_.count() == 0) timers_.tick((now >> kUnitShift) - timers_.now_ms());
  uint64_t units = 0;
  if (delay.count() > 0) {
    const uint64_t due = now + static_cast<uint64_t>(std::min<int64_t>(delay.count(), kLongest));
    units = ((due + kUnit - 1) >> kUnitShift) - timers_.now_ms(); // rounded up: never early
  }
  const uint64_t id = timers_.schedule(units, TimerCallback{std::move(callback)}, kMaxTimers);
  if (id == decltype(timers_)::kInvalid) return error(std::errc::not_enough_memory);
  return timers_.callback_at(static_cast<uint32_t>(id))->number = number_for(id);
}

Result<void> ReactorBase::unregister_timer(int timer_id) {
  if (timer_id <= 0) return {};
  const auto number = static_cast<uint32_t>(timer_id);
  uint32_t before = 0xFFFFFFFFU;
  for (int bits = index_bits_; bits > 0; --bits) { // there may have been fewer when it was made
    const uint32_t index = number & ((1U << static_cast<uint32_t>(bits)) - 1);
    if (index == std::exchange(before, index)) continue;
    const TimerCallback *t = timers_.callback_at(index);
    if (t == nullptr || t->number != timer_id) continue;
    timers_.cancel(timers_.id_at(index));
    break;
  }
  return {};
}

int ReactorBase::run_timers() {
  if (timers_.count() == 0) return 0;
  detail::t_immediate_io = 0;
  detail::t_turn.began = 0;
    detail::t_turn.io_look_at = 0;
  return static_cast<int>(timers_.tick((now_ns() >> kUnitShift) - timers_.now_ms()));
}

// ─── post() ──────────────────────────────────────────────────────────────────

void ReactorBase::post(PostCallback fn) {
  {
    const std::lock_guard lock(post_mutex_);
    posts_.push_back(std::move(fn));
    // A loop that is awake looks at posted_ before it sleeps, so only one that sleeps needs the
    // system call. It says that it sleeps and then looks; here it is the other way round, and all
    // of that is sequentially consistent: one of the two sees the other.
    if (posted_.exchange(true, std::memory_order_seq_cst) || !asleep_.load(std::memory_order_seq_cst)) return;
    waking_.fetch_add(1, std::memory_order_relaxed); // see wait_for_posters()
  }
  wake();
  waking_.fetch_sub(1, std::memory_order_release); // the last that this touches
}

void ReactorBase::append(Soon *s, Soon *&first, Soon *&last) noexcept {
  s->next_ = nullptr;
  s->before_ = last;
  (last != nullptr ? last->next_ : first) = s;
  last = s;
}
void ReactorBase::run_soon(Soon *s) noexcept { append(s, soon_, soon_last_); }
void ReactorBase::run_next_turn(Soon *s) noexcept { append(s, next_turn_, next_turn_last_); }
void ReactorBase::begin_turn() noexcept {
  if (next_turn_ == nullptr) return;
  next_turn_->before_ = soon_last_;
  (soon_last_ != nullptr ? soon_last_->next_ : soon_) = next_turn_;
  soon_last_ = next_turn_last_;
  next_turn_ = next_turn_last_ = nullptr;
}
void ReactorBase::run_soon_from_any(Soon *s) noexcept {
  waking_.fetch_add(1, std::memory_order_relaxed); // see wait_for_posters()
  Soon *newest = inbox_.load(std::memory_order_relaxed);
  do s->next_ = newest;
  while (!inbox_.compare_exchange_weak(newest, s, std::memory_order_seq_cst, std::memory_order_relaxed));
  // As in post(). If there was one before, whoever put it there has looked, or is about to.
  if (newest == nullptr && asleep_.load(std::memory_order_seq_cst)) wake();
  waking_.fetch_sub(1, std::memory_order_release); // the last that this touches
}
void ReactorBase::take_inbox() noexcept {
  if (inbox_.load(std::memory_order_relaxed) == nullptr) return;
  Soon *oldest = nullptr;
  for (Soon *s = inbox_.exchange(nullptr, std::memory_order_acquire); s != nullptr;) {
    Soon *const next = s->next_;
    s->next_ = oldest;
    oldest = s;
    s = next;
  }
  while (oldest != nullptr) {
    Soon *const next = oldest->next_;
    run_soon(oldest);
    oldest = next;
  }
}
void ReactorBase::cancel_soon(Soon *s) noexcept {
  take_inbox(); // it may be there
  if (s->before_ == nullptr && s != soon_ && s != next_turn_) return; // in no list: the others stay where they are
  // At an end of a list it is one of two lists.
  (s->before_ != nullptr ? s->before_->next_ : soon_ == s ? soon_ : next_turn_) = s->next_;
  (s->next_ != nullptr ? s->next_->before_ : soon_last_ == s ? soon_last_ : next_turn_last_) = s->before_;
  s->next_ = s->before_ = nullptr;
}
/// So many before other threads and the kernel are asked.
constexpr int kSoonAtOnce = 256;

int ReactorBase::run_soon_list() {
  take_inbox();
  int n = 0;
  for (; soon_ != nullptr && n < kSoonAtOnce; ++n) {
    Soon *const s = soon_;
    if (soon_ = s->next_; soon_ == nullptr) soon_last_ = nullptr;
    else soon_->before_ = nullptr;
    detail::t_immediate_io = 0;
    detail::t_turn.began = 0;
    detail::t_turn.io_look_at = 0;
    s->run_(s);
  }
  return n;
}

int ReactorBase::run_posted() {
  if (post_next_ == running_posts_.size()) {
    running_posts_.clear();
    if (running_posts_.capacity() > 4096) running_posts_.shrink_to_fit();
    post_next_ = 0;
    if (!posted_.exchange(false, std::memory_order_acq_rel)) return 0;
    const std::lock_guard lock(post_mutex_);
    posts_.swap(running_posts_);
  }
  int n = 0;
  while (post_next_ < running_posts_.size()) {
    PostCallback fn = std::move(running_posts_[post_next_++]);
    detail::t_immediate_io = 0;
    detail::t_turn.began = 0;
    detail::t_turn.io_look_at = 0;
    if (fn) fn();
    ++n;
  }
  return n;
}

void ReactorBase::stop() {
  waking_.fetch_add(1, std::memory_order_relaxed);
  running_.store(false, std::memory_order_release);
  interrupted_.store(true, std::memory_order_seq_cst);
  wake();
  waking_.fetch_sub(1, std::memory_order_release);
}

bool ReactorBase::is_running() const { return running_.load(std::memory_order_acquire); }

// ─── Signals ─────────────────────────────────────────────────────────────────

// A handler works for the whole process, whichever thread the kernel picks. signalfd would need
// the signal to be blocked in every thread, and a kqueue filter needs it to be ignored.
void ReactorBase::on_signal(int sig) noexcept {
  const int saved = errno;
  g_in_handler.fetch_add(1);
  if (ReactorBase *r = g_signals[static_cast<size_t>(sig)].reactor.load()) {
    r->pending_signals_.fetch_or(uint64_t{1} << sig);
    r->interrupted_.store(true);
    r->wake();
  }
  g_in_handler.fetch_sub(1);
  errno = saved;
}

Result<void> ReactorBase::register_signal(int sig, EventCallback callback) {
  if (sig <= 0 || sig >= kMaxSignal || !callback) return error(std::errc::invalid_argument);
  for (auto &slot : signals_) {
    if (slot->sig == sig) {
      slot->callback = std::move(callback);
      return {};
    }
  }
  SignalOwner &owner = g_signals[static_cast<size_t>(sig)];
  ReactorBase *nobody = nullptr;
  if (!owner.reactor.compare_exchange_strong(nobody, this)) return error(std::errc::device_or_resource_busy);
  signals_.push_back(std::make_unique<SignalSlot>(sig, std::move(callback)));

  struct sigaction action{};
  action.sa_handler = &ReactorBase::on_signal;
  action.sa_flags = SA_RESTART;
  sigemptyset(&action.sa_mask);
  if (sigaction(sig, &action, &owner.previous) != 0) {
    const int e = errno;
    signals_.pop_back();
    owner.reactor.store(nullptr);
    return std::unexpected(std::error_code(e, std::system_category()));
  }
  return {};
}

Result<void> ReactorBase::unregister_signal(int sig) {
  const auto it = std::ranges::find_if(signals_, [sig](const auto &s) { return s->sig == sig; });
  if (it == signals_.end()) return {};
  SignalOwner &owner = g_signals[static_cast<size_t>(sig)];
  sigaction(sig, &owner.previous, nullptr);
  while (g_in_handler.load() != 0) {} // another thread may be in the handler, for a moment
  pending_signals_.fetch_and(~(uint64_t{1} << sig));
  const std::unique_ptr<SignalSlot> released = std::move(*it);
  signals_.erase(it);
  owner.reactor.store(nullptr);
  return {};
}

int ReactorBase::run_signals() {
  if (pending_signals_.load(std::memory_order_relaxed) == 0) return 0;
  int n = 0;
  for (int sig = 1; sig < kMaxSignal; ++sig) { // one after the other: if a callback throws, the rest is still pending
    const uint64_t bit = uint64_t{1} << sig;
    if ((pending_signals_.load() & bit) == 0 || (pending_signals_.fetch_and(~bit) & bit) == 0) continue;
    const auto it = std::ranges::find_if(signals_, [sig](const auto &s) { return s->sig == sig; });
    if (it == signals_.end()) continue;
    struct Running { // it goes back also when it throws
      ReactorBase &r;
      SignalSlot *slot;
      EventCallback fn;
      Running(ReactorBase &reactor, SignalSlot *s) : r(reactor), slot(s), fn(std::move(s->callback)) {}
      Running(const Running &) = delete;
      Running &operator=(const Running &) = delete;
      ~Running() { // still registered, and not with another callback?
        const auto again = std::ranges::find_if(r.signals_, [this](const auto &s) { return s.get() == slot; });
        if (again != r.signals_.end() && !slot->callback) slot->callback = std::move(fn);
      }
    } run(*this, it->get());
    run.fn(sig);
    ++n;
  }
  return n;
}

// ─── The loop ────────────────────────────────────────────────────────────────

int64_t ReactorBase::wait_time(int timeout_ms) const noexcept {
  if (!injected_.empty() || post_next_ < running_posts_.size() || posted_.load(std::memory_order_acquire))
    return 0;
  int64_t ns = timeout_ms < 0 ? -1 : int64_t{timeout_ms} * 1'000'000;
  if (timers_.count() != 0 && ns != 0) {
    const uint64_t at = (timers_.now_ms() + timers_.next_wakeup_ms()) << kUnitShift;
    const uint64_t now = now_ns();
    const auto left = at > now ? static_cast<int64_t>(at - now) : int64_t{0};
    if (ns < 0 || left < ns) ns = left;
  }
  return ns;
}

void ReactorBase::add_poller(Poller *p) noexcept {
  ++poller_count_;
  p->before_ = nullptr;
  p->next_ = pollers_;
  if (pollers_ != nullptr) pollers_->before_ = p;
  pollers_ = p;
}

void ReactorBase::remove_poller(Poller *p) noexcept {
  --poller_count_;
  (p->before_ != nullptr ? p->before_->next_ : pollers_) = p->next_;
  if (p->next_ != nullptr) p->next_->before_ = p->before_;
}

void ReactorBase::look_around() {
  for (Poller *p = pollers_; p != nullptr;) {
    Poller *const next = p->next_;
    if (p->look()) remove_poller(p);
    p = next;
  }
}

/// Look again and again instead of sleeping, but not longer than `ns`.
int ReactorBase::busy_poll(int64_t ns) {
  int64_t left = busy_poll_ns_.load(std::memory_order_relaxed);
  if (ns > 0) left = std::min(left, ns);
  const uint64_t begin = now_ns();
  if (begin < crowded_until_) return 0;
  const uint64_t end = begin + static_cast<uint64_t>(left);
  bool ask = expects_events();
  do {
    if (ask) {
      if (const int failed = wait(0); failed != 0 || event_count_ != 0 || !injected_.empty()) return failed;
      // Whoever is to be served next may be waiting for this very CPU: Linux likes to wake the peer
      // of a socket where the message was sent. Without this it would wait until the limit is over.
      const uint64_t before = now_ns();
      std::this_thread::yield();
      // Somebody else computes on this CPU. Then the system wakes a thread that sleeps at the right
      // moment, but one that has yielded has to wait for its turn, which takes milliseconds.
      // Once is nothing: anything may interrupt us.
      if (const uint64_t after = now_ns(); after - before <= kCrowdedNs) {
        if (++short_yields_ == 64) long_yields_ = 0;
      } else {
        short_yields_ = 0;
        if (++long_yields_ == 4) {
          long_yields_ = 0;
          crowded_until_ = after + kCrowdedForNs;
          return 0;
        }
      }
    }
    // Asking the kernel takes some hundred nanoseconds, looking at memory almost nothing.
    const int looks = expects_events() ? 32 : 512;
    for (int i = 0; i < looks; ++i) {
      look_around();
      if (has_work()) return 0;
      cpu_pause();
    }
    ask = true;
  } while (now_ns() < end);
  return 0;
}

int ReactorBase::wait_for_work(int timeout_ms) {
  const auto time_left = [&] { return has_work() ? 0 : wait_time(timeout_ms); };
  look_around();
  int64_t ns = time_left();
  if (ns != 0 && busy_poll_ns_.load(std::memory_order_relaxed) > 0) {
    // What it has found comes first, the kernel has only just been asked.
    if (const int failed = busy_poll(ns); failed != 0 || event_count_ != 0 || !injected_.empty() || has_work()) return failed;
    ns = time_left();
    if (timeout_ms > 0 && ns != 0) // part of it is over
      ns = std::max<int64_t>(ns - busy_poll_ns_.load(std::memory_order_relaxed), 0);
  }
  if (ns == 0) {
    if (!expects_events() && ++not_asked_ % 64 != 0) return 0;
    return wait(0);
  }
  if (pollers_ != nullptr) {
    while (Poller *const p = pollers_) {
      remove_poller(p);
      try {
        p->before_sleep();
      } catch (...) { // no memory for it: ask it again after a moment, and do not sleep for longer
        add_poller(p);
        ns = std::min<uint64_t>(static_cast<uint64_t>(ns), 1'000'000);
        break;
      }
    }
    ns = std::min<uint64_t>(static_cast<uint64_t>(ns), static_cast<uint64_t>(time_left())); // -1 is the longest
  }
  asleep_.store(true, std::memory_order_seq_cst);
  const int failed = wait(has_work() ? 0 : ns);
  asleep_.store(false, std::memory_order_relaxed);
  return failed;
}

Result<int> ReactorBase::poll(int timeout_ms) {
  if (polling_) return error(std::errc::resource_deadlock_would_occur);
  struct Polling {
    ReactorBase &r;
    explicit Polling(ReactorBase &reactor) : r(reactor) { r.polling_ = true; }
    Polling(const Polling &) = delete;
    Polling &operator=(const Polling &) = delete;
    ~Polling() {
      r.polling_ = false;
    }
  } const guard(*this);

  for (;;) {
    int n = 0;
    int failed = 0;
    // Events are left over if a callback threw: the kernel will not report them again.
    if (event_next_ == event_count_) {
      event_next_ = event_count_ = 0;
      if (!injected_.empty()) {
        const size_t k = std::min(injected_.size(), kMaxEvents);
        std::copy_n(injected_.begin(), k, events_.begin());
        injected_.erase(injected_.begin(), injected_.begin() + static_cast<std::ptrdiff_t>(k));
        event_count_ = k;
      } else {
        failed = wait_for_work(timeout_ms);
        if (failed != 0 && failed != EINTR)
          return std::unexpected(std::error_code(failed, std::system_category()));
      }
    }
    begin_turn();
    n += dispatch_events();
    if (has_finished_) n += run_finished();
    // What these post in turn comes next, without asking the kernel in between, but not for ever.
    // Whoever has had its 100 us and goes on in the next turn would otherwise have 16 of them now.
    const detail::Stopwatch rounds;
    for (int round = 0; round < 16; ++round) {
      const int soon = run_soon_list();
      const int ran = soon + run_posted();
      n += ran;
      if (ran == 0 || soon == kSoonAtOnce || rounds.is_over()) break;
    }
    n += run_timers();
    const bool interrupted = interrupted_.exchange(false, std::memory_order_acq_rel);
    n += run_signals();
    // With a limit the caller comes back anyway. Without one only a reason to return counts, not
    // the wheel moving a timer down a level or a foreign signal.
    if (n > 0 || timeout_ms >= 0 || interrupted) return n;
  }
}

} // namespace qbuem
