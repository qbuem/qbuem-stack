#pragma once

/**
 * @file qbuem/video/web_live.hpp
 * @brief Live pictures for browsers, each with the profile that its connection can take.
 * @ingroup qbuem_video
 *
 * Link to `qbuem-stack::video-web`.
 *
 * @code
 * App app;
 * video::serve_live(app, "/live", live);
 * app.listen(8080);                          // http://localhost:8080/live/ is a player
 * @endcode
 *
 * | request | answer |
 * |---------|--------|
 * | `GET /live/` | a page with a player |
 * | `GET /live/profiles` | Live::json() |
 * | WebSocket `/live/ws` | see below |
 * | `GET /live/mjpeg?profile=NAME` | for `<img>` and whatever cannot do more. A profile with JPEG; 503 if there is no room |
 *
 * The WebSocket. The client begins with `join profile=auto height=720 codecs=h264,jpeg`, all of it optional, and gets the
 * messages of LiveMessage. It answers with `ack NUMBER` when it has one, a few times a second; it stands for all before, and can say
 * `profile NAME` at any time. It gets `profile NAME CODEC` when that has changed, with the name that
 * WebCodecs has for the codec, and `error ...` before it is turned away.
 *
 * All but JPEG needs WebCodecs, which browsers have only for pages from `https:` or `localhost`. The player uses JPEG otherwise.
 * There is no login: see web.hpp.
 */

#include <qbuem/core/awaiters.hpp>
#include <qbuem/core/cancel.hpp>
#include <qbuem/qbuem_stack.hpp>
#include <qbuem/video/live.hpp>

#include <charconv>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>

namespace qbuem::video {

namespace detail {

/// `NAME=` in a line of words.
inline std::optional<std::string_view> word_of(std::string_view line, std::string_view name) {
  for (std::size_t at = 0; at < line.size();) {
    const std::size_t end = std::min(line.find(' ', at), line.size());
    const std::string_view word = line.substr(at, end - at);
    if (word.size() > name.size() && word.starts_with(name) && word[name.size()] == '=') return word.substr(name.size() + 1);
    at = end + 1;
  }
  return std::nullopt;
}
template <typename T>
bool number_of(std::string_view text, T &to) {
  const auto r = std::from_chars(text.data(), text.data() + text.size(), to);
  return r.ec == std::errc{} && r.ptr == text.data() + text.size();
}

/// One WebSocket. All of it runs on the thread of the connection. Ends with it, also if it waits for a picture.
struct LiveSession : private Reactor::Soon {
  using Conn = std::shared_ptr<WsConnection<>>;
  std::optional<Live::Viewer> viewer;
  bool open = true;
  bool sends = false; ///< In run(), which must not be destroyed then.
  std::optional<Task<void>> running; // after what it uses
  std::shared_ptr<LiveSession> keep_; ///< Until it is out of run().

  static Task<void> run(LiveSession *self, WsConnection<> *conn, Live *live) {
    try {
      co_await send_all(self, conn, live);
    } catch (...) { // no memory: the player would wait for ever, but it can come again
      qbuem::detail::report_exception();
      self->sends = true;
      if (self->open) (void)qbuem::detail::guarded([&] { conn->close(WsCloseCode::InternalError); });
      self->sends = false;
    }
  }
  static Task<void> send_all(LiveSession *self, WsConnection<> *conn, Live *live) {
    std::size_t profile = SIZE_MAX;
    while (self->open) {
      auto coming = self->viewer->next();
      const auto message = co_await coming;
      if (!message) break;
      self->sends = true;
      if (message->profile() != profile) {
        profile = message->profile();
        conn->send_text("profile " + live->profiles().at(profile).name + " " + codec_text(message->codec(), message->picture())); // it is a key
      }
      conn->send_binary(std::as_bytes(message->bytes()));
      self->sends = false;
    }
    self->sends = true;
    if (self->open) conn->close(WsCloseCode::GoingAway, "no more pictures");
    self->sends = false;
  }

  /// The connection has gone.
  static void end(std::shared_ptr<LiveSession> self) { // NOLINT(performance-unnecessary-value-param)
    self->open = false;
    if (!self->sends) return;
    LiveSession *const me = self.get();
    me->run_ = [](Reactor::Soon *s) { const auto last = std::move(static_cast<LiveSession *>(s)->keep_); };
    me->keep_ = std::move(self); // a little later
    Reactor::current()->run_soon(me);
  }

  void hear(const Conn &conn, Live *live, std::string_view text) {
    if (text.starts_with("ack ")) {
      uint64_t n = 0;
      if (viewer && number_of(text.substr(4), n)) viewer->acknowledge(n);
      return;
    }
    if (text.starts_with("profile ") && viewer) {
      if (const auto r = viewer->choose(std::string(text.substr(8))); !r) conn->send_text("error " + r.error().message());
      return;
    }
    if (!text.starts_with("join") || viewer) return conn->close(WsCloseCode::PolicyViolation, "join first, and once");
    JoinOptions o;
    o.acknowledges = true;
    o.profile = word_of(text, "profile").value_or("auto");
    for (std::string_view rest = word_of(text, "codecs").value_or(""); !rest.empty();) {
      const auto end = std::min(rest.find(','), rest.size());
      if (const auto c = codec_of(rest.substr(0, end))) o.codecs.push_back(*c);
      rest.remove_prefix(std::min(end + 1, rest.size()));
      if (rest.empty() && o.codecs.empty()) return conn->close(WsCloseCode::PolicyViolation, "none of these codecs");
    }
    if (const auto h = word_of(text, "height")) (void)number_of(*h, o.height);
    auto v = live->join(o);
    if (!v) {
      conn->send_text("error " + v.error().message());
      return conn->close(WsCloseCode::TryAgainLater, "no room");
    }
    viewer.emplace(std::move(*v));
    running.emplace(run(this, conn.get(), live));
    (void)running->start();
  }
};

inline constexpr std::string_view kLivePlayer = R"html(<!doctype html><meta charset="utf-8"><meta name="viewport" content="width=device-width"><title>live</title>
<style>body{margin:0;background:#111;color:#ddd;font:14px system-ui}canvas{display:block;max-width:100vw;max-height:calc(100vh - 44px);margin:auto}
#bar{display:flex;gap:14px;align-items:center;padding:8px 12px;height:28px}select{font:inherit}</style>
<div id="bar"><select id="choice" aria-label="profile"><option>auto</option></select><span id="now">connecting</span></div><canvas id="view"></canvas>
<script>
const view = document.getElementById('view'), draw = view.getContext('2d'), now = document.getElementById('now'), choice = document.getElementById('choice');
// What this browser can play. The server takes the first profile that has one of them.
const known = {h264: 'avc1.640028', h265: 'hev1.1.6.L120.B0', vp8: 'vp8', vp9: 'vp09.00.40.08', av1: 'av01.0.08M.08'}, codecs = ['jpeg'];
let newest, answering = 0, decoder, codec = '', configured = '', profile = '', count = 0, bytes = 0, delay = 0, wait = 500;
function show(picture, w, h) {
  if (view.width !== w || view.height !== h) { view.width = w; view.height = h; }
  draw.drawImage(picture, 0, 0); picture.close(); count++;
}
function decode(data, key, taken) {
  if (key) {
    if (!decoder || decoder.state !== 'configured' || configured !== codec) {
      if (decoder && decoder.state !== 'closed') decoder.close();
      decoder = new VideoDecoder({output: f => show(f, f.displayWidth, f.displayHeight), error: e => { now.textContent = e.message; }});
      decoder.configure({codec, optimizeForLatency: true}); configured = codec;
    }
  }
  if (decoder && decoder.state === 'configured') decoder.decode(new EncodedVideoChunk({type: key ? 'key' : 'delta', timestamp: taken, data}));
}
let socket;
function connect() {
  socket = new WebSocket(location.href.replace(/^http/, 'ws').replace(/[^/]*$/, 'ws'));
  socket.binaryType = 'arraybuffer';
  socket.onopen = () => { wait = 500; socket.send(`join profile=${choice.value} height=${Math.round(innerHeight * devicePixelRatio)} codecs=${codecs}`); };
  socket.onmessage = async e => {
    if (typeof e.data === 'string') { if (e.data.startsWith('profile ')) [, profile, codec] = e.data.split(' '); else now.textContent = e.data; return; }
    const head = new DataView(e.data), taken = Number(head.getBigUint64(16, true)), data = new Uint8Array(e.data, 28);
    newest = head.getBigUint64(8, true); // the last one must be answered as well, or it seems to be under way for ever
    if (!answering) { const s = socket; answering = setTimeout(() => { answering = 0; if (s.readyState === 1) s.send('ack ' + newest); }, 50); }
    bytes += e.data.byteLength; delay = Date.now() - taken / 1000;
    if (head.getUint8(2) !== 0) decode(data, head.getUint8(3) & 1, taken);
    else { const p = await createImageBitmap(new Blob([data], {type: 'image/jpeg'})); show(p, p.width, p.height); }
  };
  socket.onclose = () => { setTimeout(connect, wait); wait = Math.min(wait * 2, 8000); };
}
async function begin() {
  if ('VideoDecoder' in window)
    for (const name in known) try { if ((await VideoDecoder.isConfigSupported({codec: known[name]})).supported) codecs.push(name); } catch {}
  const all = await (await fetch('profiles')).json();
  for (const p of all.profiles) if (codecs.includes(p.codec)) choice.add(new Option(p.name));
  connect();
}
choice.onchange = () => socket.send('profile ' + choice.value);
setInterval(() => { if (count) now.textContent = `${profile}  ${view.width} x ${view.height}  ${count} fps  ${(bytes * 8 / 1e6).toFixed(1)} Mbps  ${delay.toFixed(0)} ms old`; count = bytes = 0; }, 1000);
begin();
</script>)html";

} // namespace detail

/// Before `listen()`. `live` must live longer than the App.
inline void serve_live(App &app, const std::string &prefix, Live &live) {
  const auto page = [](const Request &, Response &res) { res.status(200).header("Content-Type", "text/html; charset=utf-8").body(detail::kLivePlayer); };
  app.get(prefix + "/", page);
  app.get(prefix + "/profiles", [&live](const Request &, Response &res) {
    res.status(200).header("Content-Type", "application/json").header("Cache-Control", "no-store").body(live.json());
  });

  struct Sessions {
    std::mutex mutex; // the App has several threads
    std::unordered_map<const void *, std::shared_ptr<detail::LiveSession>> all;
  };
  const auto sessions = std::make_shared<Sessions>();
  const auto find = [sessions](const void *conn) {
    const std::scoped_lock lock(sessions->mutex);
    const auto it = sessions->all.find(conn);
    return it == sessions->all.end() ? nullptr : it->second;
  };
  app.ws(prefix + "/ws", {.on_open =
                              [sessions](const auto &conn) {
                                const std::scoped_lock lock(sessions->mutex);
                                sessions->all.emplace(conn.get(), std::make_shared<detail::LiveSession>());
                              },
                          .on_message =
                              [find, &live](const auto &conn, WsMessage m) {
                                if (const auto s = find(conn.get()); s && m.is_text) s->hear(conn, &live, m.text());
                              },
                          .on_close =
                              [sessions, find](const auto &conn, uint16_t) {
                                auto s = find(conn.get());
                                {
                                  const std::scoped_lock lock(sessions->mutex);
                                  sessions->all.erase(conn.get());
                                }
                                if (s) detail::LiveSession::end(std::move(s));
                              }});

  app.get(prefix + "/mjpeg", AsyncHandler([&live, &app](const Request &req, Response &res) -> Task<void> {
            JoinOptions o;
            o.codecs = {Codec::Jpeg};
            if (const auto p = req.query("profile"); !p.empty()) o.profile = p;
            const auto all = live.profiles();
            const auto it = std::ranges::find(all, o.profile, &Profile::name);
            auto viewer = it != all.end() && it->codec != Codec::Jpeg ? Result<Live::Viewer>(std::unexpected(std::make_error_code(std::errc::not_supported))) : live.join(o);
            if (!viewer) {
              const auto e = viewer.error();
              res.status(e == std::errc::no_such_file_or_directory ? 404 : e == std::errc::not_supported ? 415 : 503).body(e.message() + "\n");
              co_return;
            }
            res.status(200).header("Content-Type", "multipart/x-mixed-replace; boundary=picture").header("Cache-Control", "no-store").header("X-Accel-Buffering", "no");
            std::string part = "--picture\r\n";
            while (res.is_stream_open() && !app.stopping().stop_requested()) {
              const auto message = co_await with_timeout(viewer->next(), std::chrono::seconds(1));
              if (!message) continue; // look whether the client is still there
              if (!*message) break;
              const auto bytes = (*message)->picture();
              part += "Content-Type: image/jpeg\r\nContent-Length: " + std::to_string(bytes.size()) + "\r\n\r\n";
              part.append(reinterpret_cast<const char *>(bytes.data()), bytes.size());
              part += "\r\n--picture\r\n"; // now, because a browser shows a picture when it sees this
              res.chunk(part);
              part.clear();
              co_await res.flush();
            }
          }));
}

} // namespace qbuem::video
