// Files and pipes with pictures. What reads them runs in a thread of its own; how fast they come is decided here.

#include "internal.hpp"

#include <qbuem/core/awaiters.hpp>
#include <qbuem/core/cancel.hpp>
#include <qbuem/video/stream.hpp>

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <sys/stat.h>
#include <unistd.h>

namespace qbuem::video {

using detail::failed;
using detail::failed_call;
using namespace std::chrono_literals;

namespace {

/// Pictures of a Reader at the right time.
class Player final : public detail::Base {
  /// What the thread uses that reads. It may still do so when the coroutine is gone.
  struct Shared {
    std::unique_ptr<Reader> reader;
    std::atomic<double> loop{0};
    uint32_t again = 0; ///< So often, without `loop`.
    bool rewound = false; ///< Nothing has been read since then: an empty file is not repeated for ever.
  };

public:
  Player(std::string name, std::unique_ptr<Reader> reader, const Options &o)
      : name_(std::move(name)), format_(reader->format()), shared_(std::make_shared<Shared>()), time_(o.time ? o.time : system_time()),
        real_time_(o.real_time), skip_late_(o.real_time && o.skip_late) {
    const double fps = o.fps > 0 ? o.fps : reader->fps();
    period_ = std::chrono::duration<double>(1 / std::clamp(fps > 0 ? fps : 30.0, 0.01, 10'000.0));
    shared_->reader = std::move(reader);
    shared_->again = o.times > 0 ? o.times - 1 : 0;
    controls_.add({.name = "paused", .kind = Control::Kind::Toggle}, paused_)
        .add({.name = "speed", .min = 0.05, .max = 20, .preset = 1}, speed_)
        .add({.name = "loop", .kind = Control::Kind::Toggle, .preset = o.loop && o.times == 0 ? 1.0 : 0.0}, shared_->loop);
  }
  ~Player() override { stop(); }

  [[nodiscard]] std::string name() const override { return name_; }
  [[nodiscard]] Format format() const override { return format_; }
  Result<void> start() override { return {}; }
  Step<std::optional<Frame>> next() override { return read(); }
  void stop() noexcept override {
    stopping_.request_stop();
    shared_->reader->cancel();
  }
  Controls &controls() override { return controls_; }
  [[nodiscard]] double fps() const noexcept override { return 1 / period_.count(); }

private:
  using Item = std::optional<Frame>;

  static Result<Frame> read_one(Shared &s) {
    for (;;) {
      auto f = s.reader->read();
      if (!f) return f;
      if (*f) {
        s.rewound = false;
        return f;
      }
      const bool loop = s.loop.load(std::memory_order_relaxed) != 0;
      if ((!loop && s.again == 0) || s.rewound) return f;
      if (const auto r = s.reader->rewind(); !r) return f; // a pipe: it is the end
      if (!loop) --s.again;
      s.rewound = true;
    }
  }

  Task<Item> read() {
    const std::stop_token stopping = stopping_.get_token();
    while (paused_.load(std::memory_order_relaxed) != 0 && !stopping.stop_requested()) {
      goes_on_ = false;
      (void)co_await with_stop(time_->sleep_until(time_->now() + 10ms), stopping);
    }
    if (stopping.stop_requested()) co_return std::nullopt;
    const auto each = std::chrono::duration_cast<std::chrono::nanoseconds>(period_ / speed_.load(std::memory_order_relaxed));
    // Only those that are late now: if to read them takes longer than they last, there would be no end.
    if (const auto late = time_->now() - due_; skip_late_ && goes_on_ && late >= each && late <= 1s) {
      const auto n = static_cast<uint64_t>(late / each);
      const auto skipped = co_await thread_.run([s = shared_, n]() -> Result<bool> {
        for (uint64_t i = 0; i < n; ++i) { // one after the other: there may be no memory for two
          const auto f = read_one(*s);
          if (!f) return std::unexpected(f.error());
          if (!*f) return false;
        }
        return true;
      });
      if (stopping.stop_requested()) co_return std::nullopt;
      if (!skipped) co_return fail(skipped.error());
      if (!*skipped) co_return std::nullopt;
      drop(n);
      number_ += n;
      due_ += each * n;
    }
    auto f = co_await thread_.run([s = shared_] { return read_one(*s); });
    if (stopping.stop_requested()) co_return std::nullopt;
    if (!f) co_return fail(f.error());
    if (!*f) co_return std::nullopt;
    if (real_time_) {
      const auto now = time_->now();
      if (!goes_on_ || now > due_ + 1s) due_ = now; // do not run after what was missed
      goes_on_ = true;
      if (now < due_) (void)co_await with_stop(time_->sleep_until(due_), stopping);
      if (stopping.stop_requested()) co_return std::nullopt;
      f->taken = due_;
      due_ += std::chrono::duration_cast<std::chrono::nanoseconds>(period_ / speed_.load(std::memory_order_relaxed));
    } else {
      f->taken = time_->now();
    }
    f->number = number_++;
    co_return count(std::move(*f));
  }

  std::string name_;
  Format format_;
  std::shared_ptr<Shared> shared_;
  std::shared_ptr<TimeSource> time_;
  bool real_time_;
  bool skip_late_;
  std::chrono::duration<double> period_{};
  TimeSource::TimePoint due_{};
  bool goes_on_ = false; ///< Not the first one, nor after a pause: `due_` counts.
  uint64_t number_ = 0;
  std::atomic<double> paused_{0};
  std::atomic<double> speed_{1};
  ControlSet controls_;
  std::stop_source stopping_;
  OffloadPool thread_{1}; // first to go
};

/// Reads from an fd, also from a pipe where nothing comes, until it is cancelled.
class Input {
public:
  explicit Input(int fd) : fd_(fd) {
    if (::pipe(wake_.data()) != 0) wake_ = {-1, -1};
    for (const int w : wake_) (void)::fcntl(w, F_SETFD, FD_CLOEXEC);
  }
  Input(const Input &) = delete;
  Input &operator=(const Input &) = delete;
  ~Input() {
    ::close(fd_);
    for (const int w : wake_)
      if (w >= 0) ::close(w);
  }

  void cancel() noexcept {
    cancelled_.store(true);
    const char c = 0;
    [[maybe_unused]] const ssize_t n = ::write(wake_[1], &c, 1);
  }
  /// Less than asked for only at the end.
  Result<std::size_t> read(uint8_t *out, std::size_t n) {
    std::size_t done = 0;
    while (done < n) {
      if (at_ == end_) {
        if (n - done >= buffer_.size()) { // straight to where it belongs
          const auto r = some(out + done, n - done);
          if (!r) return std::unexpected(r.error());
          if (*r == 0) break;
          done += *r;
          continue;
        }
        const auto r = some(buffer_.data(), buffer_.size());
        if (!r) return std::unexpected(r.error());
        if (*r == 0) break;
        at_ = 0;
        end_ = *r;
      }
      const std::size_t k = std::min(n - done, end_ - at_);
      std::memcpy(out + done, buffer_.data() + at_, k);
      at_ += k;
      done += k;
    }
    return done;
  }
  Result<void> seek(off_t to) noexcept {
    if (::lseek(fd_, to, SEEK_SET) < 0) return failed(std::errc::not_supported);
    at_ = end_ = 0;
    return {};
  }

private:
  Result<std::size_t> some(uint8_t *out, std::size_t n) {
    for (;;) {
      if (cancelled_.load()) return failed(std::errc::operation_canceled);
      std::array<pollfd, 2> p{pollfd{.fd = fd_, .events = POLLIN, .revents = 0}, pollfd{.fd = wake_[0], .events = POLLIN, .revents = 0}};
      if (::poll(p.data(), p.size(), -1) < 0 && errno != EINTR) return failed_call(errno);
      if (p[0].revents == 0) continue;
      const ssize_t r = ::read(fd_, out, std::min<std::size_t>(n, std::size_t{1} << 30U));
      if (r >= 0) return static_cast<std::size_t>(r);
      if (errno != EINTR && errno != EAGAIN) return failed_call(errno);
    }
  }

  int fd_;
  std::array<int, 2> wake_{-1, -1};
  std::atomic<bool> cancelled_{false};
  std::vector<uint8_t> buffer_ = std::vector<uint8_t>(65536);
  std::size_t at_ = 0;
  std::size_t end_ = 0;
};

/// A line without its end. `message_size` if it is longer than what somebody would write.
Result<std::optional<std::string>> read_line(Input &in) {
  std::string line;
  for (;;) {
    uint8_t c = 0;
    const auto n = in.read(&c, 1);
    if (!n) return std::unexpected(n.error());
    if (*n == 0) {
      if (line.empty()) return std::nullopt;
      return failed(std::errc::bad_message);
    }
    if (c == '\n') return line;
    if (line.size() >= 1024) return failed(std::errc::message_size);
    line += static_cast<char>(c);
  }
}

class Y4mReader final : public Reader {
public:
  explicit Y4mReader(int fd) : in_(fd) {}

  Result<void> begin(uint32_t buffers) {
    const auto line = read_line(in_);
    if (!line) return std::unexpected(line.error());
    if (!*line || !(**line).starts_with("YUV4MPEG2")) return failed(std::errc::illegal_byte_sequence);
    std::string_view rest = std::string_view(**line).substr(9);
    format_.pixels = Pixels::I420;
    while (!rest.empty()) {
      if (rest.front() != ' ') return failed(std::errc::bad_message);
      rest.remove_prefix(1);
      const std::string_view p = rest.substr(0, rest.find(' '));
      rest.remove_prefix(p.size());
      if (p.empty()) continue;
      const std::string_view v = p.substr(1);
      switch (p[0]) {
      case 'W': format_.width = number(v); break;
      case 'H': format_.height = number(v); break;
      case 'F':
        if (const std::size_t colon = v.find(':'); colon != std::string_view::npos) {
          const uint32_t n = number(v.substr(0, colon));
          const uint32_t d = number(v.substr(colon + 1));
          fps_ = n != 0 && d != 0 ? static_cast<double>(n) / d : 0;
        }
        break;
      case 'C':
        if (v == "mono") format_.pixels = Pixels::Gray;
        else if (v != "420" && v != "420jpeg" && v != "420mpeg2" && v != "420paldv") return failed(std::errc::not_supported);
        break;
      case 'X':
        if (v == "COLORRANGE=FULL") full_range_ = true;
        break;
      default: break;
      }
    }
    if (!format_.valid()) return failed(std::errc::bad_message);
    header_ = static_cast<off_t>((**line).size() + 1);
    auto pool = FramePool::make(format_, std::clamp<std::size_t>(buffers, 2, FramePool::kMost));
    if (!pool) return std::unexpected(pool.error());
    pool_.emplace(std::move(*pool));
    return {};
  }

  [[nodiscard]] Format format() const override { return format_; }
  [[nodiscard]] double fps() const override { return fps_; }
  Result<Frame> read() override {
    const auto line = read_line(in_);
    if (!line) return std::unexpected(line.error());
    if (!*line) return Frame{};
    if (**line != "FRAME" && !(**line).starts_with("FRAME ")) return failed(std::errc::bad_message);
    Frame f = pool_->get();
    if (!f) return failed(std::errc::operation_canceled);
    const auto n = in_.read(f.edit().data, format_.bytes()); // no gaps: all planes at once
    if (!n) return std::unexpected(n.error());
    if (*n < format_.bytes()) return failed(std::errc::bad_message);
    f.full_range = full_range_;
    return f;
  }
  Result<void> rewind() override { return in_.seek(header_); }
  void cancel() noexcept override {
    if (pool_) pool_->close();
    in_.cancel();
  }

private:
  static uint32_t number(std::string_view v) noexcept {
    uint32_t n = 0;
    const auto r = std::from_chars(v.data(), v.data() + v.size(), n);
    return r.ec == std::errc() && r.ptr == v.data() + v.size() ? n : 0;
  }

  Input in_;
  Format format_{};
  double fps_ = 0;
  bool full_range_ = false;
  off_t header_ = 0;
  std::optional<FramePool> pool_;
};

class MjpegReader final : public Reader {
public:
  MjpegReader(int fd, double fps) : in_(fd), fps_(fps) {}

  Result<void> begin(uint32_t buffers) {
    const auto size = picture();
    if (!size) return std::unexpected(size.error());
    if (jpeg_.empty()) return failed(std::errc::illegal_byte_sequence);
    const auto f = jpeg_format(jpeg_);
    if (!f) return std::unexpected(f.error());
    format_ = *f;
    auto pool = FramePool::make(format_, std::clamp<std::size_t>(buffers, 2, FramePool::kMost));
    if (!pool) return std::unexpected(pool.error());
    pool_.emplace(std::move(*pool));
    have_ = true;
    return {};
  }
  [[nodiscard]] Format format() const override { return format_; }
  [[nodiscard]] double fps() const override { return fps_; }
  Result<Frame> read() override {
    if (!std::exchange(have_, false)) {
      if (const auto r = picture(); !r) return std::unexpected(r.error());
      if (jpeg_.empty()) return Frame{};
    }
    Frame f = pool_->get();
    if (!f) return failed(std::errc::operation_canceled);
    if (const auto r = decode_jpeg(jpeg_, f); !r) return std::unexpected(r.error());
    return f;
  }
  Result<void> rewind() override {
    have_ = false;
    return in_.seek(0);
  }
  void cancel() noexcept override {
    if (pool_) pool_->close();
    in_.cancel();
  }

private:
  /// The next one from its first to its last byte, or nothing at the end. What is between two of them is skipped.
  Result<void> picture() {
    constexpr std::size_t kLargest = std::size_t{64} << 20U;
    jpeg_.clear();
    uint8_t before = 0;
    uint8_t c = 0;
    // Markers with a length are read as a whole: there may be a small picture in one of them.
    const auto byte = [&]() -> Result<bool> {
      before = c;
      const auto n = in_.read(&c, 1);
      if (!n) return std::unexpected(n.error());
      return *n == 1;
    };
    for (;;) {
      const auto r = byte();
      if (!r) return std::unexpected(r.error());
      if (!*r) return {};
      if (before == 0xFF && c == 0xD8) break;
    }
    jpeg_ = {0xFF, 0xD8};
    c = 0;
    for (;;) {
      const auto r = byte();
      if (!r) return std::unexpected(r.error());
      if (!*r) return failed(std::errc::bad_message);
      if (jpeg_.size() >= kLargest) return failed(std::errc::message_size);
      jpeg_.push_back(c);
      if (before != 0xFF) continue;
      if (c == 0xD9) return {};
      if (c == 0 || c == 0xFF || c == 1 || (c >= 0xD0 && c <= 0xD8)) continue;
      std::array<uint8_t, 2> size{};
      const auto n = in_.read(size.data(), 2);
      if (!n) return std::unexpected(n.error());
      const std::size_t length = std::size_t{size[0]} << 8U | size[1];
      if (*n < 2 || length < 2) return failed(std::errc::bad_message);
      const std::size_t at = jpeg_.size();
      jpeg_.resize(at + length);
      jpeg_[at] = size[0];
      jpeg_[at + 1] = size[1];
      const auto m = in_.read(jpeg_.data() + at + 2, length - 2);
      if (!m) return std::unexpected(m.error());
      if (*m < length - 2) return failed(std::errc::bad_message);
      c = 0;
    }
  }

  Input in_;
  double fps_;
  Format format_{};
  std::vector<uint8_t> jpeg_;
  bool have_ = false; ///< jpeg_ has not been given yet.
  std::optional<FramePool> pool_;
};

} // namespace

Result<std::unique_ptr<Reader>> read_y4m(int fd, uint32_t buffers) {
  auto r = std::make_unique<Y4mReader>(fd);
  if (const auto ok = r->begin(buffers); !ok) return std::unexpected(ok.error());
  return r;
}

Result<std::unique_ptr<Reader>> read_mjpeg(int fd, double fps, uint32_t buffers) {
  auto r = std::make_unique<MjpegReader>(fd, fps);
  if (const auto ok = r->begin(buffers); !ok) return std::unexpected(ok.error());
  return r;
}

Result<SourcePtr> play(std::string name, std::unique_ptr<Reader> reader, const Options &options) {
  if (!reader) return failed(std::errc::invalid_argument);
  return std::make_shared<Player>(std::move(name), std::move(reader), options);
}

} // namespace qbuem::video
