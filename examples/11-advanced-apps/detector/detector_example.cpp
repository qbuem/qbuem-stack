/**
 * @file detector_example.cpp
 * @brief What is in the pictures: any detector or classifier from a file, on the fastest device for it, in a pipeline.
 *
 *     source ► detect (several at once, in order) ► draw ► what was seen, and the last picture as a file
 *
 *     detector_example yolov8n.onnx dog.jpg                 one picture
 *     detector_example YOLOv3Tiny.mlmodel camera:           until Ctrl-C
 *     detector_example yolox_nano.onnx street.mjpeg yolox   YOLOX wants its colours in another way than the others
 *     detector_example MobileNetV2.mlmodel dog.jpg stretch npu frames=100 out=/tmp/seen.jpg
 *
 * `.onnx` needs a build with -DQBUEM_ONNX=ON. Where models are to be had is in docs/guide/09-accelerators.md.
 */

#include <qbuem/accel/accel.hpp>
#include <qbuem/accel/engine.hpp>
#include <qbuem/compat/print.hpp>
#include <qbuem/core/dispatcher.hpp>
#include <qbuem/core/offload_pool.hpp>
#include <qbuem/pipeline/static_pipeline.hpp>
#include <qbuem/video/detect.hpp>
#include <qbuem/video/source.hpp>
#include <qbuem/video/stream.hpp>
#ifdef WITH_ONNX
#include <qbuem/accel/onnx.hpp>
#endif

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <format>
#include <fstream>
#include <map>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

using namespace qbuem;
using namespace std::chrono_literals;
using std::println;
using video::Frame;
using Clock = Frame::Clock;

struct Wishes {
  std::string model;
  std::string source = "pattern:";
  std::string out;
  std::string device; ///< Empty: whichever is the fastest.
  uint64_t frames = 0;
  std::map<std::string, std::vector<std::size_t>> shapes{}; ///< For models that take any size.
  video::DetectorOptions how{};
};

struct Seen {
  Frame frame;
  std::vector<video::Thing> things{};
};

/// The model on the device that is asked for, or on the one that computes it in the shortest time.
std::shared_ptr<accel::Model> load(const Wishes &w) {
  accel::FileOptions options{.cache = (std::filesystem::temp_directory_path() / "qbuem_models").string()};
  options.shapes = w.shapes;
  if (w.device.empty()) {
    const auto all = accel::measure(w.model, accel::devices(), 10ms, 20, options);
    for (const auto &m : all) println("{:<22} {:7.2f} ms   {}", m.device->name(), std::chrono::duration<double, std::milli>(m.typical).count(), m.model->placement());
    if (!all.empty()) return all.front().model;
  }
  const auto kind = w.device == "npu" ? accel::Kind::Npu : w.device == "gpu" ? accel::Kind::Gpu : accel::Kind::Cpu;
  const auto device = accel::find(kind);
  std::string why = "there is no such device";
  options.why = &why;
  auto model = device ? device->load_file(w.model, options) : unexpected(std::make_error_code(std::errc::no_such_device));
  if (model) return *model;
  println("{}: {} ({})", w.model, model.error().message(), why);
  return nullptr;
}

void write(const std::string &path, const Frame &frame) {
  std::vector<uint8_t> jpeg;
  if (const auto r = video::encode_jpeg(frame, 90, jpeg); !r) return println("no picture: {}", r.error().message());
  std::ofstream(path, std::ios::binary).write(reinterpret_cast<const char *>(jpeg.data()), static_cast<std::streamsize>(jpeg.size()));
  println("the last picture is in {}", path);
}

int main(int argc, char **argv) {
#ifdef WITH_ONNX
  if (const auto r = accel::use_onnx(); !r) println("no .onnx: {}", r.error().message()); // before there are threads
#endif
  Wishes w;
  for (const std::string_view a : std::span(argv, static_cast<std::size_t>(argc)).subspan(1)) {
    if (a == "cpu" || a == "gpu" || a == "npu") w.device = a;
    else if (a == "stretch") w.how.keep_shape = false;
    else if (a == "yolox") {
      w.how.bgr = true;
      w.how.deviation = {1 / 255.F, 1 / 255.F, 1 / 255.F};
    } else if (a.starts_with("frames=")) std::from_chars(a.data() + 7, a.data() + a.size(), w.frames);
    else if (a.starts_with("size=")) { // size=NAME:1,3,640,640
      const auto colon = a.rfind(':');
      if (colon == std::string_view::npos) continue;
      auto &shape = w.shapes[std::string(a.substr(5, colon - 5))];
      const char *at = a.data() + colon;
      while (at != a.data() + a.size()) {
        std::size_t n = 0;
        at = std::from_chars(at + 1, a.data() + a.size(), n).ptr;
        shape.push_back(n);
        if (at != a.data() + a.size() && *at != ',') break;
      }
    } else if (a.starts_with("out=")) w.out = a.substr(4);
    else if (w.model.empty()) w.model = a;
    else w.source = a;
  }
  if (w.model.empty()) {
    println("detector_example MODEL [SOURCE] [cpu|gpu|npu] [stretch] [yolox] [size=INPUT:1,3,640,640] [frames=N] [out=FILE.jpg]");
    return 0;
  }

  const auto model = load(w);
  if (!model) return 1;
  OffloadPool threads(3);
  auto engine = accel::Engine::make(model, {.contexts = 2});
  auto detector = engine ? video::Detector::make(*engine, threads, w.how) : unexpected(engine.error());
  if (!detector) {
    println("this is no detector that can be used here: {}", detector.error().message());
    return 1;
  }
  const auto source = video::open(w.source, {.width = 1280, .height = 720, .fps = 30});
  if (!source) {
    println("{}: {}", w.source, source.error().message());
    return 1;
  }

  Dispatcher d(1);
  int failed = 0;
  std::vector<double> ms;
  Seen last;
  auto pipeline = pipeline_builder<Frame>()
                      .with_source(video::from(*source), 2)
                      .add([&](Frame f) -> Task<Result<Seen>> {
                        auto things = co_await (*detector)(f);
                        if (!things) co_return unexpected(things.error());
                        co_return Seen{.frame = std::move(f), .things = std::move(*things)};
                      }, {.channel_cap = 2})
                      .add([&](Seen s) {
                        ms.push_back(std::chrono::duration<double, std::milli>(Clock::now() - s.frame.taken).count());
                        std::string text;
                        for (const auto &t : s.things) text += std::format("  {} {:.2f} at {},{} {}x{}", t.name.empty() ? std::to_string(t.label) : std::string(t.name), t.score, t.where.x, t.where.y, t.where.width, t.where.height);
                        println("{}:{}", s.frame.number, text.empty() ? "  nothing" : text);
                        if (!video::draw_things(s.frame, s.things)) ++failed;
                        last = s;
                        if (w.frames != 0 && ms.size() >= w.frames) (*source)->stop();
                        return s;
                      })
                      .build();
  d.spawn([](decltype(pipeline) &p, Dispatcher &loop) -> Task<void> {
    while (co_await p.output()->recv()) {}
    loop.stop();
  }(pipeline, d));
  if (const auto r = pipeline.start(d); !r) {
    println("{}: {}", w.source, r.error().message());
    return 1;
  }
  d.run();

  if (ms.empty()) return 1;
  std::ranges::sort(ms);
  println("{} pictures, from the camera until it is known what they show: p50 {:.1f} ms, p99 {:.1f} ms; {} could not be drawn on", ms.size(), ms[ms.size() / 2], ms[ms.size() * 99 / 100], failed);
  if (!w.out.empty()) write(w.out, last.frame);
  return failed == 0 ? 0 : 1;
}
