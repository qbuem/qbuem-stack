/**
 * @file fusion_station_example.cpp
 * @brief Invented sensors, a static pipeline that fuses them, and a dynamic one that decides.
 *
 *     sensor process                 station process (this one)
 *     position  20 Hz ─┐             ┌ StaticPipeline, one stage ─────┐   ┌ DynamicPipeline ───────┐
 *     speed    100 Hz ─┼─ SHMChannel ┤ check ► calibrate ► fuse       ├──►│ judge ► (mark) ► ...   ├──► act()
 *     accel   1000 Hz ─┘             └ Reading ──────────► Track ─────┘   └ Track ────────► Track ─┘
 *
 * Why two kinds:
 * - What never changes and has to be fast is static: the types change from step to step, the compiler sees all of
 *   it, and chain() makes it one stage without channels in between.
 * - What the people who run it want to change is dynamic: here `judge` is replaced, and `mark` added and
 *   taken away, while everything runs. The program counts whether each reading came out exactly once.
 *
 * `judge` is where rules of your own go in: any function `Track(Track)`. It sees the fused state, how sure that is, and how old
 * each sensor is, and says what to do.
 *
 * The vehicle moves on a line. The sensors have noise, a bias, a wrong scale, and now and then nonsense. The position
 * is gone for half a second. As the program knows where the vehicle really is, it can tell how good the result is.
 *
 *     fusion_station_example [busy]      busy: the threads do not sleep, which is faster and occupies 2 CPUs
 */

#include <qbuem/compat/print.hpp>
#include <qbuem/core/awaiters.hpp>
#include <qbuem/core/dispatcher.hpp>
#include <qbuem/pipeline/dynamic_pipeline.hpp>
#include <qbuem/pipeline/static_pipeline.hpp>
#include <qbuem/shm/shm_bus.hpp>
#include <qbuem/shm/shm_channel.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <format>
#include <random>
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
constexpr auto kPeriodOfFastest = 1ms;

// ─── What is measured ─────────────────────────────────────────────────────────

enum class Sensor : uint8_t { Position, Speed, Accel };
constexpr size_t kSensors = 3;

struct Reading { // goes through shared memory
  Sensor sensor;
  uint32_t number; ///< Of this sensor, without gaps.
  Clock::time_point taken;
  double value;
};
using Readings = shm::SHMChannel<Reading>;

double seconds(Clock::duration d) { return std::chrono::duration<double>(d).count(); }

/// Where the vehicle really is, `t` seconds after the beginning.
struct Truth {
  static constexpr double kFar = 20;
  static constexpr double kFast = 0.8;
  static double x(double t) { return kFar * std::sin(kFast * t); }
  static double v(double t) { return kFar * kFast * std::cos(kFast * t); }
  static double a(double t) { return -kFar * kFast * kFast * std::sin(kFast * t); }
};

// What is wrong with the sensors, and known from their calibration.
constexpr double kAccelBias = 0.4;
constexpr double kSpeedScale = 0.95;
// How much they scatter.
constexpr std::array<double, kSensors> kNoise{0.5, 0.4, 0.3};

// ─── The sensors: a process of their own ──────────────────────────────────────

Task<void> sensor(Sensor kind, std::chrono::microseconds period, Clock::time_point begin, Readings &to, int &left, Dispatcher &d) {
  std::mt19937 random(static_cast<uint32_t>(kind) + 1);
  std::normal_distribution<double> noise(0, kNoise[static_cast<size_t>(kind)]);
  uint32_t number = 0;
  for (auto next = begin; next - begin < kRun; next += period) {
    if (const auto wait = next - Clock::now(); wait > 0ns) co_await sleep(wait);
    const auto now = Clock::now();
    const double t = seconds(now - begin);
    double value = 0;
    switch (kind) {
    case Sensor::Position:
      if (t > 1.0 && t < 1.5) continue; // a tunnel
      value = Truth::x(t) + noise(random) + (random() % 20 == 0 ? 30 : 0);
      break;
    case Sensor::Speed: value = Truth::v(t) * kSpeedScale + noise(random); break;
    case Sensor::Accel: value = Truth::a(t) + kAccelBias + noise(random); break;
    }
    if (random() % 500 == 0) value = std::nan("");
    if (!co_await to.send({kind, number++, now, value})) break;
  }
  if (--left == 0) {
    to.close();
    d.stop();
  }
}

int sensors(const std::string &name, Clock::time_point begin, bool busy) {
  const auto to = Readings::open(name);
  if (!to) return 1;
  Dispatcher d(1);
  if (busy) d.set_busy_poll(5 * kPeriodOfFastest);
  int left = kSensors;
  d.spawn(sensor(Sensor::Position, 50ms, begin, **to, left, d));
  d.spawn(sensor(Sensor::Speed, 10ms, begin, **to, left, d));
  d.spawn(sensor(Sensor::Accel, kPeriodOfFastest, begin, **to, left, d));
  d.run();
  return 0;
}

// ─── Fusion: the static part ──────────────────────────────────────────────────

enum class Command : uint8_t { Go, SlowDown, Stop };
constexpr std::string_view name_of(Command c) {
  constexpr std::array<std::string_view, 3> kNames{"go", "slow down", "stop"};
  return kNames[static_cast<size_t>(c)];
}

struct Track {
  uint32_t serial = 0;     ///< Counts what the fusion gave.
  Clock::time_point taken; ///< Of the reading that led to this.
  double x = 0;
  double v = 0;
  double x_error = 0;                  ///< Standard deviation, as the filter sees it.
  std::array<float, kSensors> age{};   ///< Seconds since something usable came from each sensor.
  Command action = Command::Go;          ///< By judge().
  std::string_view why = "all is well";
  bool marked = false;
};

/// A Kalman filter for position and speed. The acceleration moves it on, position and speed correct it.
class Filter {
public:
  /// False if the value is so far off that it cannot be true.
  bool correct(double value, double noise, bool is_speed) {
    // The row of the covariance that belongs to what was measured.
    const double p0 = is_speed ? xv_ : xx_;
    const double p1 = is_speed ? vv_ : xv_;
    const double difference = value - (is_speed ? v : x);
    const double variance = (is_speed ? vv_ : xx_) + noise * noise;
    if (difference * difference > 25 * variance) return false;
    const double gain_x = p0 / variance;
    const double gain_v = p1 / variance;
    x += gain_x * difference;
    v += gain_v * difference;
    xx_ -= gain_x * p0;
    xv_ -= gain_x * p1;
    vv_ -= gain_v * p1;
    return true;
  }
  void move(double dt, double noise) {
    x += v * dt + acceleration * dt * dt / 2;
    v += acceleration * dt;
    xx_ += dt * (2 * xv_ + dt * vv_);
    xv_ += dt * vv_;
    vv_ += noise * noise * dt;
  }
  [[nodiscard]] double x_error() const { return std::sqrt(xx_); }

  double x = 0;
  double v = 0;
  double acceleration = 0;

private:
  // Nothing is known at the beginning.
  double xx_ = 1000;
  double xv_ = 0;
  double vv_ = 1000;
};

/// The stage has one worker, so this needs no lock.
class Fusion {
public:
  explicit Fusion(Clock::time_point begin) : now_(begin) { usable_.fill(begin); }

  Result<Reading> check(Reading r) {
    // The sensors number their readings, so that a gap shows.
    auto &expected = numbers_[static_cast<size_t>(r.sensor)];
    if (r.number != expected) ++gaps;
    expected = r.number + 1;
    if (!std::isfinite(r.value)) return std::unexpected(std::make_error_code(std::errc::invalid_argument));
    return r;
  }
  static Reading calibrate(Reading r) {
    if (r.sensor == Sensor::Accel) r.value -= kAccelBias;
    if (r.sensor == Sensor::Speed) r.value /= kSpeedScale;
    return r;
  }
  Track fuse(const Reading &r) {
    // Those of different sensors may come a little out of order. Then there is no time to go back to.
    if (r.taken > now_) {
      filter_.move(seconds(r.taken - now_), kNoise[static_cast<size_t>(Sensor::Accel)]);
      now_ = r.taken;
    }
    bool usable = true;
    if (r.sensor == Sensor::Accel) filter_.acceleration = r.value;
    else usable = filter_.correct(r.value, kNoise[static_cast<size_t>(r.sensor)], r.sensor == Sensor::Speed);
    if (usable) usable_[static_cast<size_t>(r.sensor)] = r.taken;
    else ++nonsense;

    Track t{.serial = serial_++, .taken = r.taken, .x = filter_.x, .v = filter_.v, .x_error = filter_.x_error()};
    for (size_t i = 0; i < kSensors; ++i) t.age[i] = static_cast<float>(seconds(now_ - usable_[i]));
    return t;
  }

  int nonsense = 0;
  int gaps = 0;
  [[nodiscard]] uint32_t given() const { return serial_; }

private:
  uint32_t serial_ = 0;
  std::array<uint32_t, kSensors> numbers_{};
  Filter filter_;
  Clock::time_point now_;
  std::array<Clock::time_point, kSensors> usable_{};
};

// ─── Decisions: the dynamic part ──────────────────────────────────────────────

/// Your own rules would be here.
struct Judge {
  double slow_down_at; ///< m/s
  double stop_at;

  Track operator()(Track t) const {
    const auto say = [&](Command a, std::string_view why) {
      t.action = a;
      t.why = why;
    };
    // First what makes everything else doubtful.
    if (t.age[static_cast<size_t>(Sensor::Speed)] > 0.2F) say(Command::Stop, "no speed");
    else if (std::abs(t.v) > stop_at) say(Command::Stop, "much too fast");
    else if (std::abs(t.v) > slow_down_at) say(Command::SlowDown, "too fast");
    else if (t.age[static_cast<size_t>(Sensor::Position)] > 0.3F) say(Command::SlowDown, "no position for some time");
    return t;
  }
};

// ─── The station ──────────────────────────────────────────────────────────────

struct Results {
  int tracks = 0;
  std::vector<uint8_t> seen; ///< How often each serial number came.
  int marked = 0;
  std::array<int, 3> actions{};
  std::vector<double> latency;
  double squares = 0; ///< Of the errors of the fused position, after the first half second.
  int compared = 0;
};

Task<void> act(DynamicPipeline<Track> &decisions, Clock::time_point begin, Results &results) {
  Command last = Command::Go;
  std::string_view why;
  while (auto item = co_await decisions.output()->recv()) {
    const Track &t = item->value;
    results.latency.push_back(std::chrono::duration<double, std::micro>(Clock::now() - t.taken).count());
    ++results.tracks;
    if (t.serial >= results.seen.size()) results.seen.resize(t.serial + 1);
    ++results.seen[t.serial];
    ++results.actions[static_cast<size_t>(t.action)];
    results.marked += t.marked ? 1 : 0;
    const double at = seconds(t.taken - begin);
    if (at > 0.5) {
      const double error = t.x - Truth::x(at);
      results.squares += error * error;
      ++results.compared;
    }
    if (results.tracks > 1 && t.action == last && t.why == why) continue;
    // Something new to do. A real one would be sent to a motor here.
    println(R"({{"t":{:.3f},"action":"{}","why":"{}","x":{:.2f},"v":{:.2f},"x_error":{:.2f}}})", at, name_of(t.action), t.why, t.x,
            t.v, t.x_error);
    last = t.action;
    why = t.why;
  }
}

/// What somebody at a console would do while it runs.
Task<void> operate(DynamicPipeline<Track> &decisions) {
  co_await sleep(1700ms);
  println("-- other limits");
  decisions.hot_swap("judge", Judge{.slow_down_at = 5, .stop_at = 10});
  co_await sleep(300ms);
  println("-- one more stage");
  decisions.add_stage("mark", [](Track t) {
    t.marked = true;
    return t;
  });
  co_await sleep(300ms);
  println("-- and without it");
  decisions.remove_stage("mark");
}

Task<void> run(StaticPipeline<Reading, Track> &fusion, DynamicPipeline<Track> &decisions, Dispatcher &d) {
  while (auto t = co_await fusion.output()->recv())
    if (!co_await decisions.push(std::move(t->value))) break;
  co_await decisions.drain();
  d.stop();
}

int main(int argc, char **argv) {
  const bool busy = argc > 1 && std::string_view(argv[1]) == "busy";
  const std::string name = "fusion." + std::to_string(::getpid());
  if (!Readings::create(name, 1024)) {
    println("no shared memory");
    return 1;
  }
  const auto begin = Clock::now() + 100ms;
  std::fflush(stdout);
  const pid_t child = ::fork(); // before there are threads
  if (child == 0) ::_exit(sensors(name, begin, busy));

  Results results;
  results.latency.reserve(8192);
  results.seen.reserve(8192);
  Fusion fusion(begin);
  int unusable = 0;
  {
    Dispatcher d(1);
    if (busy) d.set_busy_poll(5 * kPeriodOfFastest);

    auto fuse = pipeline_builder<Reading>()
                    .with_source(shm::SHMSource<Reading>(name), 1024)
                    .add(chain([&](const Reading &r) { return fusion.check(r); }, &Fusion::calibrate, [&](const Reading &r) { return fusion.fuse(r); }),
                         {.on_error = [&](std::error_code, const Context &) { ++unusable; }})
                    .build();

    DynamicPipeline<Track> decisions({.default_workers = 1}); // with more the order would be lost
    decisions.add_stage("judge", Judge{.slow_down_at = 12, .stop_at = 18});

    d.spawn(act(decisions, begin, results));
    d.spawn(operate(decisions));
    d.spawn(run(fuse, decisions, d));
    decisions.start(d);
    if (const auto r = fuse.start(d); !r) {
      println("{}", r.error().message());
      return 1;
    }
    d.run();
  }
  int status = 0;
  ::waitpid(child, &status, 0);
  (void)Readings::unlink(name);

  const double error = std::sqrt(results.squares / std::max(results.compared, 1));
  println("{} tracks: go {}, slow down {}, stop {}; {} marked", results.tracks, results.actions[0], results.actions[1],
          results.actions[2], results.marked);
  println("{} readings were no numbers, {} impossible", unusable, fusion.nonsense);
  println("position: the sensor is off by {:.2f} m and some 30 m now and then, the result by {:.2f} m", kNoise[0], error);
  if (!results.latency.empty()) {
    std::ranges::sort(results.latency);
    println("from the sensor to the action: p50 {:.0f} us, p99 {:.0f} us", results.latency[results.latency.size() / 2],
            results.latency[results.latency.size() * 99 / 100]);
  }
  const bool complete = fusion.gaps == 0 && results.seen.size() == fusion.given() &&
                        std::ranges::all_of(results.seen, [](uint8_t n) { return n == 1; });
  println("{}", complete ? "each reading came out exactly once" : "READINGS WERE LOST OR DOUBLED");
  const bool ok = complete && status == 0 && results.tracks > 0 && results.marked > 0 && error < kNoise[0];
  println("{}", ok ? "all is well" : "SOMETHING IS WRONG");
  return ok ? 0 : 1;
}
