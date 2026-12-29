#pragma once

/**
 * @file qbuem/core/async_logger.hpp
 * @brief Access log that is formatted and written by a thread of its own.
 * @ingroup qbuem_core
 *
 * As text `[2026-01-31T23:59:59.123Z] GET /path 200 57µs`, or as JSON
 * `{"ts":"…","method":"GET","path":"/path","status":200,"duration_us":57}`. For messages of your own: `Logger`.
 *
 * @code
 * AsyncLogger logger;                             // to stderr
 * logger.start();
 * app.set_access_logger(logger.make_callback());
 * @endcode
 */

#include <qbuem/core/background_queue.hpp>
#include <qbuem/core/log_level.hpp>
#include <qbuem/core/text.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <initializer_list>
#include <string>
#include <string_view>

namespace qbuem {

/** @brief One finished request. Empty fields are not written. */
struct AccessRecord {
  /// GET and so on.
  std::string_view method;
  /// As it was asked for.
  std::string_view path;
  /// Of the response.
  int status = 0;
  /// From the request to the response, in microseconds.
  long duration_us = 0;
  /// Who has asked, if it is known.
  std::string_view remote_addr = {};
  /// See `request_id()`, if there is one.
  std::string_view request_id = {};
  /// Of the trace that it belongs to, if there is one.
  std::string_view trace_id = {};
};

/**
 * @brief Takes records from any thread and never makes it wait: if the ring is full, records are
 *        dropped and counted, and the log says how many.
 *
 * All texts of a record together may have 448 bytes; what is more is cut off at the end of the
 * longest. Whatever a client puts in there, a record stays one line, and in JSON one valid object.
 */
class AsyncLogger {
public:
  /**
   * @param capacity Records that may wait, 512 bytes each. Rounded up to a power of two.
   * @param out Stays open and has to outlive the logger.
   */
  explicit AsyncLogger(size_t capacity = 4096, std::FILE *out = stderr, LogFormat format = LogFormat::Text)
      : queue_(capacity), out_(out), format_(format) {}
  ~AsyncLogger() { stop(); }
  AsyncLogger(const AsyncLogger &) = delete;
  AsyncLogger &operator=(const AsyncLogger &) = delete;

  /** @brief Start the thread. Records before that wait in the ring. */
  void start() {
    queue_.start([this](const Entry &e) { format(e); }, [this] { write(); });
  }
  /** @brief Write everything and end the thread. No other thread may log any more. */
  void stop() {
    queue_.stop([this] {
      auto each = [this](const Entry &e) { format(e); };
      auto after = [this] { write(); };
      queue_.drain(each, after);
    });
  }

  /// Take a record. The strings are copied. Does not wait: if there is no room it is dropped.
  void log(const AccessRecord &r) noexcept {
    const auto now = std::chrono::system_clock::now();
    queue_.push([&](Entry &e) {
      e.time = now;
      e.status = r.status;
      e.duration_us = r.duration_us;
      const std::array<std::string_view, kTexts> texts{r.method, r.path, r.remote_addr, r.request_id, r.trace_id};
      size_t total = 0;
      for (size_t i = 0; i < kTexts; ++i) total += e.sizes[i] = static_cast<uint16_t>(std::min(texts[i].size(), e.text.size()));
      while (total > e.text.size()) {
        auto &longest = *std::ranges::max_element(e.sizes);
        const auto second = std::ranges::max(e.sizes, {}, [&](const uint16_t &s) { return &s == &longest ? uint16_t{0} : s; });
        const auto cut = static_cast<uint16_t>(std::min<size_t>(total - e.text.size(), std::max<size_t>((total - e.text.size()) / kTexts + 1, static_cast<size_t>(longest - second))));
        longest = static_cast<uint16_t>(longest - cut);
        total -= cut;
      }
      char *to = e.text.data();
      for (size_t i = 0; i < kTexts; ++i) {
        if (e.sizes[i] != 0) std::memcpy(to, texts[i].data(), e.sizes[i]);
        to += e.sizes[i];
      }
    });
  }
  /// The same with the most important ones.
  void log(std::string_view method, std::string_view path, int status, long duration_us) noexcept {
    log({.method = method, .path = path, .status = status, .duration_us = duration_us});
  }

  /** @brief For `App::set_access_logger()`. The logger has to outlive the app. */
  [[nodiscard]] std::function<void(std::string_view, std::string_view, int, long)> make_callback() {
    return [this](std::string_view m, std::string_view p, int s, long us) { log(m, p, s, us); };
  }

  /** @brief Records for which there was no room. */
  [[nodiscard]] uint64_t dropped() const noexcept { return queue_.dropped(); }

private:
  static constexpr size_t kTexts = 5;
  struct Entry {
    std::chrono::system_clock::time_point time;
    int64_t duration_us;
    int32_t status;
    std::array<uint16_t, kTexts> sizes;
    std::array<char, 448> text;
  };

  void format(const Entry &e) {
    const size_t before = buffer_.size();
    try {
      append(e);
    } catch (...) { // no memory: write() says so
      buffer_.resize(before);
      ++lost_;
    }
    if (buffer_.size() >= size_t{64} * 1024) write();
  }
  void append(const Entry &e) {
    std::array<std::string_view, kTexts> texts;
    const char *from = e.text.data();
    for (size_t i = 0; i < kTexts; ++i) {
      texts[i] = {from, e.sizes[i]};
      from += e.sizes[i];
    }
    if (format_ == LogFormat::Json) {
      buffer_ += "{\"ts\":\"";
      times_.append(buffer_, e.time, 3);
      json("\",\"method\":\"", texts[0]);
      json("\",\"path\":\"", texts[1]);
      buffer_ += "\",\"status\":" + std::to_string(e.status) + ",\"duration_us\":" + std::to_string(e.duration_us);
      static constexpr std::array<std::string_view, kTexts> kNames{"", "", ",\"remote_addr\":\"", ",\"request_id\":\"", ",\"trace_id\":\""};
      for (size_t i = 2; i < kTexts; ++i) {
        if (texts[i].empty()) continue;
        json(kNames[i], texts[i]);
        buffer_ += '"';
      }
      buffer_ += "}\n";
    } else {
      buffer_ += '[';
      times_.append(buffer_, e.time, 3);
      buffer_ += "] ";
      detail::append_line(buffer_, texts[0]);
      buffer_ += ' ';
      detail::append_line(buffer_, texts[1]);
      buffer_ += ' ' + std::to_string(e.status) + ' ' + std::to_string(e.duration_us) + "µs";
      for (size_t i = 2; i < kTexts; ++i) {
        if (texts[i].empty()) continue;
        buffer_ += ' ';
        detail::append_line(buffer_, texts[i]);
      }
      buffer_ += '\n';
    }
  }
  void json(std::string_view before, std::string_view text) {
    buffer_ += before;
    detail::append_json(buffer_, text);
  }
  void write() {
    std::fwrite(buffer_.data(), 1, buffer_.size(), out_);
    if (const uint64_t all = queue_.dropped() + lost_; all != reported_) { // needs no memory
      const auto n = static_cast<unsigned long long>(all - std::exchange(reported_, all));
      if (format_ == LogFormat::Json) std::fprintf(out_, "{\"dropped\":%llu}\n", n);
      else std::fprintf(out_, "(%llu records dropped)\n", n);
    }
    std::fflush(out_);
    buffer_.clear();
  }

  detail::BackgroundQueue<Entry> queue_;
  std::FILE *out_;
  LogFormat format_;
  // Of the thread:
  detail::Timestamps times_;
  std::string buffer_;
  uint64_t lost_ = 0; ///< Taken from the queue, and then there was no memory for the text.
  uint64_t reported_ = 0;
};

} // namespace qbuem
