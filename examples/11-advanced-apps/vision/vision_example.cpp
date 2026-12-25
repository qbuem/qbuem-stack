/**
 * @file vision_example.cpp
 * @brief Camera, neural network and display in three processes. What a frame weighs is never copied.
 *
 *     camera process          inference process (this one)                                    display process
 *     ┌────────────┐ "frames" ┌────────────────────────────────────────────────────┐ "results" ┌───────────┐
 *     │ writes into├─────────►│          ┌► quarter ┐                               ├──────────►│ prints,   │
 *     │ a free slot│ (number) │ infer ───┤          ├► join ─► describe ─┬► publish │  (text)   │ checks    │
 *     │            │◄─────────┤ GPU/CPU  └► place ──┘                    └► alarm   │           │           │
 *     └────────────┘  "free"  └────────────────────────────────────────────────────┘           └───────────┘
 *            └────── SHMSegment: the pixels of kSlots frames ──────┘
 *
 * | What | with |
 * |------|------|
 * | pixels, for camera and GPU alike | `SHMSegment`, one slot of whole pages for each frame |
 * | which slot is full, or free again | `SHMChannel` of small messages. If no slot is free the camera waits |
 * | what belongs to a frame on its way | `GenerationPool`; the graph passes on handles of 8 bytes |
 * | text while it is put together | an `Arena` for each slot, reused without giving memory back |
 * | several outputs, apart and together again | `PipelineGraph` with a join, and an edge with a condition |
 * | the network, on CPU, GPU or NPU | `accel::Job`, one for each slot: it computes where the pixels are |
 *
 * A frame is a dark, noisy picture with one bright square. The network says in which quarter of the picture
 * and in which cell it is. The display knows where the camera has put it, and counts wrong answers.
 *
 * With a real network network() goes, for `accel::Device::load_file()`. With a real camera its driver writes into the slot.
 * For a limit of time, or models that change while it runs, see ../perception.
 *
 *     vision_example [cpu|gpu] [busy]
 *
 * Without `cpu` or `gpu` it tries all there are and takes the fastest one. For a network as small as this that is the CPU.
 * With `busy` the threads do not sleep: much faster, and it keeps three or four CPUs busy.
 *
 * From the camera to the display, all of it, on an M1 Pro with 500 frames a second (p50 / p99, the middle one of three
 * runs; the p99 without `busy` changes much from run to run):
 *
 * |     | threads that sleep | `busy` |
 * |-----|--------------------|--------|
 * | CPU | 74 / 1461 us       | 10 / 150 us |
 * | GPU | 626 / 2345 us      | 315 / 996 us |
 */

#include <qbuem/accel/accel.hpp>
#include <qbuem/buf/generation_pool.hpp>
#include <qbuem/compat/print.hpp>
#include <qbuem/core/arena.hpp>
#include <qbuem/core/awaiters.hpp>
#include <qbuem/core/dispatcher.hpp>
#include <qbuem/pipeline/pipeline_graph.hpp>
#include <qbuem/shm/shm_channel.hpp>
#include <qbuem/shm/shm_segment.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <format>
#include <memory>
#include <optional>
#include <random>
#include <span>
#include <string>
#include <string_view>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

using namespace qbuem;
using namespace std::chrono_literals;
using std::println;
using Clock = std::chrono::steady_clock; // the same for all processes of a machine

constexpr uint32_t kFrames = 500;
constexpr uint32_t kSlots = 8;
constexpr auto kPeriod = 2ms;
constexpr size_t kAtOnce = 3; ///< Frames that the GPU has to do at the same time.

struct Options {
  bool cpu = false;
  bool gpu = false;
  bool busy = false;
};
/// Longer than the pause between two frames, so that a thread that waits for one does not go to sleep.
void prepare(Dispatcher &d, const Options &o) {
  if (o.busy) d.set_busy_poll(5 * kPeriod);
}

// ─── The network ──────────────────────────────────────────────────────────────

constexpr size_t kWidth = 32; ///< Pixels, one float each. The height too.
constexpr size_t kPixels = kWidth * kWidth;
constexpr size_t kCells = 8; ///< The hidden layer: 8 x 8 cells of 4 x 4 pixels.
constexpr size_t kQuarters = 4;
constexpr size_t kPlace = 3; ///< Brightness, and it times x and times y.
constexpr size_t kOutputs = kQuarters + kPlace;

/// The weights are made by hand, so that the right answer is known; one would load them otherwise.
accel::Network network() {
  constexpr size_t kHidden = kCells * kCells;
  accel::Layer cells{.outputs = kHidden, .weights = std::vector<float>(kHidden * kPixels), .bias = std::vector<float>(kHidden, -0.1F), .relu = true};
  for (size_t p = 0; p < kPixels; ++p) cells.weights[(p / kWidth / 4 * kCells + p % kWidth / 4) * kPixels + p] = 1.F / 16;
  accel::Layer last{.outputs = kOutputs, .weights = std::vector<float>(kOutputs * kHidden)};
  for (size_t h = 0; h < kHidden; ++h) {
    const size_t x = h % kCells;
    const size_t y = h / kCells;
    last.weights[(y / 4 * 2 + x / 4) * kHidden + h] = 1;
    last.weights[kQuarters * kHidden + h] = 1;
    last.weights[(kQuarters + 1) * kHidden + h] = static_cast<float>(x);
    last.weights[(kQuarters + 2) * kHidden + h] = static_cast<float>(y);
  }
  return {.inputs = kPixels, .layers = {std::move(cells), std::move(last)}};
}

// ─── What the processes tell each other ───────────────────────────────────────

struct FrameReady {
  uint32_t number;
  uint32_t slot;
  Clock::time_point taken;
};
struct Report {
  uint32_t number;
  uint32_t size;
  Clock::time_point taken;
  std::array<char, 176> text; ///< JSON
};
using Frames = shm::SHMChannel<FrameReady>;
using Free = shm::SHMChannel<uint32_t>;
using Reports = shm::SHMChannel<Report>;

/// Of this run, so that two can go on side by side. Names have to be short on macOS.
struct Names {
  std::string id = std::to_string(::getpid());
  std::string pixels = "vis.px." + id;
  std::string frames = "vis.fr." + id;
  std::string free = "vis.fe." + id;
  std::string reports = "vis.rp." + id;

  void unlink() const {
    (void)shm::SHMSegment::unlink(pixels);
    (void)Frames::unlink(frames);
    (void)Free::unlink(free);
    (void)Reports::unlink(reports);
  }
};

size_t stride() {
  const auto page = static_cast<size_t>(::getpagesize());
  return (kPixels * sizeof(float) + page - 1) / page * page;
}

struct Cell {
  uint32_t x;
  uint32_t y;
};
/// Where the square of a frame is. It has 2 x 2 cells and is always in one quarter.
Cell cell_of(uint32_t number) {
  const uint32_t h = number * 2654435761U >> 16U;
  constexpr std::array<uint32_t, 6> kPlaces{0, 1, 2, 4, 5, 6};
  return {kPlaces[h % 6], kPlaces[h / 6 % 6]};
}

// ─── The camera ───────────────────────────────────────────────────────────────

Task<void> film(Frames &frames, Free &free, std::byte *pixels, Dispatcher &d) {
  std::minstd_rand random(1);
  auto next = Clock::now();
  for (uint32_t number = 0; number < kFrames; ++number) {
    uint32_t slot = 0;
    if (auto s = co_await free.recv()) slot = **s;
    else break; // the others have ended

    auto *p = reinterpret_cast<float *>(pixels + slot * stride());
    const Cell c = cell_of(number);
    for (size_t i = 0; i < kPixels; ++i) {
      const size_t x = i % kWidth / 4;
      const size_t y = i / kWidth / 4;
      const bool bright = x - c.x < 2 && y - c.y < 2;
      p[i] = (bright ? 0.9F : 0.F) + static_cast<float>(random() % 100) * 0.0005F;
    }
    if (!co_await frames.send({number, slot, Clock::now()})) break;
    next += kPeriod;
    if (const auto wait = next - Clock::now(); wait > 0ns) co_await sleep(wait);
  }
  frames.close();
  d.stop();
}

int camera(const Names &names, const Options &options) {
  Dispatcher d(1);
  prepare(d, options);
  const auto frames = Frames::open(names.frames);
  const auto free = Free::open(names.free);
  const auto pixels = shm::SHMSegment::open(names.pixels);
  if (!frames || !free || !pixels) return 1;
  d.spawn(film(**frames, **free, static_cast<std::byte *>(pixels->base()), d));
  d.run();
  return 0;
}

// ─── The display ──────────────────────────────────────────────────────────────

Task<void> show(Reports &reports, bool &ok, Dispatcher &d) {
  std::vector<int> seen(kFrames);
  std::vector<double> latency;
  latency.reserve(kFrames);
  int wrong = 0;
  while (auto r = co_await reports.recv()) { // read where it is, in shared memory
    const Report &report = **r;
    latency.push_back(std::chrono::duration<double, std::micro>(Clock::now() - report.taken).count());
    const std::string_view text(report.text.data(), report.size);
    if (report.number < kFrames) ++seen[report.number];
    const Cell c = cell_of(report.number);
    const auto expected = std::format(R"("quarter":{},"x":{:.1f},"y":{:.1f})", c.y / 4 * 2 + c.x / 4,
                                      static_cast<float>(c.x) + 0.5F, static_cast<float>(c.y) + 0.5F);
    if (!text.contains(expected)) ++wrong;
    if (report.number % 100 == 0) println("{}", text);
  }
  const auto once = std::ranges::count(seen, 1);
  ok = once == kFrames && latency.size() == kFrames && wrong == 0;
  println("{} of {} frames came exactly once, {} wrong", once, kFrames, wrong);
  if (!latency.empty()) {
    std::ranges::sort(latency);
    println("from the camera to the display: p50 {:.0f} us, p99 {:.0f} us", latency[latency.size() / 2],
            latency[latency.size() * 99 / 100]);
  }
  d.stop();
}

int display(const Names &names, const Options &options) {
  Dispatcher d(1);
  prepare(d, options);
  const auto reports = Reports::open(names.reports);
  if (!reports) return 1;
  bool ok = false;
  d.spawn(show(**reports, ok, d));
  d.run();
  std::fflush(stdout);
  return ok ? 0 : 1;
}

// ─── The inference ────────────────────────────────────────────────────────────

struct Frame {
  FrameReady info;
  // Written by one node each, and read after join().
  uint32_t quarter = 0;
  float x = 0;
  float y = 0;
  int parts = 0;
  bool complete = false;
  std::string_view text{}; ///< In the arena of the slot.
  std::atomic<int> users{1};
};
using Handle = GenerationHandle;

class Inference {
public:
  Inference(const accel::Measured &on, std::byte *pixels, Frames &frames, Free &free, Reports &reports)
      : device_(on.device->name()), frames_(frames), free_(free), reports_(reports) {
    for (uint32_t i = 0; i < kSlots && on.model; ++i) {
      arenas_.emplace_back(1024);
      const auto &answer = answers_.emplace_back(kOutputs * sizeof(float));
      auto job = on.model->bind({pixels + i * stride(), kPixels * sizeof(float)}, answer.bytes().first(kOutputs * sizeof(float)));
      if (job) jobs_.push_back(std::move(*job));
    }

    graph_.node("infer", [this](Handle h) { return infer(h); }, kAtOnce)
        .node("quarter", [this](Handle h) { return quarter(h); })
        .node("place", [this](Handle h) { return place(h); })
        .node("join", [this](Handle h) { return join(h); }) // one worker: it needs no lock
        .node("describe", [this](Handle h) { return describe(h); })
        .node("publish", [this](Handle h) { return publish(h); })
        .node("alarm", [this](Handle h) { return alarm(h); })
        .edge("infer", "quarter")
        .edge("infer", "place")
        .edge("quarter", "join")
        .edge("place", "join")
        .edge_if("join", "describe", [this](Handle h) { return frame(h).complete; })
        .edge("describe", "publish")
        .edge_if("describe", "alarm", [this](Handle h) { return is_alarming(frame(h)); })
        .source("infer")
        .sink("publish");
    graph_.on_error([this](std::error_code e, const Context &) {
      println("a frame is lost: {}", e.message());
      ++failed_;
    });
  }

  [[nodiscard]] bool start(Dispatcher &d) {
    if (jobs_.size() != kSlots || !graph_.start(d)) return false;
    d.spawn(count());
    d.spawn(receive(d));
    return true;
  }
  [[nodiscard]] int alarms() const { return alarms_; }
  [[nodiscard]] int failed() const { return failed_; }

private:
  // The handles in the graph are always of frames that are there: the last user lets go of them.
  Frame &frame(Handle h) { return *pool_.resolve(h); }
  /// The square is at the left edge.
  static bool is_alarming(const Frame &f) { return f.x < 1; }

  Task<void> receive(Dispatcher &d) {
    while (auto message = co_await frames_.recv()) {
      const auto made = pool_.emplace(**message); // as many as slots, so there is one
      if (!made || !co_await graph_.push(made->handle)) break;
    }
    co_await graph_.drain(); // what is on its way comes to its end
    reports_.close();
    free_.close();
    d.stop();
  }
  Task<void> count() { // output() has to be emptied
    while (co_await graph_.output()->recv()) {}
  }

  Step<Result<Handle>> infer(Handle h) {
    Step<Result<void>> work = jobs_[frame(h).info.slot].run();
    if (work.await_ready()) return inferred(h, work.await_resume()); // no coroutine if there is nothing to wait for
    return wait_for(h, std::move(work));
  }
  Task<Result<Handle>> wait_for(Handle h, Step<Result<void>> work) { co_return inferred(h, co_await std::move(work)); }
  Result<Handle> inferred(Handle h, const Result<void> &done) {
    if (done) return h;
    let_go(h);
    return std::unexpected(done.error());
  }
  Result<Handle> quarter(Handle h) {
    Frame &f = frame(h);
    const auto out = answers_[f.info.slot].as<float>().first(kQuarters);
    f.quarter = static_cast<uint32_t>(std::ranges::max_element(out) - out.begin());
    return h;
  }
  Result<Handle> place(Handle h) {
    Frame &f = frame(h);
    const auto out = answers_[f.info.slot].as<float>().subspan(kQuarters, kPlace);
    const float brightness = std::max(out[0], 1e-6F);
    f.x = out[1] / brightness;
    f.y = out[2] / brightness;
    return h;
  }
  Result<Handle> join(Handle h) { // comes twice for each frame, and goes on once
    Frame &f = frame(h);
    f.complete = ++f.parts == 2;
    return h;
  }
  Result<Handle> describe(Handle h) {
    Frame &f = frame(h);
    if (is_alarming(f)) f.users = 2; // publish and alarm; nobody else has it now
    Arena &arena = arenas_[f.info.slot];
    arena.reset();
    constexpr size_t kMost = sizeof(Report::text);
    auto *text = static_cast<char *>(arena.allocate(kMost, 1));
    const auto end = std::format_to_n(text, kMost, R"({{"frame":{},"quarter":{},"x":{:.1f},"y":{:.1f},"by":"{}"}})",
                                      f.info.number, f.quarter, f.x, f.y, device_);
    f.text = {text, std::min(static_cast<size_t>(end.size), kMost)};
    return h;
  }
  static void write(Report &r, const Frame &f) {
    r.number = f.info.number;
    r.size = static_cast<uint32_t>(f.text.size());
    r.taken = f.info.taken;
    std::ranges::copy(f.text, r.text.begin());
  }
  Step<Result<Handle>> publish(Handle h) {
    // Nearly always there is room: then the report is written where the display reads it.
    if (!reports_.try_send_with([&](Report &r) { write(r, frame(h)); })) return publish_later(h);
    let_go(h);
    return Result<Handle>(h);
  }
  Task<Result<Handle>> publish_later(Handle h) {
    Report r;
    write(r, frame(h));
    const auto sent = co_await reports_.send(r);
    let_go(h);
    if (!sent) co_return std::unexpected(sent.error());
    co_return h;
  }
  Result<Handle> alarm(Handle h) {
    if (++alarms_ == 1) println("alarm: something at the left edge in frame {} (more are only counted)", frame(h).info.number);
    let_go(h);
    return h;
  }
  /// The last one gives the slot back to the camera.
  void let_go(Handle h) {
    Frame &f = frame(h);
    if (f.users.fetch_sub(1, std::memory_order_acq_rel) != 1) return;
    const uint32_t slot = f.info.slot;
    pool_.release(h); // first: there must be a Frame for every slot that the camera can fill
    (void)free_.try_send(slot); // it has room for all slots
  }

  std::string_view device_;
  std::vector<accel::Pages> answers_; ///< For each slot, like the jobs.
  std::vector<accel::Job> jobs_;
  Frames &frames_;
  Free &free_;
  Reports &reports_;
  GenerationPool<Frame> pool_{kSlots};
  std::deque<Arena> arenas_; ///< For each slot.
  std::atomic<int> alarms_{0};
  std::atomic<int> failed_{0};
  PipelineGraph<Handle> graph_{kSlots};
};

/// The fastest one with pauses as between frames: without them the GPU looks better than it will be.
std::optional<accel::Measured> choose(const Options &options) {
  auto devices = accel::devices();
  std::erase_if(devices, [&](const auto &d) {
    return (options.cpu && d->kind() != accel::Kind::Cpu) || (options.gpu && d->kind() != accel::Kind::Gpu);
  });
  if (devices.empty()) devices.push_back(accel::find(accel::Kind::Cpu));
  const auto measured = accel::measure(network(), devices, kPeriod);
  for (const auto &m : measured)
    println("inference: {:.0f} us with {} ({})", static_cast<double>(m.typical.count()) / 1000, m.device->name(), m.model->placement());
  if (measured.empty()) return std::nullopt;
  println("taken: {}", measured[0].device->name());
  return measured[0];
}

int main(int argc, char **argv) {
  Options options;
  for (const std::string_view a : std::span(argv, static_cast<size_t>(argc)).subspan(1)) {
    if (a == "cpu") options.cpu = true;
    else if (a == "gpu") options.gpu = true;
    else if (a == "busy") options.busy = true;
    else {
      println("vision_example [cpu|gpu] [busy]");
      return 2;
    }
  }
  const Names names;
  names.unlink();
  auto pixels = shm::SHMSegment::create(names.pixels, stride() * kSlots);
  auto frames = Frames::create(names.frames, kSlots);
  auto free = Free::create(names.free, kSlots);
  auto reports = Reports::create(names.reports, 64);
  if (!pixels || !frames || !free || !reports) {
    println("no shared memory");
    names.unlink();
    return 1;
  }

  // Before there are threads, and before anything has to do with the GPU: neither goes along into a child.
  std::fflush(stdout);
  const pid_t camera_process = ::fork();
  if (camera_process == 0) ::_exit(camera(names, options));
  const pid_t display_process = ::fork();
  if (display_process == 0) ::_exit(display(names, options));

  int alarms = 0;
  int failed = 0;
  {
    const auto fastest = choose(options);
    if (!fastest) println("no device can compute it");
    // One thread: all the stages together take a few microseconds, less than waking another one.
    Dispatcher d(1);
    prepare(d, options);
    Inference inference(fastest.value_or(accel::Measured{.device = accel::find(accel::Kind::Cpu)}),
                        static_cast<std::byte *>(pixels->base()), **frames, **free, **reports);
    // Everything is ready. With the first free slot the camera begins.
    for (uint32_t slot = 0; slot < kSlots; ++slot) (void)(*free)->try_send(slot);
    if (inference.start(d)) {
      d.run();
    } else { // the others end when there is nothing to come
      (*free)->close();
      (*reports)->close();
    }
    alarms = inference.alarms();
    failed = inference.failed();
  }
  int filmed = 0;
  int shown = 0;
  ::waitpid(camera_process, &filmed, 0);
  ::waitpid(display_process, &shown, 0);
  names.unlink();
  println("{} alarms, {} frames failed", alarms, failed);
  const bool ok = failed == 0 && filmed == 0 && shown == 0;
  println("{}", ok ? "all is well" : "SOMETHING IS WRONG");
  return ok ? 0 : 1;
}
