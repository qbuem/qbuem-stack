#pragma once

/**
 * @file qbuem/msg/clock.hpp
 * @brief When was that here? The clocks of other chips and machines, with a bound for the error: `RemoteClock`.
 * @ingroup qbuem_msg
 *
 * Each system counts its time from another moment, and each a little faster or slower. To put a picture of one together with a
 * distance that another has measured, the times have to be those of one clock.
 *
 * @code
 * // On the other one
 * ClockModule clock;
 * door->open("clock", clock_inbox.address());
 * dispatcher.spawn(clock_inbox.serve(clock));
 *
 * // Here
 * RemoteClock front;
 * dispatcher.spawn(front.run(link->address<ClockApi>("clock"), stop));
 * if (auto t = front.here(message.taken)) use(t->time, t->within);  // surely not further away than `within`
 * @endcode
 *
 * It asks for the time again and again. An answer cannot have been written before the question was sent, nor after the answer was
 * there. So each one says between which two values the difference lies, and what is true for all of them together is known best. No
 * assumption that both ways take equally long is needed. What is assumed is `drift`: how much the clocks may run apart.
 *
 * Give it a link of its own if others send much over the same one: whoever waits behind a large message learns less.
 * @{
 */

#include <qbuem/common.hpp>
#include <qbuem/core/cancel.hpp>
#include <qbuem/core/awaiters.hpp>
#include <qbuem/core/task.hpp>
#include <qbuem/msg/inbox.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <utility>

namespace qbuem {

namespace clock_api {
/// What a clock says: nanoseconds since a moment that only it knows.
struct Time {
  int64_t ns; ///< `steady_clock` of the one that answers.
};
/// What time is it?
struct Ask {
  using Answer = Time; ///< Read between question and answer.
};
} // namespace clock_api

/** @brief The messages of a `ClockModule`. */
using ClockApi = Protocol<clock_api::Ask>;

/** @brief Tells others the `steady_clock` of this system. */
struct ClockModule {
  /// The answer.
  clock_api::Time on(clock_api::Ask & /*question*/) const noexcept {
    return {std::chrono::nanoseconds(std::chrono::steady_clock::now().time_since_epoch()).count()};
  }
};

/** @brief The `steady_clock` of another system. See the top of this file. May be asked from any thread. */
class RemoteClock {
public:
  /// Of this system.
  using Time = std::chrono::steady_clock::time_point;
  /// For the settings.
  struct Options {
    /// From one question to the next. The first ones come sooner.
    std::chrono::nanoseconds every = std::chrono::milliseconds(100);
    /// How much the two clocks may run apart, in millionths. Quartzes have less than 100 each, and corrections by NTP come on top.
    double drift = 200;
  };
  /// A time, and how wrong it may be.
  struct Here {
    Time time;                       ///< By our clock.
    std::chrono::nanoseconds within; ///< It is not further away than that.
  };

  RemoteClock() : RemoteClock(Options()) {}
  /// With other settings.
  explicit RemoteClock(const Options &options) : known_(std::make_shared<Known>(options)) {}

  /// Ask until `stop`. It may go on when this object is gone. Copies of it know the same.
  Task<void> run(Address<ClockApi> clock, std::stop_token stop) const { return ask(known_, std::move(clock), std::move(stop)); }

  /// What run() does with an answer: `theirs` was read at some moment between the two.
  void learn(Time sent, int64_t theirs, Time received) const { known_->learn(number(sent), theirs, number(received)); }

  /**
   * @brief When it was here what it was there.
   * @param theirs `steady_clock` of the other system, in nanoseconds.
   * @returns Nothing before the first answer. Without new ones `within` grows, by `drift`.
   */
  [[nodiscard]] std::optional<Here> here(int64_t theirs) const { return known_->here(theirs); }

  /// How often the clock was not what it could have been: the other system was started again.
  [[nodiscard]] uint64_t jumps() const {
    const std::lock_guard lock(known_->mu);
    return known_->jumps;
  }

private:
  static int64_t number(Time t) noexcept { return std::chrono::nanoseconds(t.time_since_epoch()).count(); }

  struct Known {
    explicit Known(const Options &o) : options(o) {}
    void learn(int64_t sent, int64_t theirs, int64_t received) {
      const int64_t lowest = theirs - received;
      const int64_t highest = theirs - sent;
      if (highest < lowest) return;
      const std::lock_guard lock(mu);
      const int64_t apart = drifted(received - at);
      if (is_there && std::max(least - apart, lowest) <= std::min(most + apart, highest)) {
        least = std::max(least - apart, lowest);
        most = std::min(most + apart, highest);
      } else { // the first, or it has begun anew, or was set
        jumps += is_there ? 1 : 0;
        is_there = true;
        least = lowest;
        most = highest;
      }
      at = received;
    }
    std::optional<Here> here(int64_t theirs) const {
      const std::lock_guard lock(mu);
      if (!is_there) return std::nullopt;
      const int64_t ours = theirs - (least + (most - least) / 2);
      return Here{.time = Time(std::chrono::duration_cast<Time::duration>(std::chrono::nanoseconds(ours))),
                  .within = std::chrono::nanoseconds((most - least + 1) / 2 + drifted(std::abs(ours - at)))}; // for old times, and new ones
    }
    [[nodiscard]] int64_t drifted(int64_t ns) const noexcept { return static_cast<int64_t>(static_cast<double>(std::max<int64_t>(ns, 0)) * options.drift * 1e-6) + 1; }

    const Options options;
    mutable std::mutex mu;
    bool is_there = false;
    int64_t least = 0, most = 0; ///< Of theirs - ours, at `at`.
    int64_t at = 0;
    uint64_t jumps = 0;
  };

  static Task<void> ask(std::shared_ptr<Known> known, Address<ClockApi> clock, std::stop_token stop) {
    const auto every = known->options.every;
    for (int n = 0; !stop.stop_requested(); ++n) {
      const Time sent = std::chrono::steady_clock::now();
      try {
        const auto answer = co_await clock.ask(clock_api::Ask{}, std::chrono::seconds(1));
        if (answer) known->learn(number(sent), answer->ns, number(std::chrono::steady_clock::now()));
      } catch (const std::bad_alloc &) {} // NOLINT(bugprone-empty-catch): like one that has not been answered
      const std::chrono::nanoseconds pause = n < 8 ? std::min<std::chrono::nanoseconds>(every, std::chrono::milliseconds(2)) : every;
      const auto nap = std::max<std::chrono::nanoseconds>(pause, std::chrono::microseconds(100));
      bool no_memory = false;
      try {
        if (!co_await with_stop(AsyncSleep(nap), stop)) co_return;
      } catch (const std::bad_alloc &) {
        no_memory = true;
      }
      if (no_memory) co_await AsyncSleep(std::min<std::chrono::nanoseconds>(nap, std::chrono::milliseconds(100))); // needs none
    }
  }

  std::shared_ptr<Known> known_;
};

} // namespace qbuem

/** @} */
