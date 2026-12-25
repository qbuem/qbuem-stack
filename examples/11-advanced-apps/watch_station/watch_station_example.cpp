/**
 * @file watch_station_example.cpp
 * @brief The whole way of a picture: camera, neural network, decision, drawing, live pictures for browsers, recordings.
 *
 *     ┌ StaticPipeline ────┐                                        ┌ DynamicPipeline ─────────┐   ┌► browsers (LiveEncoder)
 *     │ camera ► prepare   ├─► network beside it, the latest answer ─►│ judge ► draw ► publish   ├───┤
 *     │ (small, motion)    │   or, with `exact`, PipelineGraph:     │ (each can be switched or │   └► MP4 files around what
 *     └────────────────────┘   ┌► look (GPU) ─┐                     │  replaced while it runs) │      judge() found (Recorder)
 *                              split          gather ───────────────►└──────────────────────────┘
 *                              └► watch ──────┘
 *
 * Two ways to bring a slow network and fast pictures together:
 *
 * - Beside: no picture waits. What is drawn is the latest answer, so it may belong to one or two pictures before.
 * - `exact`: each picture waits for its own answer. Several are on their way at once, so none is left out, but all come later.
 *
 *     watch_station_example                       a test picture; open http://127.0.0.1:8080/live/
 *     watch_station_example camera:               a camera; the network looks for the brightest thing
 *     watch_station_example exact record=/tmp/rec
 *
 * While it runs:
 *
 *     curl -X PUT -d 0 http://127.0.0.1:8080/video/controls/station.draw         the picture as it was taken
 *     curl -X PUT -d 1 http://127.0.0.1:8080/video/controls/recorder.trigger     keep the last seconds, and the next
 *     curl http://127.0.0.1:8080/live/profiles
 *
 * judge() is the place for rules of your own.
 */

#include <qbuem/accel/engine.hpp>
#include <qbuem/compat/print.hpp>
#include <qbuem/core/awaiters.hpp>
#include <qbuem/core/dispatcher.hpp>
#include <qbuem/core/offload_pool.hpp>
#include <qbuem/pipeline/dynamic_pipeline.hpp>
#include <qbuem/pipeline/join.hpp>
#include <qbuem/pipeline/pipeline_graph.hpp>
#include <qbuem/pipeline/static_pipeline.hpp>
#include <qbuem/pipeline/task_group.hpp>
#include <qbuem/video/filter.hpp>
#include <qbuem/video/live.hpp>
#include <qbuem/video/record.hpp>
#include <qbuem/video/source.hpp>
#include <qbuem/video/testing.hpp>
#include <qbuem/video/web.hpp>
#include <qbuem/video/web_live.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <format>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

using namespace qbuem;
using namespace std::chrono_literals;
using std::println;
using video::Frame;
using Clock = Frame::Clock;

// ─── What goes through the pipelines ──────────────────────────────────────────

/// What the network has found, in shares of the picture from 0 to 1.
struct Found {
  bool any = false;
  double x = 0;
  double y = 0;
  uint64_t in = 0; ///< The number of the picture where it was.
};

/// A picture and all that is known about it. Cheap to copy: the pixels are shared.
struct Scene {
  Frame frame;
  std::shared_ptr<const std::vector<float>> small{}; ///< For the network.
  double moving = 0;                                 ///< Share of the picture that has changed.
  std::optional<Found> found{};
  bool alarm = false;
};

// ─── The network ──────────────────────────────────────────────────────────────

constexpr uint32_t kWidth = 32;
constexpr uint32_t kHeight = 18;

/// Finds what is bright. The weights are made by hand, so that the right answer is known; for a real one there is
/// accel::Device::load_file(). Gives the brightness above a limit, and that times the column and the row.
accel::Network network() {
  constexpr std::size_t n = std::size_t{kWidth} * kHeight;
  accel::Layer bright{.outputs = n, .weights = std::vector<float>(n * n), .bias = std::vector<float>(n, -0.72F), .relu = true};
  accel::Layer sums{.outputs = 3, .weights = std::vector<float>(3 * n)};
  for (std::size_t i = 0; i < n; ++i) {
    bright.weights[i * n + i] = 1;
    sums.weights[i] = 1;
    sums.weights[n + i] = (static_cast<float>(i % kWidth) + 0.5F) / kWidth;
    sums.weights[2 * n + i] = (static_cast<float>(i / kWidth) + 0.5F) / kHeight;
  }
  accel::Network net{.inputs = n};
  net.layers.push_back(std::move(bright));
  net.layers.push_back(std::move(sums));
  return net;
}

/// Waits for the device, not for a CPU.
Task<Result<Found>> ask(accel::Engine &engine, std::shared_ptr<const std::vector<float>> small, uint64_t number) {
  auto context = engine.try_acquire();
  if (!context) co_return unexpected(std::make_error_code(std::errc::resource_unavailable_try_again));
  std::ranges::copy(*small, context->input<float>().begin());
  if (auto r = co_await context->run(); !r) co_return unexpected(r.error());
  const auto out = context->output<float>();
  if (out[0] < 0.2F) co_return Found{.in = number};
  co_return Found{.any = true, .x = out[1] / out[0], .y = out[2] / out[0], .in = number};
}

// ─── The stages ───────────────────────────────────────────────────────────────

/// All that needs a CPU for long is in a thread of its own. One picture at a time.
class Prepare {
public:
  explicit Prepare(OffloadPool &threads) : threads_(threads) {}
  Task<Result<Scene>> operator()(Frame f) {
    co_return co_await threads_.run([this, f = std::move(f)]() mutable -> Result<Scene> {
      auto small = std::make_shared<std::vector<float>>(tensor_.size());
      if (const auto r = tensor_(f, *small); !r) return unexpected(r.error());
      const auto m = motion_(f);
      return Scene{.frame = std::move(f), .small = std::move(small), .moving = m ? m->share : 0};
    });
  }

private:
  OffloadPool &threads_;
  video::ToTensor tensor_{{.width = kWidth, .height = kHeight, .gray = true}};
  video::Motion motion_;
};

/// Rules of your own go in here. This one: something bright has come into the left part of the picture.
class Judge {
public:
  explicit Judge(video::Recorder *recorder) : recorder_(recorder) {}
  Scene operator()(Scene s) {
    const bool there = s.found && s.found->any && s.found->x < 0.25;
    if (there && !before_ && recorder_ != nullptr) recorder_->trigger("something on the left");
    before_ = there;
    s.alarm = there;
    return s;
  }

private:
  video::Recorder *recorder_;
  bool before_ = false;
};

Scene draw(Scene s) {
  if (!s.found || !s.found->any || !s.frame) return s;
  const auto side = std::max(s.frame.height() / 6, 8U);
  const auto at = [&](double share, uint32_t size) { return static_cast<uint32_t>(std::max(0.0, share * size - side / 2.0)); };
  const video::Rect box{.x = at(s.found->x, s.frame.width()), .y = at(s.found->y, s.frame.height()), .width = side, .height = side};
  const std::array<uint8_t, 3> colour = s.alarm ? std::array<uint8_t, 3>{255, 40, 40} : std::array<uint8_t, 3>{40, 220, 90};
  const uint32_t size = std::max(1U, s.frame.height() / 240);
  // Nobody else has this picture. If somebody had, these would refuse, and it would be shown without.
  (void)video::draw_rect(s.frame, box, colour, size * 2);
  (void)video::draw_text(s.frame, box.x, box.y + side, s.alarm ? "LEFT" : "ok", {.size = size, .rgb = colour});
  (void)video::draw_text(s.frame, 0, 0, std::format("{}  moving {:.0f}%", s.frame.number, s.moving * 100), {.size = size});
  return s;
}

/// How it went. The test picture says where its square is, so that the answers can be checked.
struct Results {
  bool check = false;
  std::vector<double> ms; ///< From the camera until all is done.
  uint64_t answers = 0;
  uint64_t wrong = 0;
  uint64_t behind = 0; ///< Pictures between the answer and the picture, all together.
  uint64_t last = 0;
  uint64_t out_of_order = 0;

  void operator()(const Scene &s) {
    if (ms.size() < 1'000'000) ms.push_back(std::chrono::duration<double, std::milli>(Clock::now() - s.frame.taken).count());
    out_of_order += !ms.empty() && s.frame.number < last ? 1 : 0;
    last = s.frame.number;
    if (!s.found) return;
    ++answers;
    behind += s.frame.number - s.found->in;
    if (!check) return;
    const auto r = video::pattern_square(s.frame.format(), s.found->in);
    const double x = (r.x + r.width / 2.0) / s.frame.width();
    const double y = (r.y + r.height / 2.0) / s.frame.height();
    wrong += s.found->any && std::abs(x - s.found->x) < 0.04 && std::abs(y - s.found->y) < 0.06 ? 0 : 1;
  }
};

// ─── Two ways to the answer ───────────────────────────────────────────────────

using Fixed = StaticPipeline<Frame, Scene>;
using Changing = DynamicPipeline<Scene>;

Task<void> beside(Fixed &camera, Changing &rest, accel::Engine &engine) {
  struct Question { // without the picture itself, so that draw() may change that
    std::shared_ptr<const std::vector<float>> small;
    uint64_t number;
  };
  Beside<Question, Found> looking([&](Question q) { return ask(engine, std::move(q.small), q.number); });
  while (auto item = co_await camera.output()->recv()) {
    Scene s = std::move(item->value);
    looking.offer({.small = s.small, .number = s.frame.number});
    if (const auto seen = looking.latest(500ms)) s.found = seen->value;
    if (!co_await rest.push(std::move(s))) break;
  }
  while (looking.busy()) co_await sleep(1ms);
}

Task<Result<void>> pass_on(PipelineGraph<Scene> &from, Changing &to) {
  while (auto item = co_await from.output()->recv())
    if (auto r = co_await to.push(std::move(item->value)); !r) co_return r;
  co_return Result<void>{};
}

Task<void> exact(Fixed &camera, Changing &rest, accel::Engine &engine, Dispatcher &d) {
  auto gather = make_gather<Scene>(2, [](const Scene &s) { return s.frame.number; },
                                   [](Scene &all, Scene &&part) { // NOLINT(cppcoreguidelines-rvalue-reference-param-not-moved): some of it
                                     if (part.found) all.found = part.found;
                                     all.moving = std::max(all.moving, part.moving);
                                   });
  PipelineGraph<Scene> graph(4); // few wait, so that no picture gets old
  graph.node("split", [](Scene s) { return s; })
      .node("look", [&](Scene s) -> Task<Result<Scene>> {
            const auto found = co_await ask(engine, s.small, s.frame.number);
            if (found) s.found = *found; // otherwise the picture goes on without
            s.moving = 0;
            co_return s;
          })
      .node("watch", [](Scene s) { return s; }) // whatever else there is to do with the same picture
      .node("gather", std::ref(gather))
      .edge("split", "look")
      .edge("split", "watch")
      .edge("look", "gather")
      .edge("watch", "gather")
      .source("split")
      .sink("gather");
  if (!graph.start(d)) co_return;
  TaskGroup end;
  end.spawn(pass_on(graph, rest));
  while (auto item = co_await camera.output()->recv())
    if (!co_await graph.push(std::move(item->value))) break;
  co_await graph.drain();
  if (const auto r = co_await end.join(); !r) println("{}", r.error().message());
}

std::atomic<bool> loop_over{false}; ///< Everything may end.

// ─── All of it ────────────────────────────────────────────────────────────────

struct Wishes {
  std::string source = "pattern:";
  std::string record;
  bool exact = false;
};

int main(int argc, char **argv) {
  Wishes w;
  for (const std::string_view a : std::span(argv, static_cast<std::size_t>(argc)).subspan(1)) {
    if (a == "exact") w.exact = true;
    else if (a.starts_with("record=")) w.record = a.substr(7);
    else if (a.starts_with("-")) {
      println("watch_station_example [SOURCE] [exact] [record=DIRECTORY]");
      return 2;
    } else w.source = a;
  }
  if (w.record.empty()) w.record = "recordings";

  auto source = video::open(w.source, {.width = 1280, .height = 720, .fps = 30, .loop = true});
  if (!source) {
    println("{}: {}", w.source, source.error().message());
    return 1;
  }
  const auto model = [] { // the GPU if there is one
    auto device = accel::find(accel::Kind::Gpu);
    if (!device) device = accel::find(accel::Kind::Cpu);
    return device->load(network());
  }();
  const auto engine = model ? accel::Engine::make(*model, {.contexts = 4, .deadline = 100ms}) : unexpected(model.error());
  if (!engine) {
    println("no engine: {}", engine.error().message());
    return 1;
  }
  println("the network is computed by: {}", (*engine)->model()->placement());

  // The first is for recordings only: nobody can ask for it, and no limit for the network makes it worse.
  auto profiles = video::usual_profiles();
  video::Profile keep = profiles[0];
  keep.name = "keep";
  keep.height = 720;
  keep.kbps = 4000;
  keep.most_viewers = 0;
  const bool can_record = keep.codec != video::Codec::Jpeg;
  profiles.push_back(keep);

  OffloadPool threads(4);
  video::Live live(profiles);
  video::LiveEncoder encoder(live, threads);
  video::Recorder recorder(live, threads, {.directory = w.record, .profile = "keep", .before = 3s, .after = 2s, .most_bytes = 1'000'000'000,
                                           .on_file = [](const video::Recording &r) {
                                             println("{}: {:.1f} s, {} pictures, {} KB ({})", r.path, static_cast<double>(r.length.count()) / 1e6, r.pictures, r.bytes / 1000, r.why);
                                             std::fflush(stdout);
                                           }});

  Results results{.check = w.source == "pattern:"};
  Prepare prepare(threads);
  auto camera = pipeline_builder<Frame>().with_source(video::from(*source), 2).add([&](Frame f) { return prepare(std::move(f)); }, {.channel_cap = 2}).build();
  Changing rest({.default_channel_cap = 4, .default_workers = 1});
  rest.add_stage("judge", Judge(&recorder));
  rest.add_stage("draw", draw);
  rest.add_stage("publish", [&](Scene s) {
    encoder(s.frame);
    results(s);
    return s;
  });

  Dispatcher d(1);
  d.spawn([](Changing &p) -> Task<void> {
    while (co_await p.output()->recv()) {}
  }(rest));
  d.spawn([](Fixed &in, Changing &out, accel::Engine &e, video::Recorder &r, bool one_by_one, Dispatcher &loop) -> Task<void> {
    if (one_by_one) co_await exact(in, out, e, loop);
    else co_await beside(in, out, e);
    co_await out.drain();
    r.stop();
  }(camera, rest, **engine, recorder, w.exact, d));
  d.spawn([](video::Recorder &r, Dispatcher &loop) -> Task<void> { // ends last
    if (const auto e = co_await r.run(); !e) println("no recordings: {}", e.error().message());
    while (!loop_over.load()) co_await sleep(5ms);
    loop.stop();
  }(recorder, d));
  rest.start(d);
  if (const auto r = camera.start(d); !r) {
    println("{}: {}", w.source, r.error().message());
    return 1;
  }
  Thread work([&d] { d.run(); });

  std::atomic<double> drawing{1};
  video::ControlSet station;
  station.add({.name = "draw", .kind = video::Control::Kind::Toggle, .preset = 1}, [&] { return Result<double>(drawing.load()); },
              [&](double on) -> Result<void> {
                drawing = on;
                rest.set_enabled("draw", on != 0);
                return {};
              });
  video::Panel panel;
  panel.add("live", live.controls());
  panel.add("recorder", recorder.controls());
  panel.add("station", station);
  if (auto &c = (*source)->controls(); !c.list().empty()) panel.add("camera", c);
  App app(2);
  app.use([](const Request &req, Response &res) { // a camera is nobody else's business
    const std::string_view from = req.remote_addr();
    if (from == "127.0.0.1" || from == "::1" || from == "::ffff:127.0.0.1") return true;
    res.status(403).body("only from this machine\n");
    return false;
  });
  video::serve(app, "/video", panel);
  video::serve_live(app, "/live", live);
  println("http://127.0.0.1:8080/live/ until Ctrl-C");
  std::fflush(stdout);
  const auto served = app.listen(8080);
  if (!served) println("port 8080: {}", served.error().message());

  (*source)->stop(); // then one after the other ends, and nothing gets lost on the way
  loop_over = true;
  work.join();
  live.close();

  auto &ms = results.ms;
  std::ranges::sort(ms);
  if (!ms.empty()) println("{} pictures, from the camera until they are given to the encoders: p50 {:.1f} ms, p99 {:.1f} ms", ms.size(), ms[ms.size() / 2], ms[ms.size() * 99 / 100]);
  println("{} with an answer, which was {:.2f} pictures old in the mean; {} wrong, {} out of order", results.answers,
          static_cast<double>(results.behind) / static_cast<double>(std::max<uint64_t>(results.answers, 1)), results.wrong, results.out_of_order);
  const auto n = recorder.numbers();
  println("{} recordings, {} pictures lost", n.files, n.lost);
  if (const auto e = recorder.error()) println("the last trouble with a recording: {}", e.message());
  if (const auto e = encoder.error()) println("the last trouble with an encoder: {}", e.message());
  const bool ok = served && !ms.empty() && results.answers * 10 >= ms.size() * 9 && results.wrong == 0 && results.out_of_order == 0 && n.lost == 0 &&
                  (!can_record || !recorder.error());
  println("{}", ok ? "all is well" : "SOMETHING IS WRONG");
  return ok ? 0 : 1;
}
