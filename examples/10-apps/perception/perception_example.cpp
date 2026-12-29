/**
 * @file perception_example.cpp
 * @brief Camera and motion sensors in one pipeline, with a neural network on whatever computes it best.
 *
 *     sensor process                station process (this one)
 *     camera  50 Hz ─┐ readings  ┌ StaticPipeline ──────────────────────────────┐   ┌ DynamicPipeline ┐
 *     speed  100 Hz ─┼─ SHM ────►│ perceive (4 at once) ► fuse (one at a time)  ├──►│ judge           ├──► act()
 *     accel 1000 Hz ─┘           │    │                                         │   └─────────────────┘
 *        └─ pixels: SHMSegment ──┼──► accel::Engine: GPU ─┐ the first answer   │
 *                                │    accel::Engine: CPU ─┘ counts             │
 *                                └─────────────────────────────────────────────┘
 *
 * - The camera writes into shared memory, and the GPU reads it there. Nothing copies the pixels.
 * - perceive() lets everything pass at once that is not a picture. So readings of the motion sensors do not wait for the GPU,
 *   and one of a picture comes a little later; fuse() takes that into account.
 * - A picture is given to the GPU. If there is no answer after kPatience the CPU is asked as well, and the first
 *   answer counts. If there is none before the deadline the pipeline goes on without: judge() sees how old the last one is.
 * - Meanwhile a new version of the network competes with the present one, and replaces it if it says the same.
 *   Later the whole device is replaced by another one. The pipeline does not stop for either.
 *
 * To use another GPU or NPU write an accel::Device for it and call accel::add_backend(). Nothing here changes.
 *
 *     perception_example [cpu|gpu|npu] [busy]       which device is asked first; busy: the threads do not sleep
 */

#include "../fusion_station/filter.hpp"

#include <qbuem/accel/engine.hpp>
#include <qbuem/compat/print.hpp>
#include <qbuem/core/awaiters.hpp>
#include <qbuem/core/dispatcher.hpp>
#include <qbuem/core/offload_pool.hpp>
#include <qbuem/pipeline/dynamic_pipeline.hpp>
#include <qbuem/pipeline/static_pipeline.hpp>
#include <qbuem/shm/shm_bus.hpp>
#include <qbuem/shm/shm_channel.hpp>
#include <qbuem/shm/shm_segment.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <optional>
#include <random>
#include <span>
#include <string>
#include <string_view>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

using namespace qbuem;
using namespace std::chrono_literals;
using std::println;
using Clock = std::chrono::steady_clock; // the same for all processes of a machine

constexpr auto kRun = 3s;
constexpr auto kDeadline = 10ms;  ///< Then a picture is given up.
constexpr auto kPatience = 1500us; ///< Then the CPU is asked, too.
constexpr uint32_t kSlots = 8;    ///< Pictures that can be on their way.

double seconds(Clock::duration d) { return std::chrono::duration<double>(d).count(); }

// ─── The world ────────────────────────────────────────────────────────────────

/// A vehicle on a line, `t` seconds after the beginning, and something that lies in its way for a while.
struct Truth {
  static double x(double t) { return 20 * std::sin(0.8 * t); }
  static double v(double t) { return 16 * std::cos(0.8 * t); }
  static double a(double t) { return -12.8 * std::sin(0.8 * t); }
  static bool obstacle(double t) { return t > 2.2 && t < 2.6; }
};

// A picture from above: the vehicle in the upper half, an obstacle in the lower one.
constexpr size_t kWidth = 32;
constexpr size_t kPixels = kWidth * kWidth;
constexpr size_t kRows = 8; ///< Of the vehicle, and of an obstacle.
constexpr size_t kVehicleRow = 4;
constexpr size_t kObstacleRow = 20;
constexpr double kMetersPerPixel = 1.5;
constexpr double column_of(double x) { return x / kMetersPerPixel + (kWidth - 1) / 2.0; }
constexpr double x_of(double column) { return (column - (kWidth - 1) / 2.0) * kMetersPerPixel; }

// ─── What the processes tell each other ───────────────────────────────────────

enum class Sensor : uint8_t { Camera, Speed, Accel };
constexpr size_t kSensors = 3;
constexpr std::array<double, kSensors> kNoise{0.1, 0.4, 0.3}; ///< How much their values scatter.

struct Reading {
  Sensor sensor;
  uint32_t number;
  uint32_t slot; ///< Of a picture.
  Clock::time_point taken;
  double value;
};
using Readings = shm::SHMChannel<Reading>;
using Free = shm::SHMChannel<uint32_t>;

struct Names {
  std::string id = std::to_string(::getpid());
  std::string pixels = "per.px." + id;
  std::string readings = "per.rd." + id;
  std::string free = "per.fr." + id;

  void unlink() const {
    (void)shm::SHMSegment::unlink(pixels);
    (void)Readings::unlink(readings);
    (void)Free::unlink(free);
  }
};

/// Whole pages, so that a GPU can use them where they are.
size_t stride() { return accel::Pages(kPixels * sizeof(float)).bytes().size(); }

// ─── The sensors: a process of their own ──────────────────────────────────────

struct Station { // as the sensors see it
  Readings &readings;
  Free &free;
  std::byte *pixels;
  Clock::time_point begin{};
  int left = kSensors;
  uint32_t skipped = 0;
};

void draw(float *p, double t, std::minstd_rand &random) {
  const double vehicle = column_of(Truth::x(t));
  for (size_t i = 0; i < kPixels; ++i) {
    const size_t row = i / kWidth;
    const auto column = static_cast<double>(i % kWidth);
    double light = static_cast<double>(random() % 100) * 0.0003;
    if (row - kVehicleRow < kRows) light += std::max(0.0, 1 - std::abs(column - vehicle) / 3);
    if (Truth::obstacle(t) && row - kObstacleRow < kRows && column > 20 && column < 26) light += 0.8;
    p[i] = static_cast<float>(light);
  }
}

Task<void> sensor(Sensor kind, std::chrono::microseconds period, Station &s, Dispatcher &d) {
  std::minstd_rand random(static_cast<uint32_t>(kind) + 1);
  std::normal_distribution<double> noise(0, kNoise[static_cast<size_t>(kind)]);
  uint32_t number = 0;
  for (auto next = s.begin; next - s.begin < kRun; next += period) {
    if (const auto wait = next - Clock::now(); wait > 0ns) co_await sleep(wait);
    Reading r{.sensor = kind, .number = number, .slot = 0, .taken = Clock::now(), .value = 0};
    const double t = seconds(r.taken - s.begin);
    if (kind == Sensor::Camera) {
      const auto slot = s.free.try_recv();
      if (!slot) { // the station is too slow: rather lose a picture than wait
        ++s.skipped;
        continue;
      }
      r.slot = **slot;
      draw(reinterpret_cast<float *>(s.pixels + r.slot * stride()), t, random);
    } else {
      r.value = (kind == Sensor::Speed ? Truth::v(t) : Truth::a(t)) + noise(random);
    }
    if (!co_await s.readings.send(r)) break;
    ++number;
  }
  if (--s.left == 0) {
    s.readings.close();
    d.stop();
  }
}

Task<void> sensors_begin(Station &s, Dispatcher &d) {
  // The first message says that the station is ready, and when to begin.
  uint32_t first = 0;
  if (const auto slot = co_await s.free.recv()) first = **slot;
  else co_return d.stop();
  (void)s.free.try_send(first);
  s.begin = Clock::now();
  d.spawn(sensor(Sensor::Camera, 20ms, s, d));
  d.spawn(sensor(Sensor::Speed, 10ms, s, d));
  d.spawn(sensor(Sensor::Accel, 1ms, s, d));
}

int sensors(const Names &names, bool busy) {
  const auto readings = Readings::open(names.readings);
  const auto free = Free::open(names.free);
  const auto pixels = shm::SHMSegment::open(names.pixels);
  if (!readings || !free || !pixels) return 1;
  Station s{.readings = **readings, .free = **free, .pixels = static_cast<std::byte *>(pixels->base())};
  Dispatcher d(1);
  if (busy) d.set_busy_poll(10ms);
  d.spawn(sensors_begin(s, d));
  d.run();
  if (s.skipped > 0) println("the camera had no free memory for {} pictures", s.skipped);
  std::fflush(stdout);
  return 0;
}

// ─── The network ──────────────────────────────────────────────────────────────

constexpr size_t kOutputs = 3; ///< Brightness of the vehicle, and that times its column; brightness of the obstacle.

/// The weights are made by hand, so that the right answer is known. One would train them, or load a file with
/// accel::Device::load_file().
///
/// Version 1 has a layer in the middle that does nothing but take time.
accel::Network network(int version) {
  constexpr size_t kHidden = 2 * kWidth; // the columns of the upper half, and of the lower one
  accel::Layer columns{.outputs = kHidden, .weights = std::vector<float>(kHidden * kPixels), .bias = std::vector<float>(kHidden, -0.05F), .relu = true};
  for (size_t half = 0; half < 2; ++half)
    for (size_t c = 0; c < kWidth; ++c)
      for (size_t row = 0; row < kRows; ++row)
        columns.weights[(half * kWidth + c) * kPixels + ((half == 0 ? kVehicleRow : kObstacleRow) + row) * kWidth + c] = 1.F / kRows;
  accel::Layer last{.outputs = kOutputs, .weights = std::vector<float>(kOutputs * kHidden)};
  for (size_t c = 0; c < kWidth; ++c) {
    last.weights[c] = 1;
    last.weights[kHidden + c] = static_cast<float>(c);
    last.weights[2 * kHidden + kWidth + c] = 1;
  }
  accel::Network n{.inputs = kPixels};
  n.layers.push_back(std::move(columns));
  if (version == 1) {
    accel::Layer nothing{.outputs = kHidden, .weights = std::vector<float>(kHidden * kHidden), .relu = true};
    for (size_t i = 0; i < kHidden; ++i) nothing.weights[i * kHidden + i] = 1;
    n.layers.push_back(std::move(nothing));
  }
  n.layers.push_back(std::move(last));
  return n;
}

// ─── Perception ───────────────────────────────────────────────────────────────

/// What the network says about a picture.
struct Detection {
  double x;
  bool obstacle;
};
struct Event {
  Reading reading;
  std::optional<Detection> detection{};
};

class Perception {
public:
  Perception(accel::Engine &first, accel::Engine &backup, Free &free) : first_(first), backup_(backup), free_(free) {}

  Step<Result<Event>> operator()(Reading r) {
    if (r.sensor != Sensor::Camera) return Result<Event>(Event{.reading = r});
    return look(r);
  }
  std::array<int, 2> answers{}; ///< Of the first device, and of the backup.
  int blind = 0;

private:
  Task<Result<Event>> look(Reading r) {
    Event e{.reading = r};
    {
      // The engines use the pictures where the camera writes them, so the context has the number of the slot. The first one may
      // still be busy with it, if it was late the last time.
      auto a = first_.try_acquire(r.slot);
      auto b = backup_.try_acquire(r.slot);
      if (a && b) {
        std::array<accel::Context, 2> both{std::move(*a), std::move(*b)};
        if (const auto winner = co_await accel::race(both, kPatience)) {
          e.detection = understand(both[*winner].output<float>());
          ++answers[*winner];
        }
      } else if (b && co_await b->run()) {
        e.detection = understand(b->output<float>());
        ++answers[1];
      }
    }
    if (!e.detection) ++blind;
    (void)free_.try_send(r.slot); // there is room for all of them
    co_return e;
  }
  static std::optional<Detection> understand(std::span<const float> out) {
    if (out[0] < 0.5F) return std::nullopt; // no vehicle
    return Detection{.x = x_of(out[1] / out[0]), .obstacle = out[2] > 1};
  }

  accel::Engine &first_;
  accel::Engine &backup_;
  Free &free_;
};

// ─── Fusion ───────────────────────────────────────────────────────────────────

enum class Command : uint8_t { Go, SlowDown, Stop };
constexpr std::string_view name_of(Command c) {
  constexpr std::array<std::string_view, 3> kNames{"go", "slow down", "stop"};
  return kNames[static_cast<size_t>(c)];
}

/// The metadata: all that is known, and in the end what to do.
struct Track {
  Sensor by;                ///< Which sensor led to this.
  Clock::time_point taken;  ///< When that measured.
  double x = 0;
  double v = 0;
  double camera_age = 0;    ///< Seconds since the last picture that was understood.
  bool obstacle = false;
  Command command = Command::Go;
  std::string_view why = "all is well";
};

/// Used by one worker only, so it needs no lock.
class Fusion {
public:
  Track operator()(const Event &e) {
    const Reading &r = e.reading;
    auto &expected = numbers_[static_cast<size_t>(r.sensor)];
    out_of_order += r.number == expected ? 0 : 1;
    expected = r.number + 1;

    if (now_ == Clock::time_point{}) now_ = seen_ = r.taken;
    if (r.taken > now_) {
      filter_.move(seconds(r.taken - now_), kNoise[static_cast<size_t>(Sensor::Accel)]);
      now_ = r.taken;
    }
    switch (r.sensor) {
    case Sensor::Accel: filter_.acceleration = r.value; break;
    case Sensor::Speed: (void)filter_.correct(r.value, kNoise[static_cast<size_t>(r.sensor)], true); break;
    case Sensor::Camera:
      if (!e.detection) break;
      // The picture is older than what is known by now: the vehicle has moved on since then.
      (void)filter_.correct(e.detection->x + filter_.v * seconds(now_ - r.taken), kNoise[static_cast<size_t>(r.sensor)], false);
      obstacle_ = e.detection->obstacle;
      seen_ = r.taken;
      break;
    }
    return {.by = r.sensor, .taken = r.taken, .x = filter_.x, .v = filter_.v, .camera_age = seconds(now_ - seen_), .obstacle = obstacle_};
  }
  int out_of_order = 0;

private:
  Filter filter_;
  Clock::time_point now_{};
  Clock::time_point seen_{};
  bool obstacle_ = false;
  std::array<uint32_t, kSensors> numbers_{};
};

// ─── Decisions ────────────────────────────────────────────────────────────────

/// Your own rules would be here.
Track judge(Track t) {
  const auto say = [&](Command c, std::string_view why) {
    t.command = c;
    t.why = why;
  };
  if (t.obstacle) say(Command::Stop, "an obstacle");
  else if (t.camera_age > 0.1) say(Command::SlowDown, "nothing seen for some time");
  else if (std::abs(t.v) > 12) say(Command::SlowDown, "too fast");
  return t;
}

// ─── The station ──────────────────────────────────────────────────────────────

struct Results {
  std::vector<double> motion; ///< Microseconds from the sensor to the command.
  std::vector<double> camera;
  double squares = 0;
  int compared = 0;
  int stops = 0;
  bool injected = false;
};

Task<void> act(DynamicPipeline<Track> &decisions, Results &results) {
  std::optional<Clock::time_point> begin;
  std::string_view why;
  Command last = Command::Go;
  while (auto item = co_await decisions.output()->recv()) {
    const Track &t = item->value;
    if (!begin) begin = t.taken;
    (t.by == Sensor::Camera ? results.camera : results.motion).push_back(std::chrono::duration<double, std::micro>(Clock::now() - t.taken).count());
    const double at = seconds(t.taken - *begin);
    if (t.by == Sensor::Camera && at > 0.5) {
      const double error = t.x - Truth::x(at);
      results.squares += error * error;
      ++results.compared;
    }
    if (t.command == last && t.why == why) continue;
    println(R"({{"t":{:.3f},"command":"{}","why":"{}","x":{:.2f},"v":{:.2f}}})", at, name_of(t.command), t.why, t.x, t.v);
    results.stops += t.command == Command::Stop ? 1 : 0;
    last = t.command;
    why = t.why;
  }
}

/// What somebody at a console would do while it runs. Everything that takes long is done in other threads.
Task<void> operate(accel::Engine &engine, accel::Device &device, std::shared_ptr<accel::Device> other, OffloadPool &threads, Results &results) {
  co_await sleep(300ms);
  auto better = co_await threads.run([&] { return device.load(network(2)); });
  if (!better) co_return;
  const auto verdict = co_await threads.run([&] { return engine.compete(*better, {.runs = 30, .patience = 1s}); });
  if (!verdict) co_return;
  println("-- version 2 against version 1, {} pictures: {:.0f} us and {:.0f} us, differ by at most {:.4f}", verdict->runs,
          static_cast<double>(verdict->challenger.count()) / 1e3, static_cast<double>(verdict->champion.count()) / 1e3, verdict->largest_difference);
  if (!verdict->same) co_return;
  results.injected = (co_await threads.run([&] { return engine.inject(*better); })).has_value();
  println("-- version 2 is {}", results.injected ? "in use" : "refused");

  co_await sleep(500ms);
  auto moved = co_await threads.run([&]() -> Result<void> {
    auto model = other->load(network(2));
    if (!model) return std::unexpected(model.error());
    return engine.inject(*model);
  });
  println("-- now on the {}: {}", accel::name_of(other->kind()), moved ? "in use" : moved.error().message());
}

Task<void> run(StaticPipeline<Reading, Track> &sensing, DynamicPipeline<Track> &decisions, Dispatcher &d) {
  while (auto t = co_await sensing.output()->recv())
    if (!co_await decisions.push(std::move(t->value))) break;
  co_await decisions.drain();
  d.stop();
}

void report(std::string_view what, std::vector<double> &us) {
  if (us.empty()) return;
  std::ranges::sort(us);
  println("from the {} to the command: p50 {:.0f} us, p99 {:.0f} us", what, us[us.size() / 2], us[us.size() * 99 / 100]);
}

int main(int argc, char **argv) {
  std::optional<accel::Kind> wanted;
  bool busy = false;
  for (const std::string_view a : std::span(argv, static_cast<size_t>(argc)).subspan(1)) {
    if (a == "cpu") wanted = accel::Kind::Cpu;
    else if (a == "gpu") wanted = accel::Kind::Gpu;
    else if (a == "npu") wanted = accel::Kind::Npu;
    else if (a == "busy") busy = true;
    else {
      println("perception_example [cpu|gpu|npu] [busy]");
      return 2;
    }
  }
  const Names names;
  names.unlink();
  const auto pixels = shm::SHMSegment::create(names.pixels, stride() * kSlots);
  const auto readings = Readings::create(names.readings, 1024);
  const auto free = Free::create(names.free, kSlots);
  if (!pixels || !readings || !free) {
    println("no shared memory");
    names.unlink();
    return 1;
  }
  std::fflush(stdout);
  const pid_t child = ::fork(); // before there are threads, and before anything has to do with a GPU
  if (child == 0) ::_exit(sensors(names, busy));

  Results results;
  Fusion fusion;
  std::array<int, 2> answers{};
  int blind = 0;
  const auto budget = std::make_shared<accel::Budget>(64U << 20U);
  {
    // Which one is asked first: the GPU if there is one. The other one takes over later.
    const auto cpu = accel::find(accel::Kind::Cpu);
    auto device = accel::find(wanted.value_or(accel::Kind::Gpu));
    if (!device) device = cpu;
    auto other = accel::find(device->kind() == accel::Kind::Npu ? accel::Kind::Gpu : accel::Kind::Npu);
    if (!other) other = cpu;

    accel::EngineOptions options{.contexts = kSlots, .deadline = kDeadline, .budget = budget};
    for (uint32_t i = 0; i < kSlots; ++i)
      options.inputs.push_back({static_cast<std::byte *>(pixels->base()) + i * stride(), kPixels * sizeof(float)});
    const auto engine = device->load(network(1)).and_then([&](auto m) { return accel::Engine::make(std::move(m), options); });
    const auto backup = cpu->load(network(2)).and_then([&](auto m) { return accel::Engine::make(std::move(m), options); });
    if (!engine || !backup) {
      println("no engine: {}", (engine ? backup : engine).error().message());
      (*free)->close();
      ::waitpid(child, nullptr, 0);
      names.unlink();
      return 1;
    }
    println("first {} ({}), backup {} ({})", device->name(), (*engine)->model()->placement(), cpu->name(), (*backup)->model()->placement());

    OffloadPool threads(1);
    Dispatcher d(1);
    if (busy) d.set_busy_poll(10ms);
    Perception perception(**engine, **backup, **free);
    auto sensing = pipeline_builder<Reading>()
                       .with_source(shm::SHMSource<Reading>(names.readings), 1024)
                       .add([&](Reading r) { return perception(r); }, {.min_workers = 4})
                       .add([&](const Event &e) { return fusion(e); })
                       .build();
    DynamicPipeline<Track> decisions({.default_workers = 1});
    decisions.add_stage("judge", judge);
    d.spawn(act(decisions, results));
    d.spawn(operate(**engine, *device, other, threads, results));
    d.spawn(run(sensing, decisions, d));
    decisions.start(d);
    if (const auto r = sensing.start(d); !r) println("{}", r.error().message());
    for (uint32_t slot = 0; slot < kSlots; ++slot) (void)(*free)->try_send(slot); // the sensors begin
    d.run();

    answers = perception.answers;
    blind = perception.blind;
    const auto s = (*engine)->stats();
    println("first engine: {} runs, p50 {:.0f} us, p99 {:.0f} us, {} too late, {} models injected", s.runs, static_cast<double>(s.p50.count()) / 1e3,
            static_cast<double>(s.p99.count()) / 1e3, s.late, s.injected);
    println("memory of models and contexts: {} KiB", budget->used() / 1024);
  }
  int status = 0;
  ::waitpid(child, &status, 0);
  names.unlink();

  const double error = std::sqrt(results.squares / std::max(results.compared, 1));
  println("pictures: {} answered by the first engine, {} by the backup, {} not", answers[0], answers[1], blind);
  println("position: off by {:.2f} m", error);
  report("motion sensors", results.motion);
  report("camera", results.camera);
  const bool ok = status == 0 && results.injected && fusion.out_of_order == 0 && results.stops == 1 && error < 0.3 && budget->used() == 0 &&
                  blind < 10;
  println("{}", ok ? "all is well" : "SOMETHING IS WRONG");
  return ok ? 0 : 1;
}
