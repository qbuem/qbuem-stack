/**
 * @file video_station_example.cpp
 * @brief Pictures from anywhere, changed, watched for motion, and shown in a browser that also controls all of it.
 *
 *     camera, file, pipe      ┌ StaticPipeline ─────────────────────────────────────┐
 *     or another process ────►│ capture ► filters (own thread) ► watch ► draw, show ├──► events: lines of JSON
 *                             └────────────────────────────────────────┬────────────┘
 *                                      ▲                               └ Streamer (own thread) ► Broadcast
 *                                      └── Panel ◄── browser, curl, or this console                 │
 *                                                       http://127.0.0.1:8080/ ◄────────────────────┘
 *
 *     video_station_example                              a test picture
 *     video_station_example camera:                      the first camera; the system may ask you
 *     video_station_example /dev/video0 port=9000
 *     video_station_example clip.mp4 everybody          whoever can reach this machine may look, and change things
 *     ffmpeg -i rtsp://... -f yuv4mpegpipe - | video_station_example -
 *
 * Two processes, so that the camera goes on whatever happens to the other one:
 *
 *     video_station_example camera: share=front          only takes pictures, and gives them away
 *     video_station_example shm:front
 *
 * Control it in the browser, by typing `list` or `set picture.light.brightness 0.3` here, or from anywhere with
 *
 *     curl -X PUT -d 0.3 http://127.0.0.1:8080/video/controls/picture.light.brightness
 */

#include <qbuem/compat/print.hpp>
#include <qbuem/core/awaiters.hpp>
#include <qbuem/core/dispatcher.hpp>
#include <qbuem/pipeline/static_pipeline.hpp>
#include <qbuem/video/filter.hpp>
#include <qbuem/video/shared.hpp>
#include <qbuem/video/source.hpp>
#include <qbuem/video/web.hpp>

#include <atomic>
#include <charconv>
#include <csignal>
#include <span>
#include <string>
#include <string_view>
#include <unistd.h>

using namespace qbuem;
using namespace std::chrono_literals;
using std::println;
using video::Frame;

constexpr std::string_view kPage = R"(<!doctype html><meta charset="utf-8"><title>video station</title>
<style>body{font:14px system-ui;margin:20px;display:flex;gap:24px;flex-wrap:wrap}img{max-width:100%;background:#222;border-radius:6px}
label{display:grid;grid-template-columns:190px 160px 60px;gap:8px;margin:5px 0;align-items:center}</style>
<div><img src="/video/stream" alt="live picture"></div><div id="controls"></div>
<script>
const box = document.getElementById('controls');
const put = (name, value) => fetch('/video/controls/' + name, {method: 'PUT', body: String(value)});
fetch('/video/controls').then(r => r.json()).then(all => { for (const c of all) {
  const row = document.createElement('label'), text = document.createElement('span'), now = document.createElement('span');
  text.textContent = c.name;
  let input = document.createElement(c.kind === 'choice' ? 'select' : 'input');
  if (c.kind === 'choice') c.choices.forEach((name, i) => { if (name) input.add(new Option(name, i)); });
  else if (c.kind === 'toggle') { input.type = 'checkbox'; input.checked = c.value !== 0; }
  else if (c.kind === 'button') { input.type = 'button'; input.value = 'do it'; }
  else { input.type = 'range'; input.min = c.min; input.max = c.max; input.step = c.kind === 'integer' ? 1 : 'any'; now.textContent = c.value; }
  if (c.kind !== 'toggle' && c.kind !== 'button') input.value = c.value;
  input.disabled = !!c.read_only;
  input.addEventListener(c.kind === 'button' ? 'click' : 'input', () => {
    const value = c.kind === 'toggle' ? Number(input.checked) : c.kind === 'button' ? 1 : input.value;
    if (c.min !== undefined) now.textContent = Number(value).toFixed(c.kind === 'integer' ? 0 : 2);
    put(c.name, value);
  });
  row.append(text, input, now); box.append(row);
}});
</script>)";

/// A picture and what is known about it. More stages would add to it: what a neural network sees, for example.
struct Scene {
  Frame frame;
  video::Motion::Seen motion{};
};

/// Less of the picture than this is the noise of the camera.
constexpr double kMoving = 0.002;

/// Tells when something begins and ends. Your own rules would be here.
Task<void> tell(StaticPipeline<Frame, Scene> &pipeline, std::atomic<uint64_t> &pictures) {
  bool moving = false;
  while (auto item = co_await pipeline.output()->recv()) {
    const Scene &s = item->value;
    ++pictures;
    if ((s.motion.share > kMoving) == moving) continue;
    moving = !moving;
    println(R"({{"picture":{},"moving":{},"share":{:.3f},"x":{},"y":{},"age_us":{}}})", s.frame.number, moving, s.motion.share, s.motion.where.x,
            s.motion.where.y, std::chrono::duration_cast<std::chrono::microseconds>(Frame::Clock::now() - s.frame.taken).count());
  }
}

/// Orders from the keyboard.
Task<void> console(video::Panel &panel) {
  std::string line;
  std::array<char, 256> part{};
  while (true) {
    const ssize_t n = co_await AsyncRead{.fd = STDIN_FILENO, .buf = part.data(), .count = part.size()};
    if (n <= 0) co_return;
    line.append(part.data(), static_cast<size_t>(n));
    for (size_t end = 0; (end = line.find('\n')) != std::string::npos; line.erase(0, end + 1)) std::print("{}", panel.command(line.substr(0, end)));
    std::fflush(stdout);
  }
}

/// Only takes pictures, and gives them to another process.
Task<void> give_away(const video::SourcePtr source, video::SharedOutput &out, Dispatcher &d) { // NOLINT(performance-unnecessary-value-param)
  while (true) {
    auto next = source->next();
    const auto f = co_await next;
    if (!f) break;
    (void)out.send(*f); // nobody there, or too slow: this one is lost, and the next one is newer
  }
  if (source->error()) println("{}", source->error().message());
  d.stop();
}

int main(int argc, char **argv) {
  std::string what = "pattern:";
  std::string share;
  int port = 8080;
  bool everybody = false;
  for (const std::string_view a : std::span(argv, static_cast<size_t>(argc)).subspan(1)) {
    if (a.starts_with("share=")) share = a.substr(6);
    else if (a.starts_with("port=")) (void)std::from_chars(a.data() + 5, a.data() + a.size(), port);
    else if (a == "everybody") everybody = true;
    else if (a == "--help") {
      println("video_station_example [SOURCE] [port=8080] [everybody] [share=NAME]\ncameras:");
      for (const auto &c : video::cameras()) println("  {}  {}", c.what, c.name);
      return 0;
    } else what = a;
  }

  // A camera may be pulled out, and another process may end and come back. A file that ends is at its end.
  const bool comes_back = what.starts_with("shm:") || what.starts_with("camera:") || what.starts_with("/dev/");
  const video::Options wishes{.width = 640, .height = 480, .loop = true};
  if (const auto first = video::open(what, wishes); !first) { // a wrong name is not worth waiting for
    println("{}: {}", what, first.error().message());
    return 1;
  }
  auto opened = video::reconnecting([what, wishes] { return video::open(what, wishes); }, {.attempts = comes_back ? 0 : 1, .at_end = comes_back});
  if (!opened) {
    println("{}: {}", what, opened.error().message());
    return 1;
  }
  const video::SourcePtr source = *opened;
  Dispatcher d(1);

  if (!share.empty()) {
    auto out = video::SharedOutput::create(share, source->format());
    if (!out) {
      println("share={}: {}", share, out.error().message());
      return 1;
    }
    println("{} is given to shm:{}", source->name(), share);
    d.spawn([](Dispatcher &dispatcher) -> Task<void> { // Ctrl-C
      (void)Reactor::current()->register_signal(SIGINT, [&dispatcher](int) { dispatcher.stop(); });
      co_return;
    }(d));
    d.spawn(give_away(source, *out, d));
    d.run();
    return 0;
  }

  // What is done with the pictures.
  video::Chain chain;
  chain.add<video::Convert>("convert", video::Pixels::Nv12).add<video::Flip>("flip").add<video::Adjust>("light").add<video::Blur>("blur", 1);
  OffloadPool threads(2); // after the chain, so that its threads end before the chain does
  video::Motion motion;
  std::atomic<double> show_motion{1};
  video::ControlSet view;
  view.add({.name = "show_motion", .kind = video::Control::Kind::Toggle, .preset = 1}, show_motion);
  video::Broadcast live;
  video::Streamer streamer(video::jpeg_encoder(80), live, threads);
  video::FramePool drawings = *video::FramePool::make({.width = 2, .height = 2, .pixels = video::Pixels::Nv12}, 1); // until the size is known

  video::Panel panel;
  panel.add("source", source->controls());
  panel.add("picture", *chain.controls());
  panel.add("motion", motion.controls());
  panel.add("view", view);
  panel.add("stream", streamer.controls());

  const auto watch = [&](Frame f) -> Result<Scene> {
    const auto seen = motion(f);
    if (!seen) return std::unexpected(seen.error());
    return Scene{.frame = std::move(f), .motion = *seen};
  };
  const auto show = [&](Scene s) {
    if (live.viewers() == 0) return s;
    if (s.motion.share <= kMoving || show_motion == 0) {
      (void)streamer(s.frame);
      return s;
    }
    // On a copy: others may want the picture as it is.
    if (drawings.format() != s.frame.format())
      if (auto p = video::FramePool::make(s.frame.format(), 4)) drawings = std::move(*p);
    if (Frame copy = drawings.try_get(); copy && video::convert(s.frame, copy)) {
      copy.number = s.frame.number;
      copy.taken = s.frame.taken;
      (void)video::draw_rect(copy, s.motion.where, {80, 230, 120});
      (void)streamer(std::move(copy));
    }
    return s;
  };
  // The channels are short: what waits in them gets old.
  auto pipeline = pipeline_builder<Frame>()
                      .with_source(video::from(source), 2)
                      .add(video::through(chain, threads), {.channel_cap = 2})
                      .add(watch, {.channel_cap = 2})
                      .add(show, {.channel_cap = 2})
                      .build();

  App app(1);
  if (!everybody) // a camera is nobody else's business
    app.use([](const Request &req, Response &res) {
      const std::string_view from = req.remote_addr();
      if (from == "127.0.0.1" || from == "::1" || from == "::ffff:127.0.0.1") return true;
      res.status(403).body("only from this machine\n");
      return false;
    });
  app.get("/", [](const Request &, Response &res) { res.status(200).header("Content-Type", "text/html; charset=utf-8").body(kPage); });
  video::serve(app, "/video", panel, &live, std::string(streamer.media_type()));

  std::atomic<uint64_t> pictures{0};
  d.spawn(tell(pipeline, pictures));
  if (what != "-" && ::isatty(STDIN_FILENO) != 0) d.spawn(console(panel));
  if (const auto r = pipeline.start(d); !r) {
    println("{}: {}", what, r.error().message());
    return 1;
  }
  Thread work([&d] { d.run(); });
  println("{}, {} x {}: http://127.0.0.1:{}/ {}", source->name(), source->format().width, source->format().height, port,
          everybody ? "(everybody who can reach this machine)" : "(only from this machine)");
  std::fflush(stdout);
  const auto r = app.listen(port); // until Ctrl-C
  if (!r) println("{}", r.error().message());

  live.close();
  source->stop();
  (void)d.drain(2s); // the pipeline ends by itself, then the loop
  work.join();
  const auto s = source->stats();
  println("{} pictures, {} lost by the source, {} not shown since the encoder was busy", pictures.load(), s.dropped, streamer.skipped());
  return r ? 0 : 1;
}
