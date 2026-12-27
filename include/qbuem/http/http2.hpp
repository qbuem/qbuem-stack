#pragma once

/**
 * @file qbuem/http/http2.hpp
 * @brief The server's side of the HTTP/2 protocol (RFC 9113), without sockets.
 * @defgroup qbuem_http2 HTTP/2
 * @ingroup qbuem_http
 *
 * `App` uses this; there is no need to do so yourself. Bytes from the client go into
 * Http2Session::receive(), which calls the functions of Http2Events. What is to be sent to the
 * client collects in Http2Session::output().
 * @{
 */

#include <qbuem/http/hpack.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace qbuem {

/// Why a stream or a connection ends, as RFC 9113 numbers it.
enum class Http2Error : uint32_t {
  NoError = 0x0,
  ProtocolError = 0x1,
  InternalError = 0x2,
  FlowControlError = 0x3,
  SettingsTimeout = 0x4,
  StreamClosed = 0x5,
  FrameSizeError = 0x6,
  RefusedStream = 0x7,
  Cancel = 0x8,
  CompressionError = 0x9,
  ConnectError = 0xa,
  EnhanceYourCalm = 0xb,
  InadequateSecurity = 0xc,
  Http11Required = 0xd,
};

/// What a client may use.
struct Http2Limits {
  uint32_t max_streams = 128;           ///< At the same time, including those with a handler that still runs.
  uint32_t max_header_bytes = 64 * 1024;///< Of one request: names and values, after decompression.
  uint32_t stream_window = 256 * 1024;  ///< How much of a body may be on its way.
  uint32_t connection_window = 1024 * 1024; ///< The same for all streams of a connection together.
};

/// One request and its response.
class Http2Stream {
public:
  /// Where a field is.
  struct Field {
    uint32_t at; ///< In `text`: the name, and then the value.
    uint32_t name; ///< Bytes of the name.
    uint32_t value; ///< Bytes of the value.
  };

  /// Its number in the connection.
  uint32_t id = 0;

  // ── The request ────────────────────────────────────────────────────────────
  std::string text;          ///< Everything the fields refer to.
  std::vector<Field> fields; ///< Without the pseudo-header fields.
  Field method{};            ///< `:method`.
  Field path{};              ///< `:path`.
  Field authority{};         ///< `:authority`. Handlers find it as the field `host`.
  /// What the client has announced, -1 if it did not.
  int64_t content_length = -1;
  uint64_t received = 0;      ///< Bytes of the body so far.
  bool too_large = false;     ///< The fields exceed Http2Limits::max_header_bytes and are not complete.
  bool complete = false;      ///< The client has sent everything.
  bool closed = false;        ///< Nothing can be sent any more: it is over, or was reset.

  /// The name of a field.
  [[nodiscard]] std::string_view name(const Field &f) const noexcept { return {text.data() + f.at, f.name}; }
  /// The value of a field.
  [[nodiscard]] std::string_view value(const Field &f) const noexcept { return {text.data() + f.at + f.name, f.value}; }

  uint64_t sent = 0; ///< Bytes of the body of the response, so far.
  void *user = nullptr; ///< For Http2Events.

  /// Not everything given to Http2Session::send() has been taken.
  [[nodiscard]] bool is_sending() const noexcept { return sending; }
  /// The response was sent to its end.
  [[nodiscard]] bool is_ended() const noexcept { return ended; }

private:
  friend class Http2Session;
  int64_t send_window = 0;
  int64_t receive_window = 0;
  uint32_t consumed = 0;      ///< Not yet given back to the client's window.
  std::string_view data;      ///< To be sent.
  std::string trailers;       ///< A header block to be sent at the end.
  bool sending = false;       ///< `data`, `end` or `trailers` are waiting.
  bool end = false;
  bool ended = false;
  bool header_sent = false;
};

/// What a connection does with its streams. Called from within the functions of Http2Session.
class Http2Events {
public:
  Http2Events() = default;
  Http2Events(const Http2Events &) = delete;
  Http2Events &operator=(const Http2Events &) = delete;
  virtual ~Http2Events() = default;

  /// The header is there. `s.complete`: and there is no body.
  virtual void on_header(Http2Stream &s) = 0;
  /// Part of the body, the last one if `s.complete`. Call Http2Session::consumed() when there is
  /// room for more.
  virtual void on_data(Http2Stream &s, std::span<const uint8_t> data) = 0;
  /// The end of the body.
  virtual void on_complete(Http2Stream &s) = 0;
  /// What was given to Http2Session::send() is in the output and not needed any more.
  virtual void on_sent(Http2Stream &s) = 0;
  /// `s.closed` has become true. Call Http2Session::release() when `s` is not needed any more,
  /// now or later.
  virtual void on_closed(Http2Stream &s) = 0;
};

/// One HTTP/2 connection on the side of the server: from bytes to requests, and from responses to bytes. It does no input or output itself.
class Http2Session {
public:
  /// What a client sends first.
  static constexpr std::string_view kPreface = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";

  /// @param events Gets the streams. Must live longer.
  explicit Http2Session(Http2Events &events, const Http2Limits &limits = {});

  /// Bytes from the client, beginning with the preface. False if the connection is to be closed
  /// as soon as the output has been sent.
  bool receive(std::span<const uint8_t> bytes);

  // ── Sending ────────────────────────────────────────────────────────────────

  /// 100: go on and send the body.
  void send_continue(Http2Stream &s);
  /// The header of the response.
  /// @param block From HpackEncoder.
  void send_header(Http2Stream &s, std::string_view block, bool end);
  /// Part of the body, which must stay until on_sent(). One at a time.
  /// @param trailers A header block to be sent after the body; only with `end`.
  void send(Http2Stream &s, std::string_view data, bool end, std::string trailers = {});
  /// Put what send() was given into output() without a turn: only if it is one frame at most, may be sent, and output()
  /// is shorter than @p max. Also from within Http2Events.
  void send_now(Http2Stream &s, size_t max);
  /// End a stream with an error. The client is told.
  void reset(Http2Stream &s, Http2Error why);
  /// @p n bytes of the body have been used, so the client may send as many again.
  void consumed(Http2Stream &s, size_t n);
  /// Ask the client for a sign of life. The answer is only seen as bytes that arrive.
  void ping();

  /// Put the bodies into the output, as far as the client allows and up to `max` bytes in all.
  void fill(size_t max = kOutput);
  /// To be sent to the client. Whoever does so removes it.
  [[nodiscard]] std::string &output() noexcept { return out_; }

  // ── The end ────────────────────────────────────────────────────────────────

  /// No new requests. Those that have begun go on.
  void go_away(Http2Error why = Http2Error::NoError);
  /// The connection is gone: closes all streams.
  void abort();
  /// After on_closed(). The object is reused, but not before the next receive() or fill().
  void release(Http2Stream &s);
  /// To be called about once a second while something is received: how many useless frames are
  /// too many is counted from here.
  void new_second() noexcept { nuisance_ = 0; }

  /// Streams that have not been released.
  [[nodiscard]] size_t stream_count() const noexcept { return streams_.size(); }
  /// Is something waiting for its rest that is not part of a stream yet: the preface, a header, or a control frame?
  [[nodiscard]] bool is_in_the_middle() const noexcept;
  /// How many of these, and other frames, have been complete. So one can tell whether is_in_the_middle() is still about the same.
  [[nodiscard]] uint64_t complete_count() const noexcept { return complete_count_; }
  /// Has go_away() been called, or has the connection failed?
  [[nodiscard]] bool is_going_away() const noexcept { return going_away_; }
  /// `f(Http2Stream &)` for each stream. It may release the one it gets.
  template <typename F>
  void for_each(F &&f) {
    for (size_t i = streams_.size(); i-- > 0;) f(*streams_[i]);
  }

private:
  static constexpr uint32_t kFrame = 16 * 1024; ///< The largest payload, in both directions.
  static constexpr size_t kOutput = 256 * 1024;

  struct Frame {
    uint32_t size;
    uint8_t type;
    uint8_t flags;
    uint32_t stream;
    std::span<const uint8_t> payload;
  };

  bool frame(const Frame &f);
  bool on_data_frame(Frame f);
  bool on_headers(Frame f);
  bool on_continuation(const Frame &f);
  bool end_of_block();
  bool on_settings(const Frame &f);
  bool on_window_update(const Frame &f);
  bool read_request(Http2Stream &s, bool &malformed);
  bool read_trailers(bool &malformed);

  bool fail(Http2Error why);
  bool strip_padding(Frame &f) noexcept;
  Http2Stream *find(uint32_t id) noexcept;
  void recycle();
  void complete(Http2Stream &s);
  void close(Http2Stream &s);
  void reset_id(uint32_t id, Http2Error why);
  void frame_header(size_t size, uint8_t type, uint8_t flags, uint32_t stream);
  void header_block(uint32_t stream, std::string_view block, bool end);
  void window_update(uint32_t stream, uint32_t n);
  bool put_data(Http2Stream &s, size_t max);
  void end_sent(Http2Stream &s);

  Http2Events &events_;
  const Http2Limits limits_;
  HpackDecoder decoder_;
  std::string in_;  ///< The beginning of a frame, if not all of it has come.
  std::string out_;
  std::vector<std::unique_ptr<Http2Stream>> streams_;
  std::vector<std::unique_ptr<Http2Stream>> released_;
  std::vector<std::unique_ptr<Http2Stream>> spare_;
  std::array<uint32_t, 32> reset_ids_{}; ///< The last ones reset by us: the client may not know yet.
  size_t reset_next_ = 0;

  std::string block_; ///< A header block in several frames.
  uint32_t block_stream_ = 0;
  uint32_t block_frames_ = 0;
  bool in_block_ = false;
  bool block_end_stream_ = false;

  uint64_t complete_count_ = 0;
  uint32_t last_id_ = 0;
  uint32_t receiving_ = 0; ///< Streams that are not complete.
  int64_t send_window_ = 65535;
  int64_t receive_window_ = 65535;
  int64_t first_send_window_ = 65535; ///< Of new streams.
  uint32_t consumed_ = 0;
  uint32_t nuisance_ = 0; ///< Frames that cost work and achieve nothing. A request lowers it.
  size_t turn_ = 0;       ///< Which stream may send first.
  bool preface_done_ = false;
  bool settings_done_ = false;
  bool table_announced_ = false;
  bool going_away_ = false;
  bool failed_ = false;
};

} // namespace qbuem

/** @} */
