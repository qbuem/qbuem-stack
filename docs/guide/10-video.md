# Pictures and video

Link to `qbuem-stack::video`, and to `qbuem-stack::video-web` for the browser. Cameras, files, pipes and other processes
give the same `video::Frame`; what comes after them does not know the difference.

| `video::open()` | |
|---|---|
| `/dev/video0` | Linux, V4L2. The pictures stay where the driver writes them |
| `camera:`, `camera:1`, `camera:NAME` | the cameras of the machine, macOS and Linux |
| `clip.y4m`, `clip.mjpeg`, `-` for the standard input | everywhere |
| `clip.mp4`, `clip.mov` | macOS, which decodes them |
| `shm:NAME` | another process on this machine |
| `pattern:` | a test picture |
| `rtsp://`, `http://`, `srt://` and others; `mkv`, `webm`, `ts`, `mp4` ... | not by itself: with `add_opener()`, or a program that writes to a pipe |

**What has been tried.** The V4L2 part is tested against a driver that is made up, which also misbehaves; no real camera on
Linux has been connected yet. On macOS the built-in camera of a MacBook has been tried, with 640 x 480, 1280 x 720 and
1920 x 1080 at 30 pictures a second. A picture was about 0.1 s old when it came, and as old with nothing but the functions of
Apple: that is the camera. macOS asks for permission the first time, and `start()` waits for the answer.

## What a camera can do

`modes()` tells the sizes, the pixels and how many pictures in a second, without switching the camera on. One of them can be opened as
it is:

```cpp
#include <qbuem/video/source.hpp>

#include <print>

Result<video::SourcePtr> choose() { // may take a second: not in a reactor
  const auto modes = video::modes("camera:");
  if (!modes) return std::unexpected(modes.error());
  for (const auto &m : *modes) std::println("{}", m); // 1280x720 nv12 15-30 fps
  for (const auto &m : *modes)
    if (m.format.width <= 1280 && m.has(30)) return video::open("camera:", m.options(30)); // the largest are first
  return video::open("camera:"); // whatever it has
}
```

What you ask for in `Options` is a wish, and the camera takes the nearest that it can do. What has become of it is in `format()` and, after
`start()`, in `fps()`. The camera of a MacBook has nothing below 15 fps: to look at fewer pictures, skip some of them. What can be
changed while it runs, such as the exposure, is in [`controls()`](#control).

If a mode has `rates`, the camera can do only these; otherwise all from `min_fps` to `max_fps`.

| | Before `open()` | After `start()` |
|---|---|---|
| which cameras there are | `cameras()` | `name()` |
| size and pixels | `modes()` | `format()` |
| pictures in a second | `modes()` | `fps()` |
| exposure, focus, gain ... with range and choices | | `controls().list()` |

### Something else in the place of the camera

Take the name from the command line or a file with settings, and the program runs with any source: `camera:`, `pattern:`, `clip.y4m`, or one of
your own, for which `add_opener()` is asked first, even for `camera:`. `modes()` knows them all: what is no camera has one mode.

A camera leaves out what a program is too slow for. A file does not, unless you say `skip_late`. With it a recording is as good as a camera to
find out what a program does under load, and it is the same each time:

```cpp
#include <qbuem/video/source.hpp>

Result<video::SourcePtr> input(const std::string &what) {
  return video::open(what, {.loop = true, .skip_late = true}); // a camera does not look at these two
}
```

| A file, or one picture | |
|---|---|
| once | nothing to say |
| three times | `.times = 3` |
| for ever | `.loop = true`, and the control `loop` while it runs |
| once, and then the last picture stays | `with_standby()` with `Show::Last` and `.at_end = true` |

### A camera that is pulled out

For a program that runs for a long time, use `open_always()` in the place of `open()`. It gives pictures until `stop()`: when the camera fails it
opens it again, and until then the pictures are black. The program may also start before there is a camera.

```cpp
#include <qbuem/video/source.hpp>

Task<void> watch() {
  auto camera = video::open_always("camera:", {.width = 1280, .height = 720, .fps = 30});
  if (!camera) co_return; // there is no such thing as this name
  while (auto frame = co_await (*camera)->next())
    if (!frame->standby) std::println("{}", frame->number); // one from the camera
}
```

`Frame::standby` tells the two apart, also after filters and in another process. `Detector` and `Motion` find nothing in such a picture and do
not look at it. What is wrong is in `error()` as long as there is no camera: on macOS, for example, that nobody has allowed it.

| Instead of black | `StandbyOptions` |
|---|---|
| the last picture | `.show = StandbyOptions::Show::Last` |
| one of your own, such as "no signal" | `.picture` |
| sooner or later than after half a second | `.after` |

It is made of two parts that can also be used alone: `reconnecting()` opens again, and `with_standby()` gives the other pictures.

```mermaid
%% title: The parts of video, and how they are mostly joined
flowchart LR
  src([Source]) -->|Frame| fil[Chain of filters]
  fil --> det[Detector]
  det --> enc[LiveEncoder]
  enc --> live[Live: profiles]
  live --> web([Browsers])
  live --> rec[Recorder]
  rec --> mp4[(MP4)]
```

```mermaid
%% title: What can be replaced by something of your own
classDiagram
  class Source {
    <<interface>>
    +start(), stop()
    +next()
    +controls()
  }
  class Filter {
    <<interface>>
    +operator()(frame)
    +controls()
  }
  class Encoder {
    <<interface>>
    +encode(frame, packet)
    +want_key()
    +controls()
  }
  class Controls {
    <<interface>>
    +list(), get(), set()
  }
  Source --> Controls
  Filter --> Controls
  Encoder --> Controls
  Filter <|-- Resize
  Filter <|-- Blur
  Filter <|-- Chain
  Source <|-- FakeSource
  Controls <|-- Panel
```

## In a pipeline

```cpp
#include <qbuem/pipeline/static_pipeline.hpp>
#include <qbuem/video/filter.hpp>
#include <qbuem/video/stream.hpp>

struct Scene {
  video::Frame frame;
  video::Motion::Seen motion;
};

int main() {
  auto source = video::open("pattern:", {.width = 640, .height = 480}); // may take a second: not in a reactor
  if (!source) return 1;

  video::Chain chain;
  chain.add<video::Resize>("size", 320, 240).add<video::Adjust>("light").add<video::Blur>("blur", 1);
  OffloadPool threads(2); // after the chain: its threads must end before the chain does
  video::Motion motion;
  video::Broadcast live;
  video::Streamer streamer(video::jpeg_encoder(80), live, threads);

  auto pipeline = pipeline_builder<video::Frame>()
                      .with_source(video::from(*source), 2)
                      .add(video::through(chain, threads), {.channel_cap = 2}) // in a thread of its own
                      .add([&](video::Frame f) -> Result<Scene> {
                        const auto seen = motion(f);
                        if (!seen) return std::unexpected(seen.error());
                        return Scene{.frame = streamer(std::move(f)), .motion = *seen};
                      }, {.channel_cap = 2})
                      .build();
  return 0; // pipeline.start(dispatcher), and so on
}
```

- A `Frame` is a handle. To copy it, or to give it to two branches, copies no pixels. Its memory goes back when the last
  handle is gone, so a stage that keeps pictures takes them from the camera: see `Options::buffers`.
- To change a picture, it must be `unique()`. Filters look at that themselves, and take other memory if it is not.
- To draw what has been found there are `draw_rect()`, `fill_rect()` and `draw_text()`. A line of 40 letters and a frame take 9 µs in
  a picture of 1920 x 1080.
- `Motion` also sees the noise of a camera, as single spots: ignore a very small `share`.
- Keep the channels short. What waits in them gets old. By default a camera gives only its newest picture.
- For a neural network there is `video::ToTensor`, which writes into the input of an
  [`accel::Engine`](09-accelerators.md).
- A network is slower than a camera. With `Beside` (in `pipeline/join.hpp`) no picture waits for it, and each gets the latest answer; with a
  `PipelineGraph` and `Gather` each waits for its own. `watch_station_example` does both. In it, the pictures of 1280 x 720 came to the encoders
  0.5 ms after they were taken with `Beside`, with answers from the picture before, and 1.1 ms with `Gather`; p99 0.5 and 1.3 ms, with a very
  small network on the GPU of an M1 Pro.
- For a filter on a GPU, or your own, derive from `video::Filter`.
- `video::reconnecting()` opens a source again when it fails, and sets again what had been set. With `at_end` also when
  the other process has ended.

## Control

Whatever can be changed is a `Control` with a name and a range. A `Panel` has those of all parts, and takes text:

```cpp
#include <qbuem/video/filter.hpp>
#include <qbuem/video/source.hpp>

std::string control(video::Source &camera, video::Chain &chain) {
  video::Panel panel;
  panel.add("camera", camera.controls());
  panel.add("picture", *chain.controls());
  (void)panel.set("picture.blur.on", "off");           // from anything that has text
  (void)panel.command("set picture.light.gamma 1.4");  // a console
  return panel.json();                                 // a page
}
```

`video::serve()` puts it on the web, together with the live picture:

```cpp
#include <qbuem/video/web.hpp>

void web(App &app, video::Panel &panel, video::Broadcast &live) {
  // Everybody who can reach the port could look and change things. Here, only who is on this machine:
  app.use("/video", [](const Request &req, Response &res) {
    if (req.remote_addr() == "127.0.0.1") return true;
    res.status(403);
    return false;
  });
  video::serve(app, "/video", panel, &live);
}
```

```sh
curl http://127.0.0.1:8080/video/controls
curl -X PUT -d 0.3 http://127.0.0.1:8080/video/controls/picture.light.brightness
```

`GET /video/stream` is MJPEG: any browser shows it in an `<img>`, with little delay and a lot of data (640 x 480: about
16 KiB for each picture). A viewer that is too slow misses pictures, and holds up nobody. For more than a few viewers:

## Live, for many

`video::Live` has the same pictures in several **profiles**, each with its codec, size, rate and bitrate. A viewer gets the best
one that it can play and that its connection can take, and another one when that changes. A profile that nobody looks at is not
compressed.

```cpp
#include <qbuem/video/live.hpp>
#include <qbuem/video/web_live.hpp>

int main() {
  video::Live live({{.name = "high", .codec = video::Codec::H265, .height = 1080, .fps = 30, .kbps = 2800, .most_viewers = 200},
                    {.name = "low", .codec = video::Codec::H265, .height = 360, .fps = 15, .kbps = 350},
                    {.name = "old", .codec = video::Codec::H264, .height = 720, .kbps = 2000},
                    {.name = "any", .codec = video::Codec::Jpeg, .height = 480, .fps = 10}},
                   {.most_mbps = 700}); // or video::usual_profiles(), or profile_of("name=high codec=h265 height=1080 ...")
  OffloadPool threads(4);
  video::LiveEncoder encoder(live, threads); // a stage: Frame in, the same Frame out

  App app;
  video::serve_live(app, "/live", live);     // http://localhost:8080/live/ is a player
  return 0;                                  // app.listen(8080)
}
```

**Which profile?** The player says what it can decode and how many lines it can show. The first profile that it can decode says
which codec it gets, so put the best codec first. Of the profiles with that codec it begins with the smallest that has enough
lines, or with a smaller one if there is no room. `join profile=low` asks for one and stays there.

```mermaid
%% title: Which profile a viewer has: trouble leads down, a quiet time up
stateDiagram-v2
  state "high<br/>1080 lines" as high
  state "mid<br/>720 lines" as mid
  state "low<br/>360 lines" as low
  high --> mid: answers come late
  mid --> low: still late after 2 s
  low --> mid: 10 s without trouble
  mid --> high: 10 s without trouble
```

**Slow connections.** The player answers. If answers come 0.4 s later than usual, nothing more is sent until it has caught up,
and it goes one profile down, always with a key. After 10 s without trouble it tries the one above; if that was too much, the next
try is after 20 s, and so on up to 160 s. Tried with a connection held at 100 KB/s: from 2 Mbps to 0.5 Mbps after 2.6 s, 30
pictures a second from then on, and up again 3 s after the limit was gone.

**How many viewers?** `most_viewers` for each profile, and `most_mbps` for all together. When all want more than that, every
bitrate goes down, to a half at most, and after that nobody else is let in. Count the network, not the processor: 1 Gbit/s, used to
70 %, is 350 viewers with 2 Mbps or 1400 with 0.5.

**While it runs.** `live.controls()` has `high.kbps`, `high.fps`, `high.on`, `high.most_viewers`, `all.most_mbps` and the measured
`high.kbps_now`, `high.viewers`; put them into a `Panel`. `live.json()` has all numbers.

**Browsers** decode everything but JPEG with WebCodecs, which they have only for pages from `https:` or from `localhost`.
From another machine without TLS the player shows the JPEG profile. `web_live.hpp` describes the messages for players of your own.

### Viewers in other processes

```mermaid
%% title: One process has the camera and compresses, others serve the viewers
flowchart LR
  subgraph a [Process with the camera]
    cam([Camera]) --> enc[LiveEncoder]
    enc --> so[SharedLiveOutput]
  end
  subgraph b [Processes that serve]
    s1[SharedLive]
    s2[SharedLive]
  end
  so --> ring[(shared memory)]
  ring --> s1
  ring --> s2
  s1 --> v1([viewers])
  s2 --> v2([viewers])
```

```cpp
#include <qbuem/video/shared_live.hpp>
#include <qbuem/video/web_live.hpp>

/// Where the camera is. Compresses once for all of them.
void camera_process(video::Live &live, Dispatcher &d, std::optional<video::SharedLiveOutput> &out) {
  if (auto o = video::SharedLiveOutput::create("front", live)) d.spawn(out.emplace(std::move(*o)).run());
}
/// Each one that serves.
Task<void> web_process(video::SharedLive &in) { // from video::SharedLive::open("front")
  // video::serve_live(app, "/live", in.live());
  if (auto r = co_await in.run(); !r) co_return; // the other one has come back with other profiles: open it again
}
```

What the viewers of all processes look at is what gets compressed. If the one with the camera is killed, viewers keep their
connections and go on when it is back; this was tried with `kill -9`.

### Codecs

`video::make_encoder()` has JPEG everywhere, and H.264 and H.265 on macOS with VideoToolbox. The library depends on nothing, so it has no
others: on Linux that is JPEG only. `video::add_encoder()` takes one of your own, and `video::add_opener()` a source.
Both only need a class with few functions.

Middle of 90 pictures with some noise, each a little different, at 0.5, 2 and 4 Mbps for the three sizes (`bench_video`):

| ms for a picture | 640 x 360 | 1280 x 720 | 1920 x 1080 | |
|---|---|---|---|---|
| H.264, VideoToolbox | 3.9 | 8.6 | 5.9 | macOS, M1 Pro |
| H.265, VideoToolbox | 4.3 | 9.5 | 6.7 | |

### What it takes

`media_server_example` on an M1 Pro, 2 threads for the network, viewers on the same machine, a noisy film with 1280 x 720 and 30
pictures a second. The age is from when the picture was taken until the viewer had all of it, encoding included. Measured over 4 s:

| Viewers | | Sent | Processor | Age p50, p99 | Pictures |
|---|---|---|---|---|---|
| 1 | H.264, 2 Mbps | 2 Mbps | | 9, 9 ms | all |
| 500 | | 1.0 Gbps | 18 % of a core | 13, 17 ms | all |
| 2000 | | 4.0 Gbps | 67 % | 16 to 19, 25 to 46 ms | all |
| 2500, and 1500 refused | `most_mbps=2500`, 1 Mbps each | 2.5 Gbps | 87 % | 20, 34 ms | all |
| 4000 | H.264, 0.5 Mbps | 2.0 Gbps | 121 % | 27, 51 to 146 ms | 96 to 99 % |
| 300 | JPEG, 480 lines | 2.3 Gbps | 25 % | 6, 11 ms | 99 % |

**Set `most_mbps`** to what your network can take. Without it, 4000 viewers who all began with 2 Mbps were too much for the network
memory of this machine, which the viewers were on as well. Most went down to 0.5 Mbps, but they got only 12 to 20 pictures a second,
and that had not become better after 30 s.

Memory: 42 MB with one viewer, encoder included, and about 8 KB for each more. A process that only passes pictures on had 15 MB.

## Recordings

```cpp
#include <qbuem/video/record.hpp>

void keep(video::Live &live, OffloadPool &threads, Dispatcher &d) {
  static video::Recorder recorder(live, threads, {.directory = "/var/recordings", .profile = "high", .before = 5s, .after = 10s,
                                                  .most_bytes = 20'000'000'000});
  d.spawn([]() -> Task<void> {
    if (const auto r = co_await recorder.run(); !r) std::println("{}", r.error().message());
  }());
}
// recorder.trigger("door"); from any thread: a file that begins 5 s ago
```

```mermaid
%% title: A recording begins before its trigger
sequenceDiagram
  participant L as Live
  participant R as Recorder
  participant F as MP4 file
  loop always
    L->>R: pictures, the last seconds stay in memory
  end
  Note over R: trigger("door")
  R->>F: the 5 s before
  L->>R: pictures
  R->>F: pictures, until 10 s after it
  R->>F: end: the file is complete
```

- The files are MP4, with the pictures of a profile as they are: nothing is compressed twice. With `always` there is one file
  after the other, each `piece` long, and no picture is missing between them.
- To have pictures from before a trigger, the profile is compressed all the time, and its last seconds are in memory:
  `before` and up to `key_every` more, with 2 Mbps about 2 MB.
- For a quality of its own make a profile with `most_viewers = 0`. Nobody else can have it, and `Live` does not count the recorder
  for its limits. But with `most_mbps` its bitrate goes down as well when that of all others does.
- If the program dies, the file can be played up to a second or two before. After a loss of power that is up to the file system:
  nothing here calls `fsync()`.
- `most_bytes` deletes the oldest files that a recorder of this profile has made in this directory, and nothing else.
- `Mp4File` is the part that writes, for pictures of your own.

| Codec in MP4 | read back by |
|---|---|
| H.264, H.265 | macOS (AVFoundation), FFmpeg |
| VP8, VP9, AV1, JPEG | FFmpeg. Browsers do not play JPEG in MP4 |

There is no sound. A picture of 8 KB takes 1.6 µs in the mean, by a thread of the pool; the end of a file of ten minutes 0.5 ms (M1 Pro, its SSD).
The file is 0.24 % larger than its pictures.

## To another process

```cpp
#include <qbuem/video/shared.hpp>
#include <qbuem/video/source.hpp>

Task<void> camera_process(video::Source &camera) {
  auto out = video::SharedOutput::create("front", camera.format());
  if (!out) co_return;
  while (auto frame = co_await camera.next()) out->send(*frame); // does not wait
}
```

The other one opens `shm:front`. If it is too slow and there is no room, the oldest picture that it has not taken is dropped, so what it gets next
is never old. Those that it is using stay as they are; if that is all of them, the new one is dropped and `send()` says `false`.

There is one receiver. To write directly into the shared memory, and so copy nothing at
all, take the picture from `SharedOutput::room()`. If one of the two crashes, the other goes on, and what it held is free
again when the next one comes.

## Without a camera

```cpp
#include <qbuem/video/testing.hpp>

Task<int> count(video::SourcePtr camera) { // what you want to test
  (void)camera->controls().set("exposure", 50);
  int n = 0;
  while (auto frame = co_await camera->next()) ++n;
  co_return n;
}

Task<bool> test() {
  auto camera = std::make_shared<video::FakeSource>();
  camera->push_pattern(3);
  camera->fail(std::errc::no_such_device); // the cable is pulled out
  const int n = co_await count(camera);
  co_return n == 3 && camera->controls().get("exposure") == 50 && camera->error() == std::errc::no_such_device;
}
```

| Instead of | |
|---|---|
| a camera | `FakeSource`, or `pattern:` |
| the kernel of Linux below the V4L2 source | a `Kernel` of your own, which answers to `ioctl()` |
| waiting | `ManualClock` from `core/time_source.hpp`, in `Options::time` and `ReconnectOptions::time` |
| a browser | `Broadcast::subscribe()` |

## What it costs

Apple M1 Pro, one thread, the middle of 60 to 200 runs with `bench_video`; NV12 unless it says otherwise.

| | 640 x 480 | 1920 x 1080 |
|---|---|---|
| YUYV to NV12 | 0.03 ms | 0.17 ms |
| to RGB | 0.18 ms | 1.3 ms |
| from RGB | 0.34 ms | 2.2 ms |
| half the size | 0.01 ms | 0.06 ms |
| `ToTensor`, 3 x 224 x 224 | 0.30 ms | 0.43 ms |
| `Adjust` | 0.14 ms | 0.89 ms |
| `Blur` | 0.33 ms | 2.1 ms |
| `Motion` | 0.08 ms | 0.53 ms |
| JPEG, quality 80 | 0.78 ms | 5.5 ms |
| decode it | 0.35 ms | 2.4 ms |

A picture from a pool, a second handle to it, and both given back: 31 ns. From one thread to another through shared
memory, 1920 x 1080 written in place, one every 2 ms: p50 48 µs and p99 1.1 ms if the receiver sleeps meanwhile, p50 3.5 µs
and p99 43 µs with `set_busy_poll()`. We have not compared this with other libraries. All of it is computed by the CPU; for
large pictures at high rates a hardware encoder will do better.

Complete programs: [media_server](https://github.com/qbuem/qbuem-stack/blob/main/examples/10-apps/media_server/media_server_example.cpp),
live for many, [watch_station](https://github.com/qbuem/qbuem-stack/blob/main/examples/10-apps/watch_station/watch_station_example.cpp),
camera, network, decision, drawing, live pictures and recordings in one, and [video_station](https://github.com/qbuem/qbuem-stack/blob/main/examples/10-apps/video_station/video_station_example.cpp).
