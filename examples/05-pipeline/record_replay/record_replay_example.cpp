/**
 * @file record_replay_example.cpp
 * @brief Decide from live signals, record them, and later decide once more from the recording: with the same result.
 *
 *     live:       temperature 10 ms ─┐
 *                 pressure    25 ms ─┼─ channel ─┬─► Watchman ─► decisions
 *                 valve    if changed┘           └─► FileSink
 *     afterwards: FileSource ─► Replay, 20 times as fast ─► Watchman ─► decisions, and they are the same
 *
 * So you can look for the reason of a decision after it has happened, and try other rules with what really came in.
 * It works because Watchman never looks at a clock. All that it knows of the time are the times in the values:
 *
 * - Align finds the pressure and the position of the valve that belong to each temperature.
 * - SignalWatch::look() gets the time of the values. The pressure sensor is silent for a while here.
 *
 * What is recorded is the order in which the values came in, of all signals in one file. The data is invented.
 */

#include <qbuem/compat/print.hpp>
#include <qbuem/core/awaiters.hpp>
#include <qbuem/core/dispatcher.hpp>
#include <qbuem/io/file_stream.hpp>
#include <qbuem/pipeline/signals.hpp>
#include <qbuem/pipeline/static_pipeline.hpp>

#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <format>
#include <optional>
#include <string>
#include <unistd.h>
#include <vector>

using namespace qbuem;
using namespace std::chrono_literals;
using std::println;
using Clock = std::chrono::steady_clock;

enum Signal : uint8_t { kTemperature, kPressure, kValve };

struct Value { // is written into the file as it is
  Signal signal;
  Clock::time_point at;
  double value;
};

/// The rules. One worker calls it, so it needs no lock.
class Watchman {
public:
  void operator()(const Value &v) {
    if (!watch_) {
      begin_ = v.at;
      watch_.emplace(std::vector<std::chrono::nanoseconds>{100ms, 100ms}, [this](const SignalWatch::Change &c) { say(now_, std::format("{} {}", c.signal == kTemperature ? "temperature" : "pressure", c.lost ? "is silent" : "is back")); },
                     SignalWatchOptions{.begin = v.at});
    }
    now_ = std::max(now_, v.at);
    if (v.signal != kValve) watch_->seen(v.signal, v.at); // the valve only says something if it moves
    watch_->look(now_);

    if (v.signal == kTemperature) align_.lead({v.at, v.value});
    else if (v.signal == kPressure) align_.other<0>({v.at, v.value});
    else valve_ = v.value;
    while (const auto moment = align_.take()) judge(*moment);
  }
  std::vector<std::string> decisions;
  int moments = 0;

private:
  void judge(const Aligned<double, double> &m) {
    ++moments;
    // Hot and under pressure at the same time. Without a pressure that is known: hot is enough.
    const bool danger = m.lead > 90 && (!m.other<0>() || m.other<0>()->value > 5) && valve_ < 0.5;
    if (danger == danger_) return;
    danger_ = danger;
    say(m.at, danger ? std::format("open the valve: {:.3f} degrees, {}", m.lead, m.other<0>() ? std::format("{:.3f} bar", m.other<0>()->value) : "pressure unknown") : "all is well again");
  }
  void say(Clock::time_point at, const std::string &what) { decisions.push_back(std::format("{:7.3f} s  {}", std::chrono::duration<double>(at - begin_).count(), what)); }

  // Between two values of the pressure it is computed.
  Align<double, double> align_{{.pick = Pick::Between, .most_apart = 50ms, .most_wait = 60ms}};
  std::optional<SignalWatch> watch_;
  Clock::time_point begin_;
  Clock::time_point now_;
  double valve_ = 0;
  bool danger_ = false;
};

template <typename To>
Task<void> sensor(Signal signal, std::chrono::milliseconds period, Clock::time_point begin, To &to, int &running) {
  for (auto next = begin; next - begin < 2s; next += period) {
    if (const auto wait = next - Clock::now(); wait > 0ns) co_await sleep(wait);
    const auto now = Clock::now();
    const double t = std::chrono::duration<double>(now - begin).count();
    if (signal == kPressure && t > 1.0 && t < 1.4) continue;
    const double value = signal == kTemperature ? 80 + 20 * std::sin(4 * t) : 4 + 3 * std::sin(4 * t + 0.5);
    if (!co_await to.push(Value{signal, now, value})) break;
  }
  --running;
}
template <typename To>
Task<void> valve(Clock::time_point begin, To &to, int &running) {
  co_await sleep(1700ms);
  (void)co_await to.push(Value{kValve, Clock::now(), 1});
  println("somebody opens the valve {:.1f} s after the beginning", std::chrono::duration<double>(Clock::now() - begin).count());
  --running;
}

int main() {
  const std::string file = (std::filesystem::temp_directory_path() / ("record_replay." + std::to_string(::getpid()))).string();
  Watchman live;
  Watchman again;
  Dispatcher d(1);

  auto record = pipeline_builder<Value>()
                    .add([&](const Value &v) {
                      live(v);
                      return v;
                    })
                    .with_sink(FileSink<Value>(file))
                    .build();
  auto replay = pipeline_builder<Value>()
                    .with_source(Replay(FileSource<Value>(file), [](const Value &v) { return v.at; }, {.speed = 20}))
                    .add([&](const Value &v) {
                      again(v);
                      return v;
                    })
                    .build();

  double took = 0;
  d.spawn([](auto &first, auto &second, Dispatcher &threads, double &seconds) -> Task<void> {
    if (!first.start(threads)) co_return threads.stop();
    int running = 3;
    const auto begin = Clock::now();
    threads.spawn(sensor(kTemperature, 10ms, begin, first, running));
    threads.spawn(sensor(kPressure, 25ms, begin, first, running));
    threads.spawn(valve(begin, first, running));
    while (running > 0) co_await sleep(5);
    co_await first.drain(); // and the file is complete

    const auto t = Clock::now();
    if (!second.start(threads)) co_return threads.stop();
    while (co_await second.output()->recv()) {}
    seconds = std::chrono::duration<double>(Clock::now() - t).count();
    threads.stop();
  }(record, replay, d, took));
  d.run();
  std::remove(file.c_str());

  println("decided live, {} moments:", live.moments);
  for (const auto &s : live.decisions) println("  {}", s);
  println("from the recording, in {:.2f} s: {} moments, {} decisions", took, again.moments, again.decisions.size());
  const bool ok = live.decisions == again.decisions && live.moments == again.moments && live.decisions.size() >= 4;
  println("{}", ok ? "the same decisions, to the last digit" : "SOMETHING IS WRONG");
  return ok ? 0 : 1;
}
