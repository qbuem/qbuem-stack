#pragma once

/**
 * @file qbuem/middleware/sse.hpp
 * @brief Server-Sent Events: a response that goes on, for a browser's `EventSource`.
 * @ingroup qbuem_middleware
 *
 * @code
 * app.get("/prices", AsyncHandler([](const Request &, Response &res) -> Task<void> {
 *   SseStream sse(res);
 *   while (sse.is_open()) {                       // false when the client has gone
 *     co_await sse.send_async(next_price(), "price");
 *     co_await sleep(1000);
 *   }
 * }));
 * @endcode
 *
 * `send_async()` sends an event at once. `send()` only adds it to the response, which is sent when
 * the handler returns; this is for handlers that are not coroutines.
 */

#include <algorithm>
#include <cstdint>
#include <string>
#include <string_view>

#include <qbuem/core/task.hpp>
#include <qbuem/http/response.hpp>

namespace qbuem {

/** @brief Writes events into a response. The response must live longer. */
class SseStream {
public:
  /// Sets the status and the header.
  explicit SseStream(Response &res) : res_(res) {
    res_.status(200)
        .header("Content-Type", "text/event-stream; charset=utf-8")
        .header("Cache-Control", "no-cache")
        .header("X-Accel-Buffering", "no"); // nginx would collect the events
  }
  SseStream(const SseStream &) = delete;
  SseStream &operator=(const SseStream &) = delete;
  ~SseStream() { (void)detail::guarded([this] { close(); }); }

  /**
   * @brief Add an event.
   *
   * @param data  The text. It may have several lines; the browser gets them with "\n" between.
   * @param event The type of the event; "message" if empty.
   * @param id    The browser sends the last one as `Last-Event-ID` when it connects again.
   * @param retry After how many milliseconds it should do that, or -1.
   *
   * Line ends in @p event and @p id are left out, since they would begin another field. If there is
   * only an id or a time, the browser takes note of it without telling the page.
   */
  SseStream &send(std::string_view data, std::string_view event = {}, std::string_view id = {},
                  int retry = -1) {
    if (closed_) return *this;
    frame_.clear();
    frame(frame_, data, event, id, retry);
    res_.chunk(frame_);
    return *this;
  }

  /** @brief Add an event and send it. Returns when the kernel has taken it. */
  Step<void> send_async(std::string_view data, std::string_view event = {},
                        std::string_view id = {}, int retry = -1) {
    send(data, event, id, retry);
    return res_.flush();
  }

  /** @brief Add a line that browsers ignore, so that proxies do not take the connection for dead. */
  SseStream &heartbeat() {
    if (!closed_)
      res_.chunk(": ping\n\n");
    return *this;
  }

  /** @brief Add such a line and send it. */
  Step<void> heartbeat_async() {
    heartbeat();
    return res_.flush();
  }

  /** @brief Can `send_async()` still send something? */
  [[nodiscard]] bool is_open() const noexcept { return !closed_ && res_.is_stream_open(); }

  /** @brief End the response. The destructor does it too. */
  void close() {
    if (!closed_)
      res_.end_chunks();
    closed_ = true;
  }

  /** @brief End the response and send what is left. */
  Step<void> close_async() {
    closed_ = true;
    return res_.flush_end();
  }

private:
  static void field(std::string &out, std::string_view name, std::string_view value) {
    out += name;
    while (!value.empty()) {
      const size_t n = std::min(value.find_first_of(std::string_view("\r\n\0", 3)), value.size());
      out += value.substr(0, n);
      value.remove_prefix(std::min(n + 1, value.size()));
    }
    out += '\n';
  }

  static void frame(std::string &out, std::string_view data, std::string_view event, std::string_view id, int retry) {
    out.reserve(48 + event.size() + id.size() + data.size());
    if (!event.empty())
      field(out, "event: ", event);
    if (!id.empty())
      field(out, "id: ", id);
    if (retry >= 0)
      field(out, "retry: ", std::to_string(retry));
    if (!data.empty() || !event.empty() || (id.empty() && retry < 0)) {
      for (;;) { // CR, LF and CR LF all end a line
        const size_t end = data.find_first_of("\r\n");
        field(out, "data: ", data.substr(0, end));
        if (end == std::string_view::npos)
          break;
        data.remove_prefix(end + (data.substr(end).starts_with("\r\n") ? 2 : 1));
      }
    }
    out += '\n';
  }

  Response &res_;
  std::string frame_; ///< Memory for the next one.
  bool closed_ = false;
};

} // namespace qbuem
