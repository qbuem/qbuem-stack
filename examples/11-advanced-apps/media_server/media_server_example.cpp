/**
 * @file media_server_example.cpp
 * @brief Live pictures for many browsers, each with the quality that its connection can take.
 *
 *     camera, file or network ─► StaticPipeline ─► LiveEncoder ─► Live ─┬─► WebSocket, MJPEG ─► browsers
 *                                                  (own threads,        │
 *                                                  one encoder for each └─► shared memory ─► the same in other processes
 *                                                  profile in use)
 *
 *     media_server_example                              a test picture; then open http://127.0.0.1:8080/live/
 *     media_server_example camera: everybody            whoever can reach this machine may look, and change things
 *     media_server_example camera: most_mbps=500        for all viewers together; then the bitrates go down, to a half at most
 *
 * Profiles of your own, each with its codec. The first that a browser can play says which codec it gets:
 *
 *     media_server_example "name=hd codec=h265 height=1080 kbps=2800" "name=sd codec=h265 height=480 kbps=700"
 *                          "name=old codec=h264 height=720 kbps=2000" "name=any codec=jpeg height=360 fps=10"
 *
 * Several processes. If one that serves crashes, only its viewers notice, and if the one with the camera does, they all go on
 * when it is back:
 *
 *     media_server_example camera: share=front port=8080
 *     media_server_example from=front port=8081
 *
 * What it does, and changing it while it runs:
 *
 *     curl http://127.0.0.1:8080/live/profiles
 *     curl -X PUT -d 1500 http://127.0.0.1:8080/video/controls/live.high.kbps
 *     curl -X PUT -d 0 http://127.0.0.1:8080/video/controls/live.high.on
 */

#include <qbuem/compat/print.hpp>
#include <qbuem/core/dispatcher.hpp>
#include <qbuem/pipeline/static_pipeline.hpp>
#include <qbuem/video/live.hpp>
#include <qbuem/video/shared_live.hpp>
#include <qbuem/video/source.hpp>
#include <qbuem/video/web.hpp>
#include <qbuem/video/web_live.hpp>
#ifdef WITH_FFMPEG
#include <qbuem/video/ffmpeg.hpp>
#endif

#include <charconv>
#include <span>
#include <string>
#include <string_view>

using namespace qbuem;
using namespace std::chrono_literals;
using std::println;
using video::Frame;

struct Wishes {
  std::string source = "pattern:";
  std::string share;
  std::string from;
  int port = 8080;
  double most_mbps = 0;
  bool everybody = false;
  std::vector<video::Profile> profiles;
};

bool understand(std::span<char *> words, Wishes &w) {
  const auto number = [](std::string_view text, auto &to) {
    const auto r = std::from_chars(text.data(), text.data() + text.size(), to);
    return r.ec == std::errc{} && r.ptr == text.data() + text.size();
  };
  for (const std::string_view a : words) {
    if (a.starts_with("share=")) w.share = a.substr(6);
    else if (a.starts_with("from=")) w.from = a.substr(5);
    else if (a == "everybody") w.everybody = true;
    else if (a.starts_with("port=")) {
      if (!number(a.substr(5), w.port)) return false;
    } else if (a.starts_with("most_mbps=")) {
      if (!number(a.substr(10), w.most_mbps)) return false;
    } else if (a.starts_with("name=")) {
      auto p = video::profile_of(a);
      if (!p) return false;
      w.profiles.push_back(std::move(*p));
    } else if (a.starts_with("-") && a != "-") {
      return false;
    } else {
      w.source = a;
    }
  }
  return true;
}

/// The page, the pictures and the controls, until Ctrl-C.
int serve(video::Live &live, const Wishes &w) {
  App app(2);
  if (!w.everybody) // a camera is nobody else's business
    app.use([](const Request &req, Response &res) {
      const std::string_view from = req.remote_addr();
      if (from == "127.0.0.1" || from == "::1" || from == "::ffff:127.0.0.1") return true;
      res.status(403).body("only from this machine\n");
      return false;
    });
  video::Panel panel;
  panel.add("live", live.controls());
  video::serve(app, "/video", panel);
  video::serve_live(app, "/live", live);
  println("http://127.0.0.1:{}/live/ {}", w.port, w.everybody ? "(everybody who can reach this machine)" : "(only from this machine)");
  std::fflush(stdout);
  const auto r = app.listen(w.port);
  if (!r) println("port {}: {}", w.port, r.error().message());
  return r ? 0 : 1;
}

/// Pictures from another process, which has compressed them already.
int relay(const Wishes &w) {
  auto shared = video::SharedLive::open(w.from, {.most_mbps = w.most_mbps});
  if (!shared) {
    println("from={}: {}", w.from, shared.error().message());
    return 1;
  }
  Dispatcher d(1);
  d.spawn([](video::SharedLive &in) -> Task<void> {
    if (const auto r = co_await in.run(); !r) println("the profiles are not those from before: {}", r.error().message());
  }(*shared));
  Thread work([&d] { d.run(); });
  const int result = serve(shared->live(), w);
  shared->live().close();
  shared->stop();
  d.stop();
  work.join();
  println("{} pieces lost", shared->lost());
  return result;
}

int main(int argc, char **argv) {
#ifdef WITH_FFMPEG
  video::use_ffmpeg(); // more codecs, and rtsp://
#endif
  Wishes w;
  if (!understand(std::span(argv, static_cast<size_t>(argc)).subspan(1), w)) {
    println("media_server_example [SOURCE] [port=8080] [everybody] [most_mbps=N] [share=NAME] [\"name=... codec=... height=...\"]...\n"
            "media_server_example from=NAME [port=8080] [everybody] [most_mbps=N]");
    return 2;
  }
  if (!w.from.empty()) return relay(w);

  const bool comes_back = w.source.starts_with("camera:") || w.source.starts_with("/dev/") || w.source.find("://") != std::string::npos;
  const auto open = [&] { return video::open(w.source, {.width = 1280, .height = 720, .fps = 30, .loop = true}); };
  auto source = video::reconnecting(open, {.attempts = comes_back ? 0 : 1, .at_end = comes_back});
  if (!source) {
    println("{}: {}", w.source, source.error().message());
    return 1;
  }
  if (w.profiles.empty()) w.profiles = video::usual_profiles();
  for (const auto &p : w.profiles) {
    const bool can = video::make_encoder(p.codec, {.name = p.encoder}).has_value();
    println("{:>8}: {} {} lines, {:.0f} fps{}", p.name, video::name_of(p.codec), p.height, p.fps, can ? "" : "  THERE IS NO ENCODER FOR IT HERE");
    if (!can) return 1;
  }

  OffloadPool threads(std::min<std::size_t>(w.profiles.size(), 4));
  video::Live live(w.profiles, {.most_mbps = w.most_mbps});
  video::LiveEncoder encoder(live, threads);
  std::optional<video::SharedLiveOutput> shared;
  Dispatcher d(1);
  if (!w.share.empty()) {
    auto out = video::SharedLiveOutput::create(w.share, live);
    if (!out) {
      println("share={}: {}", w.share, out.error().message());
      return 1;
    }
    d.spawn(shared.emplace(std::move(*out)).run());
  }

  // Your own stages go before the encoder: filters, what a neural network has seen, drawings.
  auto pipeline = pipeline_builder<Frame>()
                      .with_source(video::from(*source), 2)
                      .add([&](Frame f) { return encoder(std::move(f)); }, {.channel_cap = 2})
                      .build();
  d.spawn([](auto &all) -> Task<void> {
    while (co_await all.output()->recv()) {}
  }(pipeline));
  if (const auto r = pipeline.start(d); !r) {
    println("{}: {}", w.source, r.error().message());
    return 1;
  }
  Thread work([&d] { d.run(); });
  const int result = serve(live, w);

  live.close();
  if (shared) shared->stop();
  (*source)->stop();
  d.stop();
  work.join();
  println("{} pictures taken", (*source)->stats().frames);
  if (const auto e = encoder.error()) println("the last trouble with an encoder: {}", e.message());
  return result;
}
