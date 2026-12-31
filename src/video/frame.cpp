#include <qbuem/video/frame.hpp>

#include <qbuem/core/error.hpp>

#include <bit>
#include <condition_variable>
#include <mutex>
#include <new>
#include <unistd.h>
#include <vector>

namespace qbuem::video {

namespace {
constexpr std::array<std::string_view, 7> kNames{"gray", "i420", "nv12", "yuyv", "rgb", "bgra", "jpeg"};
/// Without memory the pointers are the distances from its beginning.
uint8_t *at(uint8_t *memory, std::size_t distance) noexcept {
  return memory == nullptr ? reinterpret_cast<uint8_t *>(distance) : memory + distance; // NOLINT(performance-no-int-to-ptr)
}
constexpr uint32_t half(uint32_t n) { return (n + 1) / 2; }
std::unexpected<std::error_code> invalid() { return qbuem::detail::failed(std::errc::invalid_argument); }
std::size_t page_size() noexcept {
  static const auto size = static_cast<std::size_t>(::sysconf(_SC_PAGESIZE));
  return size;
}
} // namespace

std::string_view name_of(Pixels p) noexcept { return kNames[static_cast<std::size_t>(p)]; }
Result<Pixels> pixels_of(std::string_view name) noexcept {
  for (std::size_t i = 0; i < kNames.size(); ++i)
    if (kNames[i] == name) return static_cast<Pixels>(i);
  return invalid();
}

bool Format::valid() const noexcept {
  return width != 0 && height != 0 && width <= kLargest && height <= kLargest && (pixels != Pixels::Yuyv || width % 2 == 0);
}

std::size_t Format::bytes() const noexcept {
  const std::size_t all = std::size_t{width} * height;
  switch (pixels) {
  case Pixels::Gray: return all;
  case Pixels::I420:
  case Pixels::Nv12: return all + std::size_t{2} * half(width) * half(height);
  case Pixels::Yuyv: return 2 * all;
  case Pixels::Rgb: return 3 * all;
  case Pixels::Bgra: return 4 * all;
  case Pixels::Jpeg: return 2 * all + 4096;
  }
  return 0;
}

std::array<Plane, Frame::kPlanes> planes_at(uint8_t *memory, const Format &f) noexcept {
  switch (f.pixels) {
  case Pixels::Yuyv: return planes_at(memory, f, std::size_t{2} * f.width);
  case Pixels::Rgb: return planes_at(memory, f, std::size_t{3} * f.width);
  case Pixels::Bgra: return planes_at(memory, f, std::size_t{4} * f.width);
  case Pixels::I420: { // an odd width: the stride of the colours is not half of the other
    const std::size_t luma = std::size_t{f.width} * f.height;
    const uint32_t w = half(f.width);
    const uint32_t h = half(f.height);
    return {Plane{.data = memory, .stride = f.width, .row_bytes = f.width, .rows = f.height},
            Plane{.data = at(memory, luma), .stride = w, .row_bytes = w, .rows = h},
            Plane{.data = at(memory, luma + std::size_t{w} * h), .stride = w, .row_bytes = w, .rows = h}};
  }
  case Pixels::Nv12: {
    const uint32_t w = 2 * half(f.width);
    return {Plane{.data = memory, .stride = f.width, .row_bytes = f.width, .rows = f.height},
            Plane{.data = at(memory, std::size_t{f.width} * f.height), .stride = w, .row_bytes = w, .rows = half(f.height)}, Plane{}};
  }
  default: return planes_at(memory, f, f.width);
  }
}

std::array<Plane, Frame::kPlanes> planes_at(uint8_t *memory, const Format &f, std::size_t stride) noexcept {
  const auto one = [&](uint32_t bytes) {
    return std::array<Plane, Frame::kPlanes>{Plane{.data = memory, .stride = stride, .row_bytes = bytes, .rows = f.height}};
  };
  switch (f.pixels) {
  case Pixels::Gray: return one(f.width);
  case Pixels::Yuyv: return one(2 * f.width);
  case Pixels::Rgb: return one(3 * f.width);
  case Pixels::Bgra: return one(4 * f.width);
  case Pixels::Jpeg: return {Plane{.data = memory, .stride = 0, .row_bytes = static_cast<uint32_t>(f.bytes()), .rows = 1}};
  case Pixels::Nv12: {
    auto p = one(f.width);
    p[1] = {.data = at(memory, stride * f.height), .stride = stride, .row_bytes = 2 * half(f.width), .rows = half(f.height)};
    return p;
  }
  case Pixels::I420: {
    auto p = one(f.width);
    const std::size_t s = stride / 2;
    p[1] = {.data = at(memory, stride * f.height), .stride = s, .row_bytes = half(f.width), .rows = half(f.height)};
    p[2] = {.data = at(memory, stride * f.height + s * half(f.height)), .stride = s, .row_bytes = half(f.width), .rows = half(f.height)};
    return p;
  }
  }
  return {};
}

Result<Frame> Frame::crop(Rect r) const {
  if (buffer_ == nullptr || format_.pixels == Pixels::Jpeg || r.width == 0 || r.height == 0 || r.x >= format_.width || r.y >= format_.height ||
      r.width > format_.width - r.x || r.height > format_.height - r.y)
    return invalid();
  Frame f = *this;
  const auto move = [](Plane &p, uint32_t x, uint32_t y, uint32_t bytes, uint32_t rows) {
    p.data += y * p.stride + x;
    p.row_bytes = bytes;
    p.rows = rows;
  };
  auto &p = f.planes_;
  switch (format_.pixels) {
  case Pixels::Gray: move(p[0], r.x, r.y, r.width, r.height); break;
  case Pixels::Rgb: move(p[0], 3 * r.x, r.y, 3 * r.width, r.height); break;
  case Pixels::Bgra: move(p[0], 4 * r.x, r.y, 4 * r.width, r.height); break;
  case Pixels::Yuyv:
    r.x &= ~1U;
    r.width = 2 * half(r.width); // there is room: the width of the whole is even
    move(p[0], 2 * r.x, r.y, 2 * r.width, r.height);
    break;
  case Pixels::I420:
  case Pixels::Nv12:
    r.x &= ~1U;
    r.y &= ~1U;
    move(p[0], r.x, r.y, r.width, r.height);
    if (format_.pixels == Pixels::Nv12) {
      move(p[1], r.x, r.y / 2, 2 * half(r.width), half(r.height));
    } else {
      move(p[1], r.x / 2, r.y / 2, half(r.width), half(r.height));
      move(p[2], r.x / 2, r.y / 2, half(r.width), half(r.height));
    }
    break;
  case Pixels::Jpeg: break;
  }
  f.format_.width = r.width;
  f.format_.height = r.height;
  return f;
}

// ─── FramePool ────────────────────────────────────────────────────────────────

struct FramePool::State {
  struct Slot final : Buffer {
    State *home = nullptr;
    std::size_t index = 0;
    std::shared_ptr<State> keep; ///< While it is in use.
    void release() noexcept override {
      const auto state = std::move(keep); // last: the pool may have gone
      state->give_back(index);
    }
  };

  void give_back(std::size_t i) noexcept {
    free.fetch_or(uint64_t{1} << i);
    if (waiting.load() == 0) return;
    const std::scoped_lock lock(mutex);
    changed.notify_one();
  }
  int take() noexcept {
    uint64_t f = free.load();
    while (f != 0)
      if (free.compare_exchange_weak(f, f & (f - 1))) return std::countr_zero(f);
    return -1;
  }

  Format format{};
  std::byte *memory = nullptr;
  std::size_t each = 0;
  std::shared_ptr<const void> owner;
  std::vector<Slot> slots;
  std::atomic<uint64_t> free{0};
  std::atomic<uint32_t> waiting{0};
  std::atomic<bool> closed{false};
  std::mutex mutex;
  std::condition_variable changed;
};

std::size_t FramePool::bytes_each(const Format &format) noexcept {
  const std::size_t page = page_size();
  return (format.bytes() + page - 1) / page * page;
}

Result<FramePool> FramePool::make(Format format, std::size_t count) {
  if (!format.valid() || count == 0 || count > kMost) return invalid();
  const std::size_t bytes = bytes_each(format) * count;
  const auto align = std::align_val_t(page_size());
  auto *memory = static_cast<std::byte *>(::operator new(bytes, align, std::nothrow));
  if (memory == nullptr) return std::unexpected(std::make_error_code(std::errc::not_enough_memory));
  return over(format, {memory, bytes}, count, std::shared_ptr<const void>(memory, [align](const void *p) { ::operator delete(const_cast<void *>(p), align); }));
}

Result<FramePool> FramePool::over(Format format, std::span<std::byte> memory, std::size_t count, std::shared_ptr<const void> keep) {
  if (!format.valid() || count == 0 || count > kMost || memory.size() / count < bytes_each(format)) return invalid();
  auto state = std::make_shared<State>();
  state->format = format;
  state->memory = memory.data();
  state->each = bytes_each(format);
  state->owner = std::move(keep);
  state->slots = std::vector<State::Slot>(count);
  for (std::size_t i = 0; i < count; ++i) {
    state->slots[i].home = state.get();
    state->slots[i].index = i;
  }
  state->free = ~uint64_t{0} >> (kMost - count);
  return FramePool(std::move(state));
}

Frame FramePool::try_get() const noexcept {
  const int i = state_->closed.load(std::memory_order_relaxed) ? -1 : state_->take();
  if (i < 0) return {};
  auto &slot = state_->slots[static_cast<std::size_t>(i)];
  slot.keep = state_;
  return {slot, state_->format, planes_at(reinterpret_cast<uint8_t *>(state_->memory + slot.index * state_->each), state_->format)};
}

Frame FramePool::get() const {
  if (Frame f = try_get()) return f;
  Frame f;
  std::unique_lock lock(state_->mutex);
  state_->waiting.fetch_add(1);
  state_->changed.wait(lock, [&] {
    f = try_get();
    return f || state_->closed.load();
  });
  state_->waiting.fetch_sub(1);
  return f;
}

void FramePool::close() const noexcept {
  state_->closed.store(true);
  const std::scoped_lock lock(state_->mutex);
  state_->changed.notify_all();
}

const Format &FramePool::format() const noexcept { return state_->format; }
std::size_t FramePool::count() const noexcept { return state_->slots.size(); }
std::size_t FramePool::free() const noexcept { return static_cast<std::size_t>(std::popcount(state_->free.load(std::memory_order_relaxed))); }

int FramePool::index_of(const Frame &frame) const noexcept {
  if (!frame) return -1;
  const auto at = reinterpret_cast<uintptr_t>(frame.plane().data);
  const auto begin = reinterpret_cast<uintptr_t>(state_->memory);
  if (at < begin || at >= begin + state_->each * state_->slots.size()) return -1;
  return static_cast<int>((at - begin) / state_->each);
}

} // namespace qbuem::video
