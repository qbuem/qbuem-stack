<!-- cpp-all:
struct Sample { int sensor = 0; double value = 0; };
inline void control(const Sample &) {}
inline void show(const Sample &) {}
-->
# Signals

Sensors, cameras and other machines send when they want to: each at a rate of its own, sometimes late, sometimes not at all. This chapter is
about bringing that together and noticing when something is missing.

| You want | Take |
| :-- | :-- |
| all values in one row, as they come | `stream_merge()` |
| every value for several receivers | `tee()` |
| for each value of one signal, those of the others at the same time | `stream_align()`, `Align` |
| to know that a signal has fallen silent | `SignalWatch` |
| the same values once more, later | `Replay` |
| the first of one with the first of the other, whatever the time | `stream_zip()` |

`pipeline/signals.hpp` is for values that carry the time at which they were measured, `Timed<T>`. Take that time where the value comes
in, not where it is used: what waits in a channel gets old. More about this: [Time](14-concepts.md#time).

## Merge and distribute

A `Stream<T>` is the receiving end of a channel. Streams can be joined, split and transformed:

```mermaid
%% title: stream_merge() gives values as they come, tee() gives each of them to both sides
flowchart LR
  a([Sensor A]) --> m[stream_merge]
  b([Sensor B]) --> m
  c([Sensor C]) --> m
  m --> t[tee]
  t --> x[control]
  t --> y[screen]
```

```cpp
Task<void> read_all(Stream<Sample> in, void (*use)(const Sample &)) {
  while (auto s = co_await in.next()) use(*s);
}

void distribute(Dispatcher &threads, std::vector<Stream<Sample>> sensors) { // on a thread of `threads`
  auto good = stream_merge(std::move(sensors)) | stream_filter([](const Sample &s) { return s.value >= 0; });
  auto [first, second] = std::move(good).tee();
  threads.spawn(read_all(std::move(first), control));
  threads.spawn(read_all(std::move(second), show));
}
```

- The slower side of `tee()` determines the speed of both. If one may miss values, let it take them out quickly and pass them on with
  `try_send()`, as [`async_sensors`](https://github.com/qbuem/qbuem-stack/tree/main/examples/05-pipeline/async_sensors) does.
- `stream_map()`, `stream_filter()`, `stream_chunk()`, `stream_scan()`, `stream_take_while()` and `stream_flat_map()` are joined with `|`.
  Each is a coroutine with a channel. For work that fits into one function, a loop is much faster.
- A stream ends when its channel is closed: `make_stream<T>()` gives both.


## What belongs to the same moment

A camera gives 30 pictures per second and the speed comes 100 times. For each picture you want
the speed at that time, not the latest one:

<!-- cpp-top: struct Picture {}; void use(const Picture &, double, double); -->
```cpp
Task<void> together(Stream<Timed<Picture>> pictures, Stream<Timed<double>> speed, Stream<Timed<double>> distance) {
  auto moments = stream_align({.pick = Pick::Between, .most_apart = 20ms, .most_wait = 100ms},
                              std::move(pictures), std::move(speed), std::move(distance));
  while (auto m = co_await moments.next()) {
    if (!m->is_complete()) continue; // nothing within 20 ms from one of them
    use(m->lead, m->other<0>()->value, m->other<1>()->value);
  }
}
```

```mermaid
%% title: Three signals, one moment. The picture leads, the others are looked up at its time
flowchart LR
  cam([Camera<br/>30 per second]) --> al[stream_align]
  sp([Speed<br/>100 per second]) --> al
  di([Distance<br/>20 per second]) --> al
  al -->|"picture, speed, distance"| use[decide]
```

| `pick` | gives |
| :-- | :-- |
| `Pick::Nearest` | the value closest in time |
| `Pick::Before` | the last one that was known then: for switches and modes |
| `Pick::Between` | a value computed from the one before and the one after; types of your own need `interpolate(a, b, part)` |

```mermaid
%% title: Pick::Between: the picture waits until a speed after it is known
sequenceDiagram
  participant C as Camera
  participant S as Speed
  participant A as Align
  participant U as Your code
  S->>A: 10.0 m/s, measured at 30 ms
  C->>A: picture, taken at 33 ms
  Note over A: a later speed may still come
  S->>A: 11.0 m/s, measured at 40 ms
  A->>U: picture with 10.3 m/s, moment 33 ms
```

A picture waits until the other signals have got as far as that, so it is given when the next value of the slowest one has come. If
one falls silent it is not waited for longer than `most_wait`. Set `out_of_order` if the values of *one* signal may overtake each other,
for instance over UDP. `Align` is the same without streams, for a stage with one worker.

## What has fallen silent

`SignalWatch` tells once when a signal is lost and once when it is back:

```mermaid
%% title: SignalWatch, for each signal
stateDiagram-v2
  direction LR
  [*] --> Present
  Present --> Lost: silent for longer than its limit
  Lost --> Present: seen()
```

<!-- cpp-top: void tell(std::size_t signal, bool lost); -->
```cpp
Task<void> watch_them(Dispatcher &threads, std::stop_token stop) {
  static SignalWatch watch({20ms, 200ms}, [](const SignalWatch::Change &c) { // how long each may be silent
    tell(c.signal, c.lost);
  });
  threads.spawn(watch.run(stop)); // sleeps until a limit may be over
  watch.seen(0);                  // for each value, from any thread
  co_return;
}
```

## The same once more

Record what comes in with a `FileSink`, and give it to the same pipeline later, at the pace at which it came,
faster, or without waiting:

```mermaid
%% title: Live and recorded values take the same way, so they lead to the same decisions
flowchart LR
  live([Sensors]) --> dec[decide]
  live --> sink[FileSink]
  sink --> file[(recording)]
  file --> rep[Replay]
  rep -.->|later| dec
  dec --> act([decisions])
```

<!-- cpp-top: Result<Timed<double>> judge(Timed<double> v); -->
```cpp
auto again(std::string file) {
  return PipelineBuilder<Timed<double>>{}
      .with_source(Replay(FileSource<Timed<double>>(file), [](const Timed<double> &v) { return v.at; }, {.speed = 10}))
      .add<Timed<double>>(judge)
      .build();
}
```

`Align` never looks at a clock, and `SignalWatch` does not if you call `look()` with the time of the values instead of `run()`. So
the same values in the same order lead to the same decisions, to the last digit:
[`record_replay`](https://github.com/qbuem/qbuem-stack/blob/main/examples/05-pipeline/record_replay/record_replay_example.cpp) shows that.
Record the values of all signals in one file, because their order among each other counts.

## In a pipeline

A `Stream` can be the source of a pipeline, and the signals can come from [other processes](11-shared-memory.md) as well: `Timed<T>` goes through
shared memory if `T` does, and `steady_clock` is the same for all processes of a machine.

```mermaid
%% title: Signals of several processes, brought together and judged
flowchart LR
  subgraph s [Processes that measure]
    p1([Temperature])
    p2([Pressure])
  end
  p1 --> r1[(ring)]
  p2 --> r2[(ring)]
  r1 --> al[stream_align]
  r2 --> al
  al --> j[decide]
  j --> act([action])
```

Programs to read: [`async_sensors`](https://github.com/qbuem/qbuem-stack/tree/main/examples/05-pipeline/async_sensors),
[`record_replay`](https://github.com/qbuem/qbuem-stack/tree/main/examples/05-pipeline/record_replay),
[`sensor_fusion`](https://github.com/qbuem/qbuem-stack/tree/main/examples/05-pipeline/sensor_fusion),
[`fusion_station`](https://github.com/qbuem/qbuem-stack/tree/main/examples/11-advanced-apps/fusion_station).
