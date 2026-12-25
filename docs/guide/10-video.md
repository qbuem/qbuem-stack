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

**What has been tried.** The V4L2 part is tested against a driver that is made up, which also misbehaves; no real camera on
Linux has been connected yet. On macOS the built-in camera of a MacBook has been tried, with 640 x 480, 1280 x 720 and
1920 x 1080 at 30 pictures a second. A picture was about 0.1 s old when it came, and as old with nothing but the functions of
Apple: that is the camera. macOS asks for permission the first time, and `start()` waits for the answer.
**What is missing.** H.264 on Linux, RTSP, WebRTC, V4L2 with several planes in separate memory, and colours by BT.709.
Let another program do it, and read from it: `ffmpeg -i rtsp://... -f yuv4mpegpipe - | your_program`; or give
`video::add_opener()` a source of your own.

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

  OffloadPool threads(2);
  video::Chain chain;
  chain.add<video::Resize>("size", 320, 240).add<video::Adjust>("light").add<video::Blur>("blur", 1);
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
- `Motion` also sees the noise of a camera, as single spots: ignore a very small `share`.
- Keep the channels short. What waits in them gets old. By default a camera gives only its newest picture.
- For a neural network there is `video::ToTensor`, which writes into the input of an
  [`accel::Engine`](09-accelerators.md).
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
16 KiB for each picture). Derive from `video::Encoder` for something smaller; the interface knows pictures that depend on
others. A viewer that is too slow misses pictures, and holds up nobody.

## To another process

```cpp
#include <qbuem/video/shared.hpp>
#include <qbuem/video/source.hpp>

Task<void> camera_process(video::Source &camera) {
  auto out = video::SharedOutput::create("front", camera.format());
  if (!out) co_return;
  while (auto frame = co_await camera.next()) out->send(*frame); // false: nobody there, or too slow
}
```

The other one opens `shm:front`. There is one receiver. To write directly into the shared memory, and so copy nothing at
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
| waiting | `ManualClock`, in `Options::time` and `ReconnectOptions::time` |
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

A complete program: [video_station](https://github.com/qbuem/qbuem-stack/blob/main/examples/11-advanced-apps/video_station/video_station_example.cpp).
