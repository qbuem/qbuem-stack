# qbuem-stack

A C++23 library for servers and data pipelines, built on coroutines. HTTP, WebSocket and gRPC on one port, pipelines between threads, shared memory
between processes, neural networks and video. It needs the standard library and the operating system, and nothing else.

```cpp
#include <qbuem/qbuem_stack.hpp>

using namespace qbuem;

int main() {
  App app; // a thread per CPU

  app.get("/hello/:name", [](const Request &req, Response &res) {
    res.body("Hello " + std::string(req.param("name")));
  });

  app.get("/slow", [](const Request &, Response &res) -> Task<void> {
    co_await sleep(100); // the thread serves others meanwhile
    res.body("done");
  });

  return app.listen(8080) ? 0 : 1;
}
```

[Getting started](../guide/01-getting-started.md) · [Concepts](../guide/14-concepts.md) · [A whole service](../guide/13-web-to-worker.md) ·
[Monolith or services](../guide/16-architecture.md) ·
[Is it enough for you?](../guide/18-fit.md) ·
[Which part for which task](../guide/00-architecture.md#which-part-for-which-task) ·
[All classes and functions](api/)

## What it does

```mermaid
%% title: One program that uses most of it
flowchart LR
  subgraph m [Measuring process]
    s([Sensors]) --> p1[Pipeline]
  end
  subgraph d [Deciding process]
    al[Signals of<br/>one moment] --> ne[Neural<br/>network]
    ne --> dec[Decision]
    dec --> app[HTTP,<br/>video]
  end
  p1 --> r[(shared<br/>memory)]
  r --> al
  app --> b([Browser])
```

<div class="cards">
<div>

### [Pipelines](../guide/03-pipeline.md)

Work in steps, each with its own workers. Branches, joins, retries, windows, and steps that are replaced while it runs.

</div>
<div>

### [Shared memory](../guide/11-shared-memory.md)

Messages, broadcasts, and questions with answers between processes. Any of them may be killed, and the others go on.

</div>
<div>

### [Signals](../guide/12-signals.md)

What was measured at the same moment, what has fallen silent, and a recording that leads to the same decisions.

</div>
<div>

### [HTTP, WebSocket, gRPC](../guide/04-http-and-server.md)

HTTP/1.1 and HTTP/2 without TLS on one port, middlewares, static files, server-sent events, and a client.

</div>
<div>

### [Tasks and threads](../guide/02-core-and-async.md)

Coroutines on kqueue, epoll or io_uring, with timeouts, cancellation, timers and threads for work that blocks.

</div>
<div>

### [Neural networks](../guide/09-accelerators.md)

CPU, GPU and NPU with the same code. Deadlines, and models that are replaced while everything runs. GPU and NPU on macOS.

</div>
<div>

### [Pictures and video](../guide/10-video.md)

Cameras, filters, detection, recordings, and live pictures whose quality follows the connection of each viewer.

</div>
<div>

### [Access and secrets](../guide/05-crypto-and-security.md)

Password hashes, encryption, JWTs. Tested against the vectors of the standards. Not audited by anybody outside.

</div>
<div>

### [Settings, databases, tracing](../guide/08-db-tracing-config.md)

Configuration, a connection pool for drivers, spans for OpenTelemetry, numbers for Prometheus.

</div>
</div>

## What it costs

A few of the [measurements](../performance.md): medians, on Linux in a virtual machine on an Apple M1 Pro, over loopback, without a network.
Your numbers will be others.

| | p50 |
| :-- | --: |
| An HTTP/1.1 request, there and back, client included, on one CPU | 3.2 µs |
| Two processes over `SHMChannel`, there and back, both spin on a CPU of their own | 0.17 µs |
| The same if both sleep until they are woken | 24 µs |
| One item through a pipeline with four plain steps, in one thread | 0.17 µs |
| The same with four threads that sleep | 45 µs |

The difference between the lines is where the threads are, and whether they may [occupy a CPU](../guide/02-core-and-async.md#low-latency) while they wait.

## Is it for you?

**Good for** services in your own network that must answer quickly and use little memory; programs that combine a server with real-time
work, such as sensors, simulation or games; processes on one machine that exchange a lot; projects that cannot bring in other libraries.

**Choose something else if you need**

- a server with TLS or HTTP/3 in the program itself. There is neither: put a proxy in front
- a framework that many others have run for years. This one is young, few people use it, and nobody outside the project has audited it
- Windows
- an interface that does not change between major versions

It runs on Linux (x86-64, ARM64) and macOS (Apple silicon), with GCC 13, Clang 18 or a current Xcode.
