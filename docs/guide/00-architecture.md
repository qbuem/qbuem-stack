<!-- cpp-all:
struct Reading { int sensor; double value; };
inline Reading corrected(Reading r) { return r; }
struct Show { std::atomic<double> &shown; Result<void> init() { return {}; } Step<Result<void>> sink(const Reading &r) { shown = r.value; return Result<void>{}; } };
struct Sensors { Result<void> init() { return {}; } Task<std::optional<Reading>> next() { co_return std::nullopt; } };
-->
# How it is built

The parts lie on top of each other, and each can be used without those above it. A program that only wants the shared memory
does not start a web server.

```mermaid
%% title: What stands on what. An arrow means "uses"
flowchart TD
  app[App: HTTP,<br/>WebSocket, gRPC] --> disp[Dispatcher:<br/>several threads]
  pipe[Pipelines,<br/>graphs, streams] --> chan[Channels in<br/>the process]
  shmp[SHMSource,<br/>SHMSink] --> shm[Shared memory<br/>between processes]
  video[Video] --> pool[OffloadPool: threads<br/>that may block]
  accel[Neural<br/>networks] --> react
  chan --> react[Reactor: one thread, its sockets and timers]
  disp --> react
  shm --> react
  react --> os([kqueue, epoll or io_uring])
```

## Four ideas

**A thread does not wait, a coroutine does.** Each thread has one reactor. A coroutine that has to wait for a socket, a timer or a
channel goes to sleep, and its thread goes on with another one. So a few threads are enough for thousands of connections.
See [Tasks and threads](02-core-and-async.md), and for the idea behind it [Concepts](14-concepts.md).

**Data stays on its thread.** A connection, its buffers and its timers belong to one thread, so they need no lock. Between threads there are
channels, between processes the same in shared memory.

**Everything has a limit.** Channels, pools and queues have a fixed size. If somebody is too slow, those before it wait, or are told
that there is no room. The memory does not fill up.

**Errors are values.** What can go wrong in normal operation returns a `Result<T>`, which is `std::expected<T, std::error_code>`.
Exceptions are for mistakes in the program.

## The kernel below

A program does not see which system it runs on. All that the reactors have in common, that is timers, order and callbacks, is in one
class, and only the calls of the kernel are in the others. The same tests run on all three.

```mermaid
%% title: The reactor of each system. An App and a Dispatcher have one for each thread
classDiagram
  class Reactor {
    <<interface>>
    +register_event(fd, type, callback)
    +register_timer(delay, callback)
    +post(function)
    +set_busy_poll(time)
    +poll(timeout)
  }
  class ReactorBase {
    +timers, posts, signals, order
    +arm(), disarm(), wait()
  }
  Reactor <|-- ReactorBase
  ReactorBase <|-- KqueueReactor
  ReactorBase <|-- EpollReactor
  ReactorBase <|-- IOUringReactor
```

| What | macOS | Linux |
| :-- | :-- | :-- |
| sockets, timers | kqueue | epoll, or io_uring on request |
| waking another thread | an event of kqueue | an eventfd |
| shared memory | `shm_open()` | the same |
| waking another process | a named pipe | the same |
| cameras | AVFoundation | V4L2 |
| neural networks | Metal, Core ML, own loops for the CPU | own loops for the CPU |
| H.264, H.265 | VideoToolbox | not by itself |

## From a sensor to a browser

A typical program with all of it: one process reads devices, another one decides and shows. If one of them crashes, the other goes on.

```mermaid
%% title: Two processes and a browser. The ring in shared memory lies between them
flowchart LR
  subgraph one [Process that measures]
    dev([Sensors]) --> clean[correct]
    clean --> out[SHMSink]
  end
  subgraph two [Process that decides]
    in[SHMSource] --> judge[decide]
    judge --> web[App]
  end
  out --> ring[(readings)]
  ring --> in
  web --> br([Browser])
```

The first process:

```cpp
auto measuring() {
  return PipelineBuilder<Reading>{}
      .with_source(Sensors{}) // a class of yours that reads the devices
      .add<Reading>(corrected)
      .with_sink(shm::SHMSink<Reading>("readings"))
      .build();
}
```

The second one:

```cpp
auto deciding(std::atomic<double> &shown) {
  return PipelineBuilder<Reading>{}
      .with_source(shm::SHMSource<Reading>("readings"))
      .add<Reading>(corrected)
      .with_sink(Show{shown}) // a class of yours, and a handler of the App gives it to browsers
      .build();
}
```

How such a class looks: [Beginning and end](03-pipeline.md#beginning-and-end). A complete program of this kind is
[`fusion_station`](https://github.com/qbuem/qbuem-stack/tree/main/examples/10-apps/fusion_station).

## Which part for which task

| You want to | Take | Chapter |
| :-- | :-- | :-- |
| answer HTTP requests | `App` | [HTTP](04-http-and-server.md) |
| do several things while waiting | `Task`, `TaskGroup`, `Dispatcher` | [Tasks](02-core-and-async.md) |
| do the same for many items, one by one or several at once | `for_all()`, `try_all()` | [Tasks](02-core-and-async.md#the-same-for-many-items-so-many-at-once) |
| do work in steps with different speeds | `StaticPipeline`, `PipelineGraph` | [Pipelines](03-pipeline.md) |
| bring together signals with rates of their own | `stream_align()`, `SignalWatch` | [Signals](12-signals.md) |
| exchange data with another process of the machine | `SHMChannel` and its relatives | [Shared memory](11-shared-memory.md) |
| talk to another machine | `TcpStream`, `UdpSocket`, `FetchClient` | [Network](06-net-io-shm.md) |
| compute a neural network | `accel::Engine` | [Neural networks](09-accelerators.md) |
| read a camera, show and record it | `video::Source`, `video::Live`, `video::Recorder` | [Video](10-video.md) |
