// A source that always gives something.

#include "internal.hpp"

#include <qbuem/channel/async_channel.hpp>
#include <qbuem/core/cancel.hpp>

#include <cmath>
#include <cstring>
#include <exception>
#include <utility>
#include <vector>

namespace qbuem::video {

using detail::failed;

namespace {

/// One picture in memory of its own, which may be compressed.
class Kept final : public Buffer {
public:
  static Frame make(const Format &format, std::vector<uint8_t> bytes) {
    auto *k = new Kept(std::move(bytes));
    auto planes = planes_at(k->bytes_.data(), format);
    if (format.pixels == Pixels::Jpeg) planes[0].row_bytes = static_cast<uint32_t>(k->bytes_.size());
    return {*k, format, planes};
  }

private:
  explicit Kept(std::vector<uint8_t> bytes) noexcept : bytes_(std::move(bytes)) {}
  void release() noexcept override { delete this; }
  std::vector<uint8_t> bytes_;
};

/// The source may have only a few, and a camera cannot be opened again while somebody has one of its pictures.
Frame copy_of(const Frame &f) {
  const Format format = f.format();
  if (format.pixels == Pixels::Jpeg) return Kept::make(format, std::vector<uint8_t>(f.plane().data, f.plane().data + f.plane().row_bytes));
  Frame out = Kept::make(format, std::vector<uint8_t>(format.bytes()));
  for (int i = 0; i < format.planes(); ++i) {
    const ConstPlane from = f.plane(static_cast<std::size_t>(i));
    const Plane to = out.edit(static_cast<std::size_t>(i));
    for (uint32_t y = 0; y < to.rows; ++y) std::memcpy(to.row(y), from.row(y), to.row_bytes);
  }
  out.full_range = f.full_range;
  return out;
}

Result<Frame> black(const Format &format) {
  if (format.pixels == Pixels::Jpeg) {
    const auto plain = black({.width = format.width, .height = format.height, .pixels = Pixels::Nv12});
    std::vector<uint8_t> bytes;
    if (const auto r = encode_jpeg(*plain, 80, bytes); !r) return std::unexpected(r.error());
    Frame f = Kept::make(format, std::move(bytes));
    f.full_range = true;
    return f;
  }
  Frame f = Kept::make(format, std::vector<uint8_t>(format.bytes(), 128)); // no colour
  const Plane p = f.edit();
  for (uint32_t y = 0; y < p.rows; ++y) {
    uint8_t *row = p.row(y);
    switch (format.pixels) {
    case Pixels::Yuyv:
      for (uint32_t x = 0; x < p.row_bytes; x += 2) row[x] = 16;
      break;
    case Pixels::Rgb: std::memset(row, 0, p.row_bytes); break;
    case Pixels::Bgra:
      for (uint32_t x = 0; x < p.row_bytes; ++x) row[x] = x % 4 == 3 ? 255 : 0;
      break;
    default: std::memset(row, 16, p.row_bytes);
    }
  }
  return f;
}

class Standby final : public detail::Base {
  using Item = std::optional<Frame>;
  struct Came {
    Item frame;
    std::exception_ptr thrown;
  };
  /// Of the one that asks the source. It may still do so when this is gone, until the source has stopped.
  struct Asking {
    SourcePtr source;
    AsyncChannel<Came> came{1};
  };

public:
  Standby(SourcePtr source, StandbyOptions o) : source_(source), options_(std::move(o)), asking_(std::make_shared<Asking>()) {
    asking_->source = std::move(source);
    options_.picture.standby = true;
  }
  ~Standby() override { stop(); }

  [[nodiscard]] std::string name() const override { return source_->name(); }
  [[nodiscard]] Format format() const override {
    const Format f = source_->format();
    return f.valid() ? f : format_of_black();
  }
  [[nodiscard]] double fps() const noexcept override { return source_->fps(); }
  Result<void> start() override {
    (void)source_->start(); // next() finds out
    return {};
  }
  Step<Item> next() override { return look(); }
  void stop() noexcept override {
    stopped_.store(true);
    source_->stop();
    asking_->came.close();
  }
  Controls &controls() override { return source_->controls(); }
  [[nodiscard]] std::error_code error() const noexcept override {
    const auto own = Base::error();
    return own ? own : stopped_.load() ? std::error_code() : source_->error();
  }
  [[nodiscard]] SourceStats stats() const noexcept override { return {.frames = Base::stats().frames, .dropped = source_->stats().dropped}; }

private:
  using Clock = Frame::Clock;

  static Task<void> ask(std::shared_ptr<Asking> a) {
    Came c;
    try {
      auto next = a->source->next();
      c.frame = co_await next;
    } catch (...) {
      c.thrown = std::current_exception();
    }
    (void)a->came.try_send(std::move(c)); // there is room: one question, one answer
  }

  Task<Item> look() {
    if (!dark_) tick_ = Clock::now() + options_.after;
    for (;;) {
      if (stopped_.load()) co_return std::nullopt;
      if (!asked_ && !over_) {
        asked_ = true;
        auto one = ask(asking_);
        (void)one.start();
        one.detach();
      }
      auto r = co_await with_timeout(asking_->came.recv(), std::max<Clock::duration>(tick_ - Clock::now(), Clock::duration::zero()));
      if (stopped_.load()) co_return std::nullopt;
      if (!r) co_return show();
      if (!*r) co_return std::nullopt;
      Came &c = **r;
      asked_ = false;
      if (c.thrown) std::rethrow_exception(c.thrown);
      if (c.frame) {
        dark_ = false;
        instead_.reset();
        last_format_ = c.frame->format();
        last_ = options_.show == StandbyOptions::Show::Last && !options_.picture ? *c.frame : Frame();
        c.frame->number += offset_;
        number_ = c.frame->number + 1;
        co_return count(std::move(*c.frame));
      }
      if (!source_->error() && !options_.at_end) co_return std::nullopt;
      over_ = true;
      tick_ = Clock::now();
    }
  }

  /// The time has come for one of ours.
  Item show() {
    if (!dark_) {
      if (options_.picture) instead_ = options_.picture;
      else if (last_) instead_ = copy_of(last_);
      else if (auto b = black(format_of_black())) instead_ = std::move(*b);
      else return fail(b.error());
      last_.reset();
      instead_.standby = true;
      dark_ = true;
    }
    const auto now = Clock::now();
    const double own = source_->fps();
    const double fps = std::clamp(options_.fps > 0 ? options_.fps : own > 0 ? own : 30.0, 0.01, 1000.0);
    tick_ = std::max(tick_ + std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(1 / fps)), now);
    Frame f = instead_;
    f.number = number_++;
    f.taken = now;
    ++offset_;
    return count(std::move(f));
  }

  [[nodiscard]] Format format_of_black() const {
    if (options_.format.valid()) return options_.format;
    if (last_format_.valid()) return last_format_;
    const Format f = source_->format();
    return f.valid() ? f : Format{.width = 640, .height = 480, .pixels = Pixels::Nv12};
  }

  SourcePtr source_;
  StandbyOptions options_;
  std::shared_ptr<Asking> asking_;
  std::atomic<bool> stopped_{false};

  // Of the reader.
  bool asked_ = false; ///< The answer has not come yet.
  bool over_ = false;  ///< There will be none any more.
  bool dark_ = false;
  Clock::time_point tick_{}; ///< When it is time for one of ours.
  Frame last_;
  Frame instead_;
  Format last_format_{};
  uint64_t number_ = 0; ///< Of the next one of ours.
  uint64_t offset_ = 0; ///< How many of ours there were.
};

} // namespace

SourcePtr with_standby(SourcePtr source, StandbyOptions options) { return std::make_shared<Standby>(std::move(source), std::move(options)); }

} // namespace qbuem::video
