#pragma once

/**
 * @file qbuem/core/logger.hpp
 * @brief Logger: messages from any thread, put into words and written by a thread of its own.
 * @defgroup qbuem_logger Logger
 * @ingroup qbuem_core
 *
 * @code
 * Logger log({.out = file});
 * log.info("order {} at {:.2f} for {}", id, price, customer); // checked by the compiler, like std::format
 * log.error("no answer from {} after {}", host, 250ms);
 * @endcode
 *
 * The thread that logs only copies the arguments into memory of its own. It never waits, takes no
 * lock and allocates nothing, except for its first message, or after `prepare_thread()` not even then.
 *
 * | Argument | |
 * |----------|-|
 * | numbers, `bool`, `char`, enums, `void *`, `std::chrono` durations and times | copied |
 * | `std::string`, `std::string_view`, `const char *` | the text is copied |
 * | everything else that `std::format` takes | the message is formatted at once, by the thread that logs |
 *
 * For a type of your own that can be copied byte by byte and refers to nothing else:
 * `template <> inline constexpr bool qbuem::kLogByValue<Price> = true;`.
 *
 * The lines of a thread have the order of their times. So do those of several threads, with an exception:
 * if the system takes the CPU from a thread while it hands over a message, that line comes late, after
 * lines with later times. Its own time is right. Seen with more busy threads than CPUs, and rarely. A
 * message stays one line, whatever is in it.
 *
 * What has not been written when the process is killed or crashes is lost, usually the last
 * millisecond. `fatal()` and `flush()` return when everything until then is written.
 * @{
 */

#include <qbuem/core/cpu_hints.hpp>
#include <qbuem/core/log_level.hpp>
#include <qbuem/core/text.hpp>
#include <qbuem/core/thread.hpp>
#include <qbuem/core/ticks.hpp>
#include <qbuem/core/task.hpp>

#include <algorithm>
#include <atomic>
#include <bit>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <concepts>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <format>
#include <functional>
#include <iterator>
#include <memory>
#include <mutex>
#include <stop_token>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>


namespace qbuem {

/** @brief May a `T` be copied now and formatted later? See the top of this file. */
template <typename T>
inline constexpr bool kLogByValue = std::is_arithmetic_v<T> || std::is_enum_v<T> || std::same_as<T, void *> ||
                                    std::same_as<T, const void *> || std::same_as<T, std::nullptr_t>;
/// Durations are kept as they are and formatted by the thread that writes.
template <typename Rep, typename Period>
inline constexpr bool kLogByValue<std::chrono::duration<Rep, Period>> = std::is_arithmetic_v<Rep>;
/// Points in time as well.
template <typename Clock, typename D>
inline constexpr bool kLogByValue<std::chrono::time_point<Clock, D>> = kLogByValue<D>;

namespace detail {

/// Times of the system clock for ticks of the last few seconds.
class TickTimes {
  using Ns = std::chrono::nanoseconds;

public:
  TickTimes() : ticks0_(Ticks::now()), steady0_(std::chrono::steady_clock::now()) {}

  /// To be called every now and then.
  void look() {
    // The clocks are not read at the same moment. The shortest of a few tries is the best one.
    uint64_t best = ~uint64_t{0};
    for (int i = 0; i < 4; ++i) {
      const uint64_t a = Ticks::now();
      const auto t = std::chrono::system_clock::now();
      const uint64_t b = Ticks::now();
      if (b - a >= best) continue;
      best = b - a;
      ticks_ = a + (b - a) / 2;
      time_ = t;
    }
    const auto passed = std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - steady0_).count();
    if (const uint64_t n = Ticks::now() - ticks0_; n != 0) ns_per_tick_ = passed / static_cast<double>(n);
  }
  std::chrono::system_clock::time_point at(uint64_t ticks) {
    const double ns = static_cast<double>(static_cast<int64_t>(ticks - ticks_)) * ns_per_tick_;
    const auto t = time_ + std::chrono::duration_cast<std::chrono::system_clock::duration>(Ns(static_cast<int64_t>(ns)));
    // Not backwards because of a small error. If somebody has set the clock, then yes.
    if (t < last_ && last_ - t < std::chrono::milliseconds(1)) return last_;
    return last_ = t;
  }

private:
  uint64_t ticks0_;
  std::chrono::steady_clock::time_point steady0_;
  uint64_t ticks_ = 0;
  std::chrono::system_clock::time_point time_;
  std::chrono::system_clock::time_point last_;
  double ns_per_tick_ = 1;
};

/// What becomes of an argument on its way: a copy, a text, or `void` if neither is possible.
template <typename T>
struct LogArg {
  using D = std::remove_cvref_t<T>;
  static constexpr bool kText = std::convertible_to<const D &, std::string_view> && !std::same_as<D, std::nullptr_t> &&
                                (std::same_as<D, std::string> || std::same_as<D, std::string_view> || std::is_pointer_v<D> || std::is_array_v<D>);
  static constexpr bool kCopy = !kText && kLogByValue<D>;
  static_assert(!kCopy || std::is_trivially_copyable_v<D>, "kLogByValue is for types that can be copied as bytes");
  using Stored = std::conditional_t<kText, std::string_view, D>;
};

inline std::string_view log_text(const char *s) noexcept { return s == nullptr ? "(null)" : std::string_view(s); }
inline std::string_view log_text(std::string_view s) noexcept { return s; }

template <typename T>
size_t log_size(const T &v, size_t most_text) noexcept {
  if constexpr (LogArg<T>::kText) return sizeof(uint32_t) + std::min(log_text(v).size(), most_text);
  else return sizeof(v);
}
template <typename T>
void log_put(std::byte *&to, const T &v, size_t most_text) noexcept {
  if constexpr (LogArg<T>::kText) {
    const std::string_view s = log_text(v);
    const auto n = static_cast<uint32_t>(std::min(s.size(), most_text));
    std::memcpy(to, &n, sizeof(n));
    if (n != 0) std::memcpy(to + sizeof(n), s.data(), n);
    to += sizeof(n) + n;
  } else {
    std::memcpy(to, &v, sizeof(v));
    to += sizeof(v);
  }
}
template <typename Stored>
Stored log_get(const std::byte *&from) noexcept {
  if constexpr (std::same_as<Stored, std::string_view>) {
    uint32_t n = 0;
    std::memcpy(&n, from, sizeof(n));
    const std::string_view s(reinterpret_cast<const char *>(from + sizeof(n)), n);
    from += sizeof(n) + n;
    return s;
  } else {
    alignas(Stored) std::array<std::byte, sizeof(Stored)> bytes;
    std::memcpy(bytes.data(), from, sizeof(Stored));
    from += sizeof(Stored);
    return std::bit_cast<Stored>(bytes);
  }
}

using LogFormatFn = void (*)(std::string &out, std::string_view format, const std::byte *args);

/// What std::format would write for `v` with this specification, if that is one of the usual ones.
template <typename T>
bool log_quickly(std::string &out, std::string_view spec, const T &v) {
  std::array<char, 400> text; // a double with 17 digits behind the point has at most 327
  char *const end = text.data() + text.size();
  std::to_chars_result r{text.data(), std::errc{}};
  if constexpr (std::floating_point<T> && sizeof(T) <= sizeof(double)) {
    if (spec.empty()) r = std::to_chars(text.data(), end, v);
    else if (spec.size() == 3 && spec[0] == '.' && spec[1] >= '0' && spec[1] <= '9' && spec[2] == 'f')
      r = std::to_chars(text.data(), end, v, std::chars_format::fixed, spec[1] - '0');
    else return false;
  } else if constexpr (std::same_as<T, std::string_view>) {
    if (spec.empty()) out += v;
    return spec.empty();
  } else if constexpr (std::integral<T> && !std::same_as<T, bool> && !std::same_as<T, char> && sizeof(T) <= 8) {
    if (!spec.empty()) return false;
    r = std::to_chars(text.data(), end, v);
  } else {
    return false;
  }
  if (r.ec != std::errc{}) return false;
  out.append(text.data(), r.ptr);
  return true;
}

/// Several times as fast as std::vformat_to(). False, with anything in `out`, if there is more in `format` than it knows.
template <typename... Stored>
bool log_quickly_all(std::string &out, std::string_view format, const std::tuple<Stored...> &values) {
  size_t at = 0;
  const auto text = [&] { // up to the next argument, or the end
    for (;;) {
      const size_t brace = format.find_first_of("{}", at);
      out += format.substr(at, brace - at);
      at = brace;
      if (brace == std::string_view::npos) return true;
      if (brace + 1 == format.size()) return false;
      if (format[brace + 1] != format[brace]) return format[brace] == '{';
      out += format[brace]; // {{ or }}
      at = brace + 2;
    }
  };
  const auto one = [&](const auto &v) {
    if (!text() || at == std::string_view::npos) return at == std::string_view::npos; // arguments that are not used
    const size_t end = format.find('}', at);
    std::string_view spec = format.substr(at + 1, end - at - 1);
    if (!spec.empty() && spec[0] != ':') return false; // the number of an argument
    if (!spec.empty()) spec.remove_prefix(1);
    at = end + 1;
    return log_quickly(out, spec, v);
  };
  return std::apply([&](const auto &...v) { return (one(v) && ...); }, values) &&
         (at == std::string_view::npos || (text() && at == std::string_view::npos));
}

template <typename... Stored>
void log_format(std::string &out, std::string_view format, [[maybe_unused]] const std::byte *args) {
  std::tuple<Stored...> values{log_get<Stored>(args)...}; // in this order, because of the braces
  const size_t before = out.size();
  if (log_quickly_all(out, format, values)) [[likely]] return;
  out.resize(before);
  std::apply([&](auto &...v) { std::vformat_to(std::back_inserter(out), format, std::make_format_args(v...)); }, values);
}
inline void log_as_it_is(std::string &out, std::string_view /*format*/, const std::byte *args) {
  out += log_get<std::string_view>(args);
}

struct LogRecord {
  LogFormatFn format;
  const char *text;
  uint64_t ticks;
  uint32_t size; ///< With this, a multiple of 8. 0: go on at the beginning of the ring.
  uint32_t text_size : 24;
  uint32_t level : 8;
};
static_assert(sizeof(LogRecord) == 32);

/// The records of one thread on their way to the thread that writes.
class LogRing {
public:
  LogRing(size_t capacity, uint64_t thread)
      : number(thread), capacity_(std::bit_ceil(std::max<size_t>(capacity, 4096))),
        bytes_(new(std::align_val_t{kCacheLineSize}) std::byte[capacity_]{}) {} // all of it is mapped now

  const uint64_t number;
  std::atomic<bool> ended{false}; ///< Its thread is gone.
  std::atomic<uint64_t> dropped{0};
  uint64_t reported = 0; ///< Of the thread that writes.

  [[nodiscard]] size_t capacity() const noexcept { return capacity_; }

  // ── The thread that logs ──

  /// Room for `size` bytes, or nullptr. `half` becomes true if somebody should empty it soon.
  LogRecord *room(size_t size, bool &half) noexcept {
    const size_t at = tail_ & (capacity_ - 1);
    const size_t left = capacity_ - at;
    // There is always place for a whole LogRecord before the end, or none is needed.
    const size_t skipped = left < size ? left : 0;
    if (tail_ + skipped + size > seen_head_ + capacity_ / 2) [[unlikely]] {
      seen_head_ = head_.load(std::memory_order_acquire);
      half = tail_ + skipped + size > seen_head_ + capacity_ / 2;
      if (tail_ + skipped + size > seen_head_ + capacity_) return nullptr;
    }
    if (skipped != 0) {
      if (skipped >= sizeof(LogRecord)) record(at)->size = 0;
      tail_ += skipped;
    }
    return record(tail_ & (capacity_ - 1));
  }
  void put(size_t size) noexcept {
    tail_ += size;
    shared_tail_.store(tail_, std::memory_order_release);
  }

  // ── The thread that writes ──

  void look() noexcept { end_ = shared_tail_.load(std::memory_order_acquire); }
  [[nodiscard]] const LogRecord *first() noexcept {
    for (;;) {
      if (at_ == end_) return nullptr;
      const size_t at = at_ & (capacity_ - 1);
      const size_t left = capacity_ - at;
      if (left >= sizeof(LogRecord) && record(at)->size != 0) return record(at);
      at_ += left;
    }
  }
  void next(const LogRecord &r) noexcept { at_ += r.size; }
  void done() noexcept { head_.store(at_, std::memory_order_release); }

private:
  struct Free {
    void operator()(std::byte *p) const noexcept { ::operator delete[](p, std::align_val_t{kCacheLineSize}); }
  };
  [[nodiscard]] LogRecord *record(size_t at) const noexcept { return reinterpret_cast<LogRecord *>(bytes_.get() + at); }

  const size_t capacity_;
  const std::unique_ptr<std::byte[], Free> bytes_;
  alignas(kCacheLineSize) uint64_t tail_ = 0;
  uint64_t seen_head_ = 0;
  alignas(kCacheLineSize) std::atomic<uint64_t> shared_tail_{0};
  alignas(kCacheLineSize) std::atomic<uint64_t> head_{0};
  alignas(kCacheLineSize) uint64_t at_ = 0;
  uint64_t end_ = 0;
};

/// The rings of a thread, one for each logger that it has used.
struct LogRings {
  struct One {
    uint64_t logger;
    std::shared_ptr<LogRing> ring;
  };
  std::vector<One> all;
  ~LogRings() {
    for (const One &o : all) o.ring->ended.store(true, std::memory_order_release);
  }
};

} // namespace detail

/** @brief See the top of this file. All functions may be called from any thread. */
class Logger {
public:
  /// How a logger works.
  struct Options {
    std::FILE *out = stderr;                  ///< Stays open, and has to outlive the logger.
    std::function<void(std::string_view)> write = {}; ///< Instead of `out`: gets whole lines, many at once. If it throws these are lost.
    LogLevel level = LogLevel::Info;          ///< What is below is not logged.
    LogFormat format = LogFormat::Text; ///< For people, or JSON.
    size_t bytes_per_thread = size_t{1} << 18U; ///< For what waits to be written. Rounded up to a power of two.
    bool wait_if_full = false;                ///< Otherwise messages are dropped, and the log says how many.
    std::chrono::microseconds interval{1000}; ///< How long the thread that writes sleeps in between.
  };

  Logger() : Logger(Options{}) {}
  /// Starts the thread that writes.
  explicit Logger(Options o) : options_(std::move(o)), level_(options_.level), id_(next_id()) {
    thread_ = Thread([this](const std::stop_token &st) { run(st); });
  }
  /** @brief Writes everything. No other thread may log any more. */
  ~Logger() {
    thread_.request_stop();
    wake();
    thread_.join();
  }
  Logger(const Logger &) = delete;
  Logger &operator=(const Logger &) = delete;

  /// What std::format takes, checked by the compiler.
  template <typename... A>
  using Format = std::format_string<const std::remove_cvref_t<A> &...>;

  /// Log with LogLevel::Trace.
  template <typename... A>
  void trace(Format<A...> f, const A &...args) { log<A...>(LogLevel::Trace, f, args...); }
  /// Log with LogLevel::Debug.
  template <typename... A>
  void debug(Format<A...> f, const A &...args) { log<A...>(LogLevel::Debug, f, args...); }
  /// Log with LogLevel::Info.
  template <typename... A>
  void info(Format<A...> f, const A &...args) { log<A...>(LogLevel::Info, f, args...); }
  /// Log with LogLevel::Warn.
  template <typename... A>
  void warn(Format<A...> f, const A &...args) { log<A...>(LogLevel::Warn, f, args...); }
  /// Log with LogLevel::Error.
  template <typename... A>
  void error(Format<A...> f, const A &...args) { log<A...>(LogLevel::Error, f, args...); }
  /** @brief Returns when it is written. It does not end the program. */
  template <typename... A>
  void fatal(Format<A...> f, const A &...args) {
    log<A...>(LogLevel::Fatal, f, args...);
    flush();
  }

  /** @brief A text longer than an eighth of `bytes_per_thread` is cut off there. */
  template <typename... A>
  void log(LogLevel level, Format<A...> f, const A &...args) {
    if (!enabled(level)) return;
    detail::LogRing &ring = this->ring();
    const size_t most = ring.capacity() / 8;
    if constexpr (((detail::LogArg<A>::kText || detail::LogArg<A>::kCopy) && ...)) {
      const size_t size = (sizeof(detail::LogRecord) + ... + detail::log_size(args, most));
      put(ring, level, size, &detail::log_format<typename detail::LogArg<A>::Stored...>, f.get(),
          [&]([[maybe_unused]] std::byte *to) { (detail::log_put(to, args, most), ...); });
    } else {
      static thread_local std::string text;
      text.clear();
      std::vformat_to(std::back_inserter(text), f.get(), std::make_format_args(args...));
      put(ring, level, sizeof(detail::LogRecord) + detail::log_size(text, most), &detail::log_as_it_is, {},
          [&](std::byte *to) { detail::log_put(to, text, most); });
    }
  }

  /// Would a message of that level be logged?
  [[nodiscard]] bool enabled(LogLevel l) const noexcept { return l >= level_.load(std::memory_order_relaxed); }
  /// From now on. From any thread.
  void set_level(LogLevel l) noexcept { level_.store(l, std::memory_order_relaxed); }

  /** @brief Get the memory for this thread now, and not with its first message. */
  void prepare_thread() { (void)ring(); }

  /** @brief Wait until everything that was logged before is written. */
  void flush() {
    std::unique_lock lock(mu_);
    // The round that runs may already have looked at our records.
    const uint64_t until = rounds_ + 2;
    hurry_ = true;
    work_.notify_one();
    written_.wait(lock, [&] {
      if (rounds_ >= until) return true;
      hurry_ = true;
      work_.notify_one();
      return false;
    });
  }

  /** @brief Messages for which there was no room, of all threads that still run. */
  [[nodiscard]] uint64_t dropped() const {
    const std::lock_guard lock(mu_);
    uint64_t n = dropped_before_;
    for (const auto &r : rings_) n += r->dropped.load(std::memory_order_relaxed);
    return n;
  }

private:
  using Ring = detail::LogRing;

  static uint64_t next_id() noexcept {
    static std::atomic<uint64_t> n{0};
    return ++n;
  }

  Ring &ring() {
    struct Last {
      uint64_t logger = 0;
      Ring *ring = nullptr;
    };
    static thread_local constinit Last last;
    if (last.logger != id_) [[unlikely]] last = {id_, &find_ring()};
    return *last.ring;
  }
  [[gnu::noinline]] Ring &find_ring() {
    static thread_local detail::LogRings mine;
    for (const auto &o : mine.all)
      if (o.logger == id_) return *o.ring;
    static std::atomic<uint64_t> threads{0};
    static thread_local const uint64_t number = ++threads;
    // Those of loggers that are gone.
    std::erase_if(mine.all, [](const auto &o) { return o.ring.use_count() == 1; });
    auto r = std::make_shared<Ring>(options_.bytes_per_thread, number);
    mine.all.reserve(mine.all.size() + 1); // first: whoever is in one of the lists only would never be written, or never go
    {
      const std::lock_guard lock(mu_);
      rings_.push_back(r);
    }
    mine.all.push_back({id_, r});
    return *r;
  }

  template <typename Write>
  void put(Ring &ring, LogLevel level, size_t size, detail::LogFormatFn format, std::string_view text, Write write) noexcept {
    size = (size + 7) & ~size_t{7};
    bool half = false;
    detail::LogRecord *r = ring.room(size, half);
    if (half) [[unlikely]] r = full(ring, size, r);
    if (r == nullptr) [[unlikely]] return;
    // The time comes after the wait for room, if there was one: otherwise others would have written later ones by now.
    *r = {.format = format, .text = text.data(), .ticks = detail::Ticks::now(), .size = static_cast<uint32_t>(size),
          .text_size = static_cast<uint32_t>(std::min<size_t>(text.size(), 0xffffffU)), .level = static_cast<uint32_t>(level)};
    write(reinterpret_cast<std::byte *>(r + 1));
    ring.put(size);
  }
  [[gnu::noinline]] detail::LogRecord *full(Ring &ring, size_t size, detail::LogRecord *r) noexcept {
    wake();
    if (r != nullptr) return r;
    if (options_.wait_if_full && size <= ring.capacity() / 2) {
      for (bool half = false; r == nullptr; r = ring.room(size, half)) {
        std::this_thread::sleep_for(std::chrono::microseconds(20));
        wake();
      }
      return r;
    }
    ring.dropped.fetch_add(1, std::memory_order_relaxed);
    return nullptr;
  }

  void wake() noexcept {
    // Without the lock: this must not wait. If it comes just before the other one sleeps, that does so for one interval.
    if (!hurry_.exchange(true)) work_.notify_one();
  }

  void run(const std::stop_token &st) {
    Thread::set_current_name("qbuem-log");
    int attempts = 0; // to write the last ones
    for (;;) {
      const bool last = st.stop_requested();
      const bool well = write_all_or_not(last);
      std::unique_lock lock(mu_);
      if (well) ++rounds_; // otherwise flush() goes on waiting: what is left is written with the next round
      written_.notify_all();
      if (last && (well || ++attempts == 100)) return;
      if (last) {
        lock.unlock();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        continue;
      }
      if (!st.stop_requested()) (void)work_.wait_for(lock, detail::at_most_an_hour(options_.interval), [&] { return hurry_.load() || st.stop_requested(); });
      hurry_ = false;
    }
  }
  /// False if there is no memory for it now. What was not written is still there.
  bool write_all_or_not(bool last) noexcept {
    try {
      write_all(last);
      return true;
    } catch (...) {
      now_.clear();
      if (!lines_.empty()) out();
      return false;
    }
  }
  void write_all(bool last) {
    {
      const std::lock_guard lock(mu_);
      // One whose thread has ended gets nothing new, so if it is empty now it can go.
      std::erase_if(rings_, [&](const std::shared_ptr<Ring> &r) {
        if (!r->ended.load(std::memory_order_acquire)) return false;
        r->look();
        if (r->first() != nullptr || r->reported != r->dropped.load(std::memory_order_relaxed)) return false;
        dropped_before_ += r->reported;
        return true;
      });
      now_ = rings_;
    }
    times_.look();
    // What comes later is for the next round. Otherwise a busy thread would keep us from the others.
    const uint64_t until = last ? ~uint64_t{0} : detail::Ticks::now();
    for (const auto &r : now_) r->look();
    for (;;) {
      Ring *from = nullptr;
      const detail::LogRecord *next = nullptr;
      for (const auto &r : now_) {
        const detail::LogRecord *f = r->first();
        if (f != nullptr && f->ticks <= until && (next == nullptr || f->ticks < next->ticks)) {
          next = f;
          from = r.get();
        }
      }
      if (next == nullptr) break;
      line(*next, from->number);
      from->next(*next);
      if (++since_ % 64 == 0) from->done();
      if (lines_.size() >= size_t{64} * 1024) out();
    }
    for (const auto &r : now_) {
      r->done();
      const uint64_t all = r->dropped.load(std::memory_order_relaxed);
      if (all == r->reported) continue;
      message_ = std::to_string(all - r->reported) + " messages dropped";
      line(times_.at(detail::Ticks::now()), LogLevel::Warn, r->number);
      r->reported = all;
    }
    now_.clear();
    if (!lines_.empty()) out();
  }
  void line(const detail::LogRecord &r, uint64_t thread) {
    message_.clear();
    try {
      r.format(message_, {r.text, r.text_size}, reinterpret_cast<const std::byte *>(&r + 1));
    } catch (const std::exception &e) { // a width that is an argument, and negative; or a formatter that throws
      message_ = std::string("cannot format \"") + std::string(r.text, r.text_size) + "\": " + e.what();
    } catch (...) {
      message_ = std::string("cannot format \"") + std::string(r.text, r.text_size) + "\"";
    }
    line(times_.at(r.ticks), static_cast<LogLevel>(r.level), thread);
  }
  void line(std::chrono::system_clock::time_point t, LogLevel level, uint64_t thread) {
    const size_t before = lines_.size();
    try {
      append(t, level, thread);
    } catch (...) { // no half lines
      lines_.resize(before);
      throw;
    }
  }
  void append(std::chrono::system_clock::time_point t, LogLevel level, uint64_t thread) {
    std::string_view name = level_str(level);
    if (options_.format == LogFormat::Json) {
      if (name.back() == ' ') name.remove_suffix(1);
      lines_ += "{\"ts\":\"";
      times_text_.append(lines_, t, 6);
      lines_ += "\",\"level\":\"";
      lines_ += name;
      lines_ += "\",\"thread\":";
      lines_ += std::to_string(thread);
      lines_ += ",\"msg\":\"";
      detail::append_json(lines_, message_);
      lines_ += "\"}\n";
    } else {
      times_text_.append(lines_, t, 6);
      lines_ += ' ';
      lines_ += name;
      lines_ += " [";
      lines_ += std::to_string(thread);
      lines_ += "] ";
      detail::append_line(lines_, message_);
      lines_ += '\n';
    }
  }
  void out() {
    if (options_.write) {
      (void)detail::guarded([&] { options_.write(lines_); }); // the next lines may be luckier
    } else {
      std::fwrite(lines_.data(), 1, lines_.size(), options_.out);
      std::fflush(options_.out);
    }
    lines_.clear();
  }

  const Options options_;
  std::atomic<LogLevel> level_;
  const uint64_t id_;

  mutable std::mutex mu_;
  std::condition_variable work_;
  std::condition_variable written_;
  std::vector<std::shared_ptr<Ring>> rings_;
  uint64_t rounds_ = 0;
  uint64_t dropped_before_ = 0;
  alignas(kCacheLineSize) std::atomic<bool> hurry_{false};

  // Of the thread that writes:
  alignas(kCacheLineSize) std::vector<std::shared_ptr<Ring>> now_;
  detail::TickTimes times_;
  detail::Timestamps times_text_;
  std::string message_;
  std::string lines_;
  uint64_t since_ = 0;
  Thread thread_;
};

/**
 * @brief For `Logger::Options::write`: a file that is put aside when it has `max_bytes`.
 *
 * `app.log` becomes `app.log.1`, that one `app.log.2`, and so on; more than `keep` are deleted.
 * @code
 * Logger log({.write = RotatingFile("app.log", 100 << 20, 5)});
 * @endcode
 */
class RotatingFile {
public:
  /// @param path Its directory must be there.
  /// @param max_bytes When it would become longer than that, a new one is begun.
  /// @param keep How many old ones stay.
  RotatingFile(std::string path, size_t max_bytes, int keep) : path_(std::move(path)), max_(max_bytes), keep_(std::max(keep, 0)) { open(); }

  /// Write whole lines. Called by the logger. What the disk has no room for is lost, and said on stderr once; the old files stay.
  void operator()(std::string_view lines) {
    if (size_ != 0 && size_ + lines.size() > max_) rotate();
    if (!file_) open(); // there was no room, or no such directory: perhaps there is one now
    if (!file_) return;
    // Half a line may be there from the time when the disk was full.
    if (is_cut_ && !put("\n")) return;
    is_cut_ = false;
    if (put(lines)) is_told_ = false;
  }
  /// Could the file be opened?
  [[nodiscard]] bool is_open() const noexcept { return file_ != nullptr; }

private:
  struct File {
    File() = default;
    File(const File &) = delete;
    File &operator=(const File &) = delete;
    ~File() {
      if (fd >= 0) ::close(fd);
    }
    int fd = -1;
  };

  /// Not with a buffer: only what is in the file counts, or a full disk would look like a full file, and one old file after the
  /// other would be deleted for nothing.
  bool put(std::string_view s) {
    while (!s.empty()) {
      const ssize_t n = ::write(file_->fd, s.data(), s.size());
      if (n < 0 && errno == EINTR) continue;
      if (n <= 0) {
        if (!std::exchange(is_told_, true)) std::fprintf(stderr, "qbuem: lines of %s are lost: %s\n", path_.c_str(), n < 0 ? std::strerror(errno) : "no room");
        return false;
      }
      is_cut_ = s[static_cast<size_t>(n) - 1] != '\n';
      size_ += static_cast<size_t>(n);
      s.remove_prefix(static_cast<size_t>(n));
    }
    return true;
  }
  void open() {
    auto file = std::make_shared<File>(); // first the memory, so that no fd can be left over
    const int fd = file->fd = ::open(path_.c_str(), O_RDWR | O_CREAT | O_APPEND | O_CLOEXEC, 0644); // NOLINT(cppcoreguidelines-pro-type-vararg)
    if (fd < 0) return;
    file_ = std::move(file);
    struct stat about{};
    size_ = ::fstat(fd, &about) == 0 ? static_cast<size_t>(about.st_size) : 0;
    char last = '\n';
    is_cut_ = size_ != 0 && ::pread(fd, &last, 1, static_cast<off_t>(size_ - 1)) == 1 && last != '\n';
  }
  void rotate() {
    file_.reset();
    const auto name = [&](int i) { return i == 0 ? path_ : path_ + "." + std::to_string(i); };
    if (keep_ == 0) (void)std::remove(path_.c_str());
    for (int i = keep_; i > 0; --i) (void)std::rename(name(i - 1).c_str(), name(i).c_str());
    open();
  }

  std::string path_;
  size_t max_;
  int keep_;
  size_t size_ = 0;
  bool is_cut_ = false;  ///< The last line in the file has no end.
  bool is_told_ = false; ///< That lines are lost.
  std::shared_ptr<File> file_; // shared, because a std::function has to be copied
};

} // namespace qbuem

/** @} */
