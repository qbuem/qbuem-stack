/**
 * @file async_sensors_example.cpp
 * @brief Sensors with rates of their own: merge them, notice one that fails, hand the result to several.
 *
 *     IMU    1 ms ─┐                                    ┌─► control: every pose, in order
 *     camera 33 ms ┼─ stream_merge() ─► fuse() ─ tee() ─┤
 *     GPS    50 ms ┘                                    └─► screen: slow, gets what it has time for
 *
 * - stream_zip() would be wrong here: it pairs the first with the first, the second with the second.
 *   fuse() keeps the latest value of each sensor instead, and gives a pose for each sample of the IMU.
 * - Every sample has the time at which it was taken. So fuse() knows how old the position is, and says so
 *   when the GPS is silent for too long. In this program it is, for half a second. SignalWatch notices.
 * - If you need the values of all sensors at the same moment instead of the latest: stream_align(), see
 *   record_replay_example.cpp.
 * - Both ends of tee() get everything, so the slower one would hold up the other. The one for the screen
 *   therefore passes on with try_send(), which never waits, and counts what the screen misses.
 *
 * The fusion itself is only a stand-in: position from the GPS, moved on with the speed. A Kalman filter
 * would go into its place. The data is invented.
 */

#include <qbuem/compat/print.hpp>
#include <qbuem/core/awaiters.hpp>
#include <qbuem/core/dispatcher.hpp>
#include <qbuem/pipeline/signals.hpp>
#include <qbuem/pipeline/stream.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <memory>
#include <thread>
#include <utility>
#include <vector>

using namespace qbuem;
using namespace std::chrono_literals;
using std::println;
using Clock = std::chrono::steady_clock;

enum Kind : size_t { kImu, kCamera, kGps, kKinds };

struct Sample {
  Kind kind;
  int number; ///< Of this sensor, without gaps.
  Clock::time_point taken;
  double value; ///< IMU: speed, camera: distance to what is ahead, GPS: position.
};

struct Pose {
  int number;
  Clock::time_point taken;
  double position;
  double ahead;
  bool gps_is_fresh;
};

using Samples = std::shared_ptr<AsyncChannel<Sample>>;
using Screen = std::shared_ptr<AsyncChannel<Pose>>;

constexpr auto kRun = 2s;
constexpr auto kSpeed = 10.0; // m/s
constexpr auto kGpsTimeout = 150ms;

struct Counts {
  std::array<std::atomic<int>, kKinds> sent{};
  std::array<std::atomic<int>, kKinds> received{};
  std::atomic<int> out_of_order{0};
  std::atomic<int> gps_lost{0};
  std::atomic<int> gps_back{0};
  std::atomic<int> controlled{0};
  std::atomic<int> shown{0};
  std::atomic<int> skipped{0};
  std::atomic<int> ended{0}; ///< Of control, the way to the screen, and the screen.
};

// ─── The sensors, on threads of their own ─────────────────────────────────────

Task<void> sensor(Kind kind, std::chrono::milliseconds period, Samples to, Counts &counts) {
  const auto begin = Clock::now();
  for (auto next = begin; next - begin < kRun;) {
    const auto t = Clock::now() - begin;
    const bool silent = kind == kGps && t > 700ms && t < 1200ms;
    const double seconds = std::chrono::duration<double>(t).count();
    const double value = kind == kImu ? kSpeed : kind == kGps ? kSpeed * seconds : 100 - kSpeed * seconds;
    if (!silent && !co_await to->send({kind, counts.sent[kind]++, Clock::now(), value})) break;
    // To a time and not for a time: otherwise the period would become longer by what the work takes.
    next += period;
    const auto wait = next - Clock::now();
    if (wait > 0ms) co_await sleep(wait);
  }
  to->close();
}

// ─── N to 1 ───────────────────────────────────────────────────────────────────

Task<void> fuse(Stream<Sample> samples, std::shared_ptr<AsyncChannel<Pose>> poses, Counts &counts) {
  std::array<int, kKinds> expected{};
  double position = 0;
  double ahead = 0;
  auto moved_until = Clock::now();
  SignalWatch gps({kGpsTimeout}, [&](const SignalWatch::Change &c) {
    ++(c.lost ? counts.gps_lost : counts.gps_back);
    if (c.lost) println("nothing from the GPS for {} ms: going on without it", kGpsTimeout.count());
    else println("the GPS is back");
  });

  while (auto s = co_await samples.next()) {
    ++counts.received[s->kind];
    if (s->number != expected[s->kind]++) ++counts.out_of_order;

    switch (s->kind) {
    case kGps:
      position = s->value;
      moved_until = s->taken;
      gps.seen(0, s->taken);
      break;
    case kCamera: ahead = s->value; break;
    default:
      // Samples of different sensors may come a little out of the order in which they were taken.
      if (s->taken > moved_until) {
        position += s->value * std::chrono::duration<double>(s->taken - moved_until).count();
        moved_until = s->taken;
      }
      gps.look(s->taken);
      if (!co_await poses->send({s->number, s->taken, position, ahead, !gps.is_lost(0)})) co_return;
    }
  }
  poses->close();
}

// ─── 1 to N ───────────────────────────────────────────────────────────────────

Task<void> to_screen(Stream<Pose> poses, Screen screen, Counts &counts) {
  while (auto p = co_await poses.next())
    if (!screen->try_send(*p)) ++counts.skipped;
  screen->close();
  ++counts.ended;
}

Task<void> show(Screen screen, Counts &counts) { // slow, on another thread
  while (co_await screen->recv()) {
    ++counts.shown;
    co_await sleep(20);
  }
  ++counts.ended;
}

Task<void> control(Stream<Pose> poses, Counts &counts, std::vector<double> &latency) {
  int expected = 0;
  while (auto p = co_await poses.next()) {
    if (p->number != expected++) ++counts.out_of_order;
    ++counts.controlled;
    latency.push_back(std::chrono::duration<double, std::micro>(Clock::now() - p->taken).count());
  }
  ++counts.ended;
}

Task<void> center(Dispatcher &d, std::vector<Stream<Sample>> sensors, Screen screen, Counts &counts, std::vector<double> &latency) {
  auto [poses, channel] = make_stream<Pose>(64);
  d.spawn(fuse(stream_merge(std::move(sensors)), std::move(channel), counts));
  auto [for_control, for_screen] = std::move(poses).tee();
  d.spawn(to_screen(std::move(for_screen), std::move(screen), counts));
  co_await control(std::move(for_control), counts, latency);
}

int main() {
  Counts counts;
  std::vector<double> latency;
  latency.reserve(4096);

  Dispatcher fusion(1);
  Dispatcher devices(2);
  // fusion.set_busy_poll(2ms) would make the way to control() several times shorter, for one CPU that never rests.
  std::jthread fusion_thread([&] { fusion.run(); });
  std::jthread device_threads([&] { devices.run(); });

  auto [imu, imu_in] = make_stream<Sample>(64);
  auto [camera, camera_in] = make_stream<Sample>(64);
  auto [gps, gps_in] = make_stream<Sample>(64);
  const auto screen = std::make_shared<AsyncChannel<Pose>>(8);

  fusion.spawn(center(fusion, {std::move(imu), std::move(camera), std::move(gps)}, screen, counts, latency));
  devices.spawn_on(1, show(screen, counts));
  devices.spawn_on(0, sensor(kImu, 1ms, std::move(imu_in), counts));
  devices.spawn_on(1, sensor(kCamera, 33ms, std::move(camera_in), counts));
  devices.spawn_on(0, sensor(kGps, 50ms, std::move(gps_in), counts));

  // When the sensors end their channels are closed, and one after the other everything behind them ends.
  const auto deadline = Clock::now() + 30s;
  while (counts.ended < 3 && Clock::now() < deadline) std::this_thread::sleep_for(5ms);
  fusion.stop();
  devices.stop();
  fusion_thread.join();
  device_threads.join();

  bool ok = counts.ended == 3 && counts.out_of_order == 0 && counts.controlled == counts.sent[kImu] &&
            counts.shown + counts.skipped == counts.controlled && counts.gps_lost > 0 && counts.gps_back > 0;
  const std::array names{"IMU", "camera", "GPS"};
  for (size_t k = 0; k < kKinds; ++k) {
    println("{}: {} sent, {} received", names[k], counts.sent[k].load(), counts.received[k].load());
    ok = ok && counts.sent[k] == counts.received[k];
  }
  println("control got {} poses, the screen showed {} and missed {}", counts.controlled.load(), counts.shown.load(),
          counts.skipped.load());
  if (!latency.empty()) {
    std::ranges::sort(latency);
    println("from the IMU to control: p50 {:.0f} us, p99 {:.0f} us", latency[latency.size() / 2],
            latency[latency.size() * 99 / 100]);
  }
  println("{}", ok ? "nothing lost, everything in order" : "SOMETHING IS WRONG");
  return ok ? 0 : 1;
}
