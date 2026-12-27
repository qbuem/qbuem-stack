#include <qbuem/video/stream.hpp>

#include <algorithm>
#include <condition_variable>

namespace qbuem::video {

namespace {

class JpegEncoder final : public Encoder {
public:
  explicit JpegEncoder(int quality) {
    controls_.add({.name = "quality", .kind = Control::Kind::Integer, .min = 1, .max = 100, .preset = static_cast<double>(std::clamp(quality, 1, 100))},
                  quality_);
  }
  [[nodiscard]] std::string_view media_type() const noexcept override { return "image/jpeg"; }
  Result<void> encode(const Frame &frame, Packet &out) override {
    out.key = true;
    out.bytes.reserve(last_ + last_ / 8);
    const auto r = encode_jpeg(frame, static_cast<int>(quality_.load(std::memory_order_relaxed)), out.bytes);
    last_ = out.bytes.size();
    return r;
  }
  Controls &controls() override { return controls_; }

private:
  std::atomic<double> quality_{80};
  ControlSet controls_;
  std::size_t last_ = 0;
};

} // namespace

std::unique_ptr<Encoder> jpeg_encoder(int quality) { return std::make_unique<JpegEncoder>(quality); }

// ─── Broadcast ────────────────────────────────────────────────────────────────

Broadcast::Viewer &Broadcast::Viewer::operator=(Viewer &&o) noexcept {
  if (this != &o) {
    leave();
    state_ = std::move(o.state_);
    seat_ = std::move(o.seat_);
  }
  return *this;
}

void Broadcast::Viewer::leave() noexcept {
  if (!state_) return;
  const std::scoped_lock lock(state_->mutex);
  std::erase(state_->seats, seat_);
  state_->viewers.store(state_->seats.size(), std::memory_order_relaxed);
}

Broadcast::Viewer Broadcast::subscribe(std::size_t waiting) {
  auto seat = std::make_shared<Seat>(waiting);
  const std::scoped_lock lock(state_->mutex);
  if (state_->closed) {
    seat->waiting.close();
  } else {
    state_->seats.push_back(seat);
    state_->viewers.store(state_->seats.size(), std::memory_order_relaxed);
    state_->joined.fetch_add(1, std::memory_order_relaxed);
  }
  return {state_, std::move(seat)};
}

void Broadcast::publish(PacketPtr packet) { // NOLINT(performance-unnecessary-value-param)
  const std::scoped_lock lock(state_->mutex);
  for (const auto &s : state_->seats) {
    if (s->lost && !packet->key) {
      s->missed.fetch_add(1, std::memory_order_relaxed);
      continue;
    }
    if (!s->waiting.try_send(packet)) { // too slow: what waits is old by now
      while (s->waiting.try_recv()) s->missed.fetch_add(1, std::memory_order_relaxed);
      if (!packet->key || !s->waiting.try_send(packet)) {
        s->lost = true;
        s->missed.fetch_add(1, std::memory_order_relaxed);
        continue;
      }
    }
    s->lost = false;
  }
}

void Broadcast::close() noexcept {
  const std::scoped_lock lock(state_->mutex);
  state_->closed = true;
  for (const auto &s : state_->seats) s->waiting.close();
}

// ─── Streamer ─────────────────────────────────────────────────────────────────

struct Streamer::State {
  std::unique_ptr<Encoder> encoder;
  std::mutex mutex;
  std::condition_variable idle;
  bool busy = false;       // By the mutex, as the next two.
  std::error_code error;
  uint64_t joined = 0;
  std::atomic<uint64_t> skipped{0};
};

Streamer::Streamer(std::unique_ptr<Encoder> encoder, Broadcast &to, OffloadPool &threads) : state_(std::make_shared<State>()), to_(to), threads_(threads) {
  state_->encoder = std::move(encoder);
}

Streamer::~Streamer() {
  std::unique_lock lock(state_->mutex);
  state_->idle.wait(lock, [this] { return !state_->busy; });
}

Frame Streamer::operator()(Frame frame) {
  if (to_.viewers() == 0 || !frame) return frame;
  {
    const std::scoped_lock lock(state_->mutex);
    if (state_->busy) {
      state_->skipped.fetch_add(1, std::memory_order_relaxed);
      return frame;
    }
    state_->busy = true;
    if (const uint64_t joined = to_.joined(); joined != std::exchange(state_->joined, joined)) state_->encoder->want_key();
  }
  const auto over = [](State &s, std::error_code e) {
    const std::scoped_lock lock(s.mutex);
    s.busy = false;
    if (e) s.error = e;
    s.idle.notify_all();
  };
  bool taken = false;
  std::error_code why = std::make_error_code(std::errc::operation_canceled);
  try {
    taken = threads_.submit([state = state_, to = &to_, frame, over]() mutable {
    std::error_code e;
    try {
      const auto packet = std::make_shared<Packet>();
      packet->number = frame.number;
      packet->taken = frame.taken;
      const auto r = state->encoder->encode(frame, *packet);
      frame.reset(); // the memory may be needed
      if (r) to->publish(packet);
      else e = r.error();
    } catch (...) {
      e = qbuem::detail::error_of(std::current_exception());
    }
    over(*state, e);
  });
  } catch (const std::bad_alloc &) { // this picture is left out, and the next one is not
    why = std::make_error_code(std::errc::not_enough_memory);
  }
  if (!taken) over(*state_, why);
  return frame;
}

Controls &Streamer::controls() noexcept { return state_->encoder->controls(); }
std::string_view Streamer::media_type() const noexcept { return state_->encoder->media_type(); }
uint64_t Streamer::skipped() const noexcept { return state_->skipped.load(std::memory_order_relaxed); }
std::error_code Streamer::error() const noexcept {
  const std::scoped_lock lock(state_->mutex);
  return state_->error;
}

} // namespace qbuem::video
