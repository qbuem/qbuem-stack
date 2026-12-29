#pragma once

/**
 * @file qbuem/tracing/trace_logger.hpp
 * @brief Log messages that say to which trace they belong.
 * @defgroup qbuem_trace_logger Trace Logger
 * @ingroup qbuem_tracing
 *
 * @code
 * TraceLogger logger("orders");
 * logger.start();
 * logger.info(span.context(), "received");
 * logger.warnf(span.context(), "took {} µs", us);
 * @endcode
 *
 * gives, with the W3C traceparent by which the trace can be found,
 *
 *     [2026-01-31T23:59:59.123456Z] [INFO ] [00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01] [orders] received
 * @{
 */

#include <qbuem/core/log_level.hpp>
#include <qbuem/core/background_queue.hpp>
#include <qbuem/core/text.hpp>
#include <qbuem/tracing/trace_context.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <format>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

namespace qbuem::tracing {

using qbuem::level_str;
/// The levels are those of the other loggers.
using qbuem::LogLevel;

/// A message as it waits for the thread that writes.
struct TraceLogRecord {
  /// Bytes of the longest message.
  static constexpr size_t kMsgLen = 256;

  uint64_t timestamp_ns = 0; ///< Since 1970
  TraceContext context; ///< The trace and span that it belongs to.
  LogLevel level = LogLevel::Info; ///< How important it is.
  /// Bytes in `msg`.
  uint16_t size = 0;
  std::array<char, 16> service{}; ///< Ends with a 0
  std::array<char, kMsgLen> msg{}; ///< The text. The first `size` bytes are valid.

  /// The text.
  [[nodiscard]] std::string_view message() const noexcept { return {msg.data(), size}; }
  /** @brief What is longer than kMsgLen is cut off. */
  void set_message(std::string_view m) noexcept {
    size = static_cast<uint16_t>(std::min(m.size(), kMsgLen));
    std::memcpy(msg.data(), m.data(), size);
  }
};
static_assert(std::is_trivially_copyable_v<TraceLogRecord>);

/** @brief Where the messages go. Called by the logger's thread only, so it may take its time. */
class ILogSink {
public:
  virtual ~ILogSink() = default;
  /// One message.
  virtual void write(const TraceLogRecord &rec) noexcept = 0;
  /** @brief There are no more for now. */
  virtual void flush() noexcept {}
};

/** @brief Lines as above, to stderr or another open file. */
class StderrLogSink final : public ILogSink {
public:
  /// @param out Not closed by this.
  explicit StderrLogSink(std::FILE *out = stderr) noexcept : out_(out) {}
  /// Adds a line, which flush() writes.
  void write(const TraceLogRecord &r) noexcept override {
    const size_t before = buffer_.size();
    try {
      append(r);
    } catch (...) { // no memory: flush() says so
      buffer_.resize(before);
      ++lost_;
    }
    if (buffer_.size() >= size_t{64} * 1024) flush();
  }
  void flush() noexcept override {
    std::fwrite(buffer_.data(), 1, buffer_.size(), out_);
    if (lost_ != 0) std::fprintf(out_, "(%llu records lost: no memory)\n", static_cast<unsigned long long>(std::exchange(lost_, 0)));
    std::fflush(out_);
    buffer_.clear();
  }

private:
  void append(const TraceLogRecord &r) {
    buffer_ += '[';
    times_.append(buffer_, std::chrono::system_clock::time_point(std::chrono::duration_cast<std::chrono::system_clock::duration>(
                               std::chrono::nanoseconds(r.timestamp_ns))), 6);
    buffer_ += "] [";
    buffer_ += level_str(r.level);
    buffer_ += "] [";
    buffer_ += r.context.to_traceparent();
    buffer_ += "] [";
    detail::append_line(buffer_, r.service.data());
    buffer_ += "] ";
    detail::append_line(buffer_, r.message());
    buffer_ += '\n';
  }

  uint64_t lost_ = 0;
  std::FILE *out_;
  detail::Timestamps times_;
  std::string buffer_;
};

/**
 * @brief Takes messages from any thread without making it wait. If there is no room they are
 *        dropped and counted.
 */
class TraceLogger {
public:
  /**
   * @param service At most 15 characters.
   * @param sink Has to outlive the logger. Without one: stderr.
   * @param min_level Messages below that are ignored.
   * @param capacity Messages that may wait, some 320 bytes each. Rounded up to a power of two.
   */
  explicit TraceLogger(std::string_view service, ILogSink *sink = nullptr, LogLevel min_level = LogLevel::Info,
                       size_t capacity = 4096)
      : queue_(capacity), min_level_(min_level), sink_(sink != nullptr ? sink : &stderr_) {
    std::memcpy(service_.data(), service.data(), std::min(service.size(), service_.size() - 1));
  }
  ~TraceLogger() { stop(); }
  TraceLogger(const TraceLogger &) = delete;
  TraceLogger &operator=(const TraceLogger &) = delete;

  /** @brief Start the thread. Messages before that wait in the ring. */
  void start() {
    queue_.start([this](const TraceLogRecord &r) { sink_->write(r); }, [this] { sink_->flush(); });
  }
  /** @brief Write everything and end the thread. No other thread may log any more. */
  void stop() {
    queue_.stop([this] {
      auto each = [this](const TraceLogRecord &r) { sink_->write(r); };
      auto after = [this] { sink_->flush(); };
      queue_.drain(each, after);
    });
  }

  /// A message, if @p level is high enough. Never waits: if the queue is full it is dropped and counted.
  void log(LogLevel level, const TraceContext &ctx, std::string_view msg) noexcept {
    if (level < min_level_) return;
    push(level, ctx, [msg](TraceLogRecord &r) { r.set_message(msg); });
  }
  /// log() with LogLevel::Debug.
  void debug(const TraceContext &ctx, std::string_view msg) noexcept { log(LogLevel::Debug, ctx, msg); }
  /// log() with LogLevel::Info.
  void info(const TraceContext &ctx, std::string_view msg) noexcept { log(LogLevel::Info, ctx, msg); }
  /// log() with LogLevel::Warn.
  void warn(const TraceContext &ctx, std::string_view msg) noexcept { log(LogLevel::Warn, ctx, msg); }
  /// log() with LogLevel::Error.
  void error(const TraceContext &ctx, std::string_view msg) noexcept { log(LogLevel::Error, ctx, msg); }

  /** @brief With `std::format`, by the calling thread, but without allocating anything. */
  template <typename... Args>
  void logf(LogLevel level, const TraceContext &ctx, std::format_string<Args...> fmt, Args &&...args) noexcept {
    if (level < min_level_) return;
    push(level, ctx, [&](TraceLogRecord &r) {
      try {
        const auto n = std::format_to_n(r.msg.data(), r.msg.size(), fmt, std::forward<Args>(args)...).size;
        r.size = static_cast<uint16_t>(std::min<size_t>(static_cast<size_t>(n), r.msg.size()));
      } catch (...) {
        r.set_message("(a message that cannot be formatted)");
      }
    });
  }
  /// logf() with LogLevel::Debug.
  template <typename... Args>
  void debugf(const TraceContext &ctx, std::format_string<Args...> fmt, Args &&...args) noexcept {
    logf(LogLevel::Debug, ctx, fmt, std::forward<Args>(args)...);
  }
  /// logf() with LogLevel::Info.
  template <typename... Args>
  void infof(const TraceContext &ctx, std::format_string<Args...> fmt, Args &&...args) noexcept {
    logf(LogLevel::Info, ctx, fmt, std::forward<Args>(args)...);
  }
  /// logf() with LogLevel::Warn.
  template <typename... Args>
  void warnf(const TraceContext &ctx, std::format_string<Args...> fmt, Args &&...args) noexcept {
    logf(LogLevel::Warn, ctx, fmt, std::forward<Args>(args)...);
  }
  /// logf() with LogLevel::Error.
  template <typename... Args>
  void errorf(const TraceContext &ctx, std::format_string<Args...> fmt, Args &&...args) noexcept {
    logf(LogLevel::Error, ctx, fmt, std::forward<Args>(args)...);
  }

  /// Messages that have been dropped because the queue was full.
  [[nodiscard]] uint64_t dropped() const noexcept { return queue_.dropped(); }

private:
  template <typename F>
  void push(LogLevel level, const TraceContext &ctx, F &&message) noexcept {
    const auto now = std::chrono::system_clock::now().time_since_epoch();
    queue_.push([&](TraceLogRecord &r) {
      r.timestamp_ns = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(now).count());
      r.context = ctx;
      r.level = level;
      r.service = service_;
      message(r);
    });
  }

  detail::BackgroundQueue<TraceLogRecord> queue_;
  LogLevel min_level_;
  StderrLogSink stderr_;
  ILogSink *sink_;
  std::array<char, 16> service_{};
};

} // namespace qbuem::tracing

/** @} */
