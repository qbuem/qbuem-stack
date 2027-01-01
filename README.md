# qbuem-stack

A C++23 library for servers and data pipelines, built on coroutines: HTTP/1.1, HTTP/2, WebSocket and gRPC on one
port, channels and pipelines between threads, shared memory between processes, and the parts below them.
It uses the standard library and the operating system, and nothing else.

Linux (x86-64, ARM64) and macOS (Apple silicon). GCC 13, Clang 18, Apple clang, or newer.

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

  app.ws("/echo", {.on_message = [](auto conn, WsMessage m) { conn->send_text(m.text()); }});

  return app.listen(8080) ? 0 : 1;
}
```

**[Getting started](docs/guide/01-getting-started.md)** · [Guide](docs/guide/README.md) · [Concepts](docs/guide/14-concepts.md) ·
[A whole service](docs/guide/13-web-to-worker.md) ·
[Performance](docs/performance.md) · [Before production](docs/production-checklist.md) ·
[Examples](examples/README.md) · [Changes](CHANGELOG.md)

## Is it for you?

**Good for**

- services in your own network that must answer quickly and use little memory: on Linux one thread handles
  about 400,000 small HTTP requests per second over loopback, and a round trip takes 3 µs, client included
- programs that combine a server with real-time work: games, simulation, market data, sensors
- processes on one machine that exchange data through shared memory
- projects that cannot or do not want to bring in other libraries

**Choose something else if you need**

- **a server with TLS or HTTP/3 in the program itself.** There is neither; put a proxy in front. The HTTP client
  does https only with a TLS library that you bring
- a framework that many others have run for years. This one is young, few people use it, and nobody outside the
  project has audited it
- Windows
- a stable interface: versions 3 and 4 have changed much, see [CHANGELOG.md](CHANGELOG.md)
- maximum speed on macOS: a round trip takes 24 µs there

## What is in it, what it is for, what it costs

Measured on Linux (Ubuntu 24.04, GCC 14, epoll) in a virtual machine on an Apple M1 Pro, over loopback; medians of
three runs of the programs in [`bench/`](bench/). For round trips both ends run on **one CPU**, and the client is part of
the time. Threads on different CPUs that sleep take about 20 µs more, macOS takes 24 µs for a round trip over TCP.
"0 alloc." means no `operator new` per operation. [Performance](docs/performance.md) has the other cases, and macOS.

### Tasks, threads, timers · [Guide](docs/guide/02-core-and-async.md)

| | Use it for | Measured | Mind |
| :-- | :-- | :-- | :-- |
| `Task`, `Dispatcher` | many things that wait: a thread per CPU instead of one per connection | `spawn()` and run: 56 ns, 1 alloc. | a handler that computes for long delays everything on its thread |
| epoll, io_uring, kqueue | chosen by the platform | HTTP/1 p50: epoll 3.1, io_uring 3.4 µs | io_uring pays off for HTTP/2 with many streams only |
| `set_busy_poll()` | answers between threads in about 1 µs | two threads there and back: 20 → 0.8–1.3 µs | occupies a CPU for each such thread; leave it off for ordinary services |
| `set_realtime()` | answers between threads although other programs keep all CPUs busy | two threads there and back: p99 1300 → 14 µs (macOS) | for threads that sleep most of the time. Linux allows it with `CAP_SYS_NICE` only |
| `OffloadPool` | files, password hashes, libraries that block | there and back: p50 3.5, p99 26 µs | too much for work below some microseconds |
| `Team` | one computation on several CPUs: [`for_each()`, `reduce()`](docs/guide/23-several-cpus.md) | 0.64 ms of work on 8 CPUs: 90 µs, or 117 if its threads sleep (macOS) | too much for work below some 10 µs |
| `with_timeout()`, `with_stop()` | giving up on anything that waits | 30–80 ns more | |
| `sleep()`, `yield()`, `TimerWheel` | timeouts, delays; any number of them | set and cancel: 14 ns, 0 alloc. | `sleep(1)` is late by 30 µs on macOS, and by 1.3 µs with busy polling. In our virtual machine it is 2 ms |
| `TickLoop`, `TickScheduler` | games, simulation, control loops at a fixed rate | a tick with 8 systems: 290 ns; late by 0.03 µs (p50) if it always spins | without spinning it is as late as `sleep()` |
| `Logger` | messages of your program, like `std::format` | 8 ns for the thread that logs, 0 alloc. | the last millisecond is lost in a crash, unless you call `flush()` |
| `AsyncLogger` | an access log | 73 ns, 0 alloc. | |

### Pipelines · [Guide](docs/guide/03-pipeline.md)

| | Use it for | Measured | Mind |
| :-- | :-- | :-- | :-- |
| `StaticPipeline` | steps that are known when you compile | 4 stages, plain functions, one item: p50 0.17, p99 0.21 µs, 0 alloc.; 0.6 µs over 4 threads that poll | 4 stages on 4 threads take 45 µs for one item: threads give throughput, not speed |
| `chain()` | short steps in a row | 4 steps: p50 0.08 µs, or 35 ns per item in a stream | one stage: no queue and no worker count for each step |
| `DynamicPipeline` | exchanging steps while it runs | 4 stages: 0.58 µs, 4 alloc. | |
| `PipelineGraph` | branches and joins | three nodes: 89 ns per item, 0 alloc. | |
| `Gather`, `Beside` | one item again of what branches have made; slow work that nobody waits for | `Gather`: 20 ns per part with 8 open | one worker |
| `stream_align()`, `Align` | values of signals with different rates that belong to the same moment | 4 signals: 8–10 ns per value, 0 alloc. (macOS) | the values must carry the time at which they were measured |
| `SignalWatch` | noticing that a signal is silent, and that it is back | 7 ns per value (macOS) | |
| `Replay` | giving a recording to a pipeline once more, at its pace or faster | an item each ms: p50 37, p99 66 µs late (macOS) | |
| `AsyncChannel` | passing values between coroutines and threads, with back-pressure | send and receive: 7 ns | |
| `SpscChannel`, `SpscQueue` | one sender and one receiver; `SpscQueue` if neither ever sleeps | 4 and 3 ns; 6 and 4 ns per value between two threads; 0.7 ns with `send_batch()` of 32 | more than one on a side is an error that nobody notices |
| `PriorityChannel`, `ArenaChannel` | urgent items first; batches in one thread | 11.5 and 1.7 ns | |
| `Inbox`, `Address`, `Group` | modules that send each other events and questions, [also from other processes](docs/guide/22-links.md) | question and answer: p50 0.3 µs in one thread, 3.3 µs to another one (macOS) | a module does one thing after the other |
| `Spread` | the same module on several chips behind one address: the least busy one is asked, and another one if it is gone | 0.15 µs more than `Address` (macOS) | it finds no machines and moves no state |
| `Jobs` | requests that take long: states, attempts, time limits, cancelling | | in memory. Nobody can interrupt a function |
| `MessageBus` | topics within the process | publish and receive: 59 ns, 0 alloc. | |
| `BatchAction`, `ThrottleAction`, `WindowedAction` | writing in blocks, limits of other services, sums over time | 37, 57 and 117 ns per item | |
| `ScatterGatherAction` | asking several services at once | 4 parts: 137 ns, 2 alloc. | it waits for several at a time, it does not compute on several threads |
| `RetryAction`, `CircuitBreakerAction`, `DlqAction` | calls that can fail | 8–9 ns if all is well, 0 alloc. | |
| `SagaOrchestrator`, `IdempotencyFilter`, `InMemoryCheckpointStore` | undoing steps, orders that arrive twice, continuing after a stop | 61, 80 and 72 ns | they remember in memory. After a crash you need stores of your own |
| `FileCheckpointStore` | continuing after a crash or a power failure | on the disk: 9.6 ms; 0.17 ms without waiting for the disk (macOS) | for one process |
| `CanaryRouter`, `DynamicRouter`, `ErrorBudgetTracker` | trying a new version on a part of the items, routing by content, service levels | 63, 30 and 5 ns | |
| `TaskGroup` | several tasks, and wait for all | 47 ns per task, 0 alloc.; with values 69 ns, 0.4 | |
| `for_all()`, `try_all()` | the same for many items, one after the other or so many at once | 21 ns per item, 22 ns with 8 at once (M1 Pro) | in one thread: for what waits, not for what computes |

### HTTP, WebSocket, gRPC · [Guide](docs/guide/04-http-and-server.md)

| | Use it for | Measured | Mind |
| :-- | :-- | :-- | :-- |
| `App`, HTTP/1.1 | services behind a proxy, or inside your network | p50 3.2, p99 5.6 µs, 0 alloc.; 64 connections: 406,000 requests/s with one thread | no TLS |
| `Router` | paths with and without parameters | 100 routes: 18 ns; with one parameter 32 ns, 0 alloc. | |
| HTTP/2 without TLS | many requests at once over few connections | p50 3.1 µs, 0 alloc. | browsers want TLS for it, so it is for proxies and services |
| gRPC server | services in several languages | unary: p50 4.0 µs, 2 alloc., for the two messages | server only |
| WebSocket | games, chats, live data; rooms and broadcast | 64 bytes there and back: p50 2.7, p99 3.0 µs, 0 alloc. | rooms belong to one thread of one process |
| `SseStream` | messages in one direction, for browsers | request, 10 events and the end: 17 µs | |
| `FetchClient` | calling other services over kept connections | p50 4.8 µs, 4 alloc.; https 7.3 µs, 9 alloc. | HTTP/1.1. A new connection takes 15 µs, with TLS over 300 |
| `cors()`, `secure_headers()`, `request_id()` | nearly every public service | 33, 189 and 104 ns | |
| `rate_limit()`, `quota()` | too many requests from one client or tenant | 126 and 120 ns | each process counts for itself |
| `bearer_auth()` | access with JWTs | HS256: 606 ns, 260 with `CachingTokenVerifier` | a cached token still works for up to `max_age` after its key was withdrawn |
| `serve_file()`, `serve_static()` | files that belong to the service | 518 ns, 0 alloc., and `sendfile` for the contents | a CDN is better for many large files |
| `compress()` | text over slow networks | 201 ns without the compression itself, 0 alloc. | bring the algorithm: there is no gzip here |
| `CompiledTemplate` | small HTML pages | title and list of 10: 265 ns, 0 alloc. | |

### Between processes, network, files · [Guide](docs/guide/06-net-io-shm.md)

| | Use it for | Measured | Mind |
| :-- | :-- | :-- | :-- |
| `SHMChannel` | the fastest way between processes of one machine | send and receive: 10 ns; there and back on two CPUs: 24 µs, 0.54 with busy polling, 0.17 with `set_spin()` | plain data only. Both programs must agree on its layout |
| `SHMPublisher`, `SHMSubscriber` | one process tells many: prices, states | 0.05 µs from one process to another, both polling | who is too slow misses some, and is told how many; copied, so for small values |
| `SHMSender`, `SHMReceiver` | text, JSON, frames: messages of any length | 0.05 µs from one process to another, both polling | one of each |
| `SHMServer`, `SHMClient` | ask another process and get its answer | 8 bytes each way: 0.17 to 0.21 µs, both polling; 23 µs if both sleep; 0 alloc. | one server, any number of clients |
| `SHMBus` | topics between processes | 14 ns | |
| `Door`, `Link` | modules in other processes and on other machines, also with another version of the structs | question and answer, p50: 9.5 µs through shared memory, 6.4 over a Unix socket, 25 over TCP on one machine (macOS) | no encryption: networks of your own only |
| `RemoteClock` | the times of another machine in those of your own clock, with a limit for the error | | PTP is more exact |
| `Blob`, `BlobPool` | pictures and tensors in messages | 8 MB to another process: 0.14 ms, 0.13 of it to write them (macOS) | |
| `TcpStream`, `UnixSocket` | protocols of your own | 64 bytes there and back: 2.9 and 2.1 µs, 0 alloc. | |
| `UdpSocket` | many small messages that may get lost | there and back: 3.5 µs, 0 alloc.; 32 with one call: 16 instead of 25 µs | on macOS the batch saves nothing |
| `RudpSocket` | games: UDP that sends again | 3.7 µs, 0 alloc. with `recv(message)` | a protocol of our own, both ends need it |
| `UnixSocket::send_fds()` | giving an open file or connection to another process | 0.7 µs, 0 alloc. | |
| `AsyncFile` | files without holding up the thread | 4 KB from the cache of the system: 0.58 µs; written: 2.5 µs | what is not in the cache takes as long as the disk |
| `SerialPort` | sensors and other devices at a serial line | | tested with the terminals of the system, not with a real line |
| `zero_copy::sendfile()`, `splice()` | large contents from files or sockets into sockets | 64 KB between sockets: 5.5 µs instead of 8.4 with `read()` and `write()` | below some KB `read()` and `write()` are faster. `splice()` is for Linux |
| `zero_copy::send_zerocopy()` | large pieces from memory over a network card | loopback: 91 µs for 1 MiB, **slower** than `write_all()` with 40 | we could not measure it with a network card |
| `DnsResolver` | names without holding up the thread | an address 0.1 µs, `localhost` 0.3 µs, 1–2 alloc. | a real name takes as long as your DNS server |
| `IOVec`, `scattered_span` | sending pieces without joining them | 0.3–1.4 ns | |
| `BufferedReader`, codecs | protocols of lines or frames | a line: 11 ns; a frame: 0.7–8 ns | |

### Neural networks on CPU, GPU and NPU · [Guide](docs/guide/09-accelerators.md)

With `qbuem-stack::accel`. GPU and NPU on Macs with Apple silicon; others by an interface that you implement.

| | Use it for | Measured | Mind |
| :-- | :-- | :-- | :-- |
| `accel::Device`, `Model`, `Job` | computing a network, without holding up the thread | to start a run on the GPU holds the thread for 3 µs (p99 10) | a round trip to the GPU takes about 0.5 ms however small the network: `accel::measure()` tells what is faster |
| `accel::Engine` | models in a pipeline: limits of time and memory, models replaced and compared while it runs | adds about 0.1 µs to a run, also while models are replaced | a deadline ends the waiting, not the work of the device |
| `Device::load_file()` | models from files: Core ML on macOS, others with `add_loader()` | as fast as calling Core ML directly, within 0.4 ms | nothing for Linux by itself |
| `video::Detector` | from a picture to boxes with names, for YOLO, SSD and classifiers | the network takes most of it: see the guide | the colours that a network wants you have to tell it |
| `accel::race()` | a second device if the first one is slow | | both compute |

### Pictures and video · [Guide](docs/guide/10-video.md)

With `qbuem-stack::video`. Tested with files, between processes, with the camera of a MacBook, and for Linux with a made-up V4L2 driver, not with a real camera.

| | Use it for | Measured (1920 x 1080, one thread) | Mind |
| :-- | :-- | :-- | :-- |
| `video::open()`, `from()` | a camera, file, pipe or other process as the source of a pipeline | handing on a picture copies no pixels | MP4 only on macOS; no RTSP, but pipes from a program that can do it |
| `video::modes()`, `open_always()` | what a camera can do; and a source that goes on when the camera fails | | the cameras of Linux only with a made-up driver so far |
| `video::Chain`, `Motion`, `ToTensor` | filters, motion, input for a network | half the size 0.06 ms, brightness 0.9 ms, blur 2.1 ms | by the CPU: use `through()` to keep them out of the reactor |
| `video::Streamer`, `Broadcast` | live pictures for browsers, also many at once | JPEG 5.5 ms | MJPEG: simple, but a lot of data |
| `video::Live`, `LiveEncoder`, `serve_live()` | the same in several qualities and codecs; each viewer gets what its connection can take | 2000 viewers with 2 Mbps: 67 % of a core, p50 17 ms from camera to viewer, 8 KB each | H.264 and H.265 on macOS, elsewhere JPEG or an encoder of yours; browsers want HTTPS for them |
| `video::Recorder` | MP4 files, all the time or around an event, with the seconds before it | 1.6 µs for a picture of 8 KB, nothing is compressed twice | no sound |
| `video::SharedLive` | those viewers in other processes, which may crash | compressed only once | same machine |
| `video::Panel`, `serve()` | changing everything from a console or browser | | no login of its own |
| `video::SharedOutput` | pictures for another process | p50 48 µs, 3.5 µs with busy polling | one receiver |

### Security · [Guide](docs/guide/05-crypto-and-security.md)

| | Use it for | Measured | Mind |
| :-- | :-- | :-- | :-- |
| `password_hash()`, `verify_password()` | logins | 47 ms, on purpose | call it in an `OffloadPool` |
| `seal_easy()`, `open_easy()` | encrypting data that you store | 64 bytes: 488 and 279 ns | who loses the key loses the data |
| AES-GCM, ChaCha20-Poly1305 | protocols of your own | 16 KB: 5.2 and 0.8 GB/s | OpenSSL is faster or equal, see [Performance](docs/performance.md#cryptography) |
| SHA-256, HMAC | checksums, signatures of webhooks | 2.1 GB/s; HMAC of 64 bytes: 145 ns | |
| JWT | tokens of your own or of a login service | HS256: 195 ns, RS256: 22 µs | |

Nobody outside the project has audited the cryptography. Where that is demanded, use OpenSSL or libsodium.

### Memory and data · [Guide](docs/guide/07-buffers-codecs-middleware.md)

| | Use it for | Measured | Mind |
| :-- | :-- | :-- | :-- |
| `Arena`, `FixedPoolResource` | many small objects that end together; objects of one size | 3.3 and 5.3 ns; `malloc` and `free`: 8.1 | an arena gives nothing back before `reset()` |
| `GenerationPool`, `inplace_function` | handles that notice when their object is gone; callbacks without allocation | 21 ns; 2.1 ns against 10.7 of `std::function` | |
| `GridBitset`, `GridBitset2D` | maps for games and robots: is something here, in this box, in this circle, in sight? | one cell 0.6 ns; count 8×8: 7 ns; circle of radius 20: 270 ns | the size is fixed when you compile |
| `TiledBitset` | worlds without a border | one cell: 2–11 ns | grows by whole tiles |
| `SpatialGrid` | which objects are near? | fill with 1000: 4.6 µs; ask: 9 ns | poor if all stand in one place |
| `ConcurrentHashMap`, `SmartCache` | data that threads share; a cache with a time limit | read a number by a number: 10 ns, also with several threads; by a text of 19 characters, with a time limit: 44 ns, without: 27 ns | `SmartCache` drops entries when it is full |
| `ErasureCoder` | restoring lost pieces of data | 4+2 pieces of 1 KB: 235 ns | |

### Operation · [Guide](docs/guide/08-db-tracing-config.md)

| | Use it for | Measured | Mind |
| :-- | :-- | :-- | :-- |
| `ConfigManager`, `Secret` | settings that change at run time; keys that never get into logs | 8–24 ns | |
| `make_trace_middleware()`, OTLP | following a request through several services | a request takes 0.1–0.5 µs longer | record a sample, not everything |
| Prometheus metrics, health checks | alarms, and what an orchestrator asks | observe a value: 2.5 ns | do not expose them |
| `ConnectionPool` | databases, with a driver from qbuem-db | get one and give it back: 123 ns, 0 alloc. | there is no driver in this library |
| `EntityRouter` | messages of many types in one stream, in a format of your choice | read and call: 94 ns, 2 alloc., with a simple binary format | |

## Compared with version 2.1

The same programs against both versions, on the same day, Linux, medians of two or three runs. Allocations of the
measuring program itself are included, one for each item or message in the first rows.

| | 2.1 | 3.0 |
| :-- | --: | --: |
| One item through 4 stages, one thread, p50 | 5.7 µs, 30 alloc. | 1.0 µs, 5 alloc. |
| the same, 100 items at a time, for each | 587 ns | 155 ns |
| `SHMChannel`, there and back, threads on one CPU, p50 / p99 | 4.4 / 7.2 ms | 2.0 / 2.6 µs |
| `OffloadPool::run()`, p50 | 2.3 µs | 1.7 µs |
| WebSocket, 16 KB there and back, p50 | 16 µs, 2 alloc. | 6.9 µs, 0 alloc. |
| Router with 100 routes, one parameter | 144–159 ns, 1 alloc. | 32 ns, 0 alloc. |
| Parse a request with 13 headers | 819 ns | 324 ns, less since then |
| SHA-256, 16 KB | 74 µs | 7.5 µs |
| `TimerWheel`, set and cancel | 37 ns, 1 alloc. | 12 ns, 0 alloc. |
| `GridBitset2D`, is a box of 200×200 empty? | 44 µs | 1.8 µs |
| **About the same** | | |
| WebSocket, 64 bytes, p50 | 2.9 µs, 2 alloc. | 2.8–3.0 µs, 0 alloc. |
| `SpatialGrid`; `GridBitset`, one cell | | |
| ChaCha20-Poly1305, 16 KB | 23.6 µs | 22.8 µs |
| **Slower** | | |
| `AsyncChannel`, filled with 1000 and emptied, one thread, per value | 2.7 ns | 3.5 ns |

That one pays for races that were repaired. `SmartCache::get()` was slower as well (18 ns, 9.6–12 in 2.1); it has been
made faster since, but was not compared with 2.1 again.

How it compares with other libraries: [docs/performance.md](docs/performance.md#compared-with-other-libraries).

**Not measured:** x86-64 except in CI, whose shared machines are too unsteady for numbers to publish; Linux without a
virtual machine; real networks; machines with several sockets, so the functions for NUMA are tested but we do not know
what they gain; `PerfCounters`, which neither of our systems allows; other frameworks.

Drivers for PostgreSQL, MySQL, SQLite and Redis: [qbuem-db](https://github.com/qbuem/qbuem-db). JSON:
[qbuem-json](https://github.com/qbuem/qbuem-json). Login with OAuth: [qbuem-auth](https://github.com/qbuem/qbuem-auth).

## Use it

```cmake
include(FetchContent)
FetchContent_Declare(qbuem-stack
    GIT_REPOSITORY https://github.com/qbuem/qbuem-stack.git
    GIT_TAG        v4.4.0)
FetchContent_MakeAvailable(qbuem-stack)
target_link_libraries(app PRIVATE qbuem-stack::qbuem)
```

`find_package(qbuem-stack 4)` works after `cmake --install`. There are
[components](docs/guide/01-getting-started.md#use-it-in-a-project) if you need only a part.

| CMake option | Default | |
| :-- | :-- | :-- |
| `QBUEM_BUILD_TESTS`, `QBUEM_BUILD_EXAMPLES`, `QBUEM_BUILD_BENCH`, `QBUEM_INSTALL` | on if built by itself | |
| `QBUEM_IOURING` | on | the io_uring reactor, by system calls. Epoll stays the default |
| `QBUEM_ENABLE_LTO` | off | link-time optimization |
| `QBUEM_ENABLE_NATIVE_CRYPTO` | off | SHA-2 and AES instructions fixed at compile time, for this machine only. Without it they are found at run time |

## How it is tested

Every change is built and tested on Linux (x86-64, ARM64) and macOS, with three compilers. All tests also run
with AddressSanitizer, UndefinedBehaviorSanitizer, leak detection and ThreadSanitizer. h2spec, `curl` and
`h2load` talk to the server; the parsers are fuzzed; the cryptography was compared with OpenSSL. The examples
in the documentation are compiled. This finds many errors, not all: please
[report](https://github.com/qbuem/qbuem-stack/issues) what you find.

```bash
cmake -B build && cmake --build build --parallel
ctest --test-dir build --output-on-failure
cmake -B build-asan -DQBUEM_SANITIZE=asan   # or tsan
```

`doxygen` writes a description of every class and function to `docs/api/html`. `tool/check_api_docs.py` finds those that have none.

## License

[MIT](LICENSE)
