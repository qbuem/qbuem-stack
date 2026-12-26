# Performance

Every number here was measured with the programs in [`bench/`](../bench/) or against the server of the
conformance tests. Your numbers will be others: measure on your machine, with your load.

- **Machine**: Apple M1 Pro. "macOS" is the machine itself with Apple clang; "Linux" is Ubuntu 24.04 with
  GCC 14 in a virtual machine on it. No x86 machine was at hand; CI prints numbers for x86-64 and arm64 with
  every run, from shared machines, which are not steady enough to publish.
- **Loopback**: no network card and no cable. Over a network its latency is added, and it is usually larger
  than everything below.
- Other libraries: see [the comparison](#compared-with-other-libraries).

## First: where the threads are

On Linux a message between two threads costs very different things, and nothing says so unless you look:

| One round trip between two threads | p50 | p99 |
| :-- | --: | --: |
| both on the same CPU | 1.5 µs | 1.6 µs |
| on two CPUs; the other one sleeps and has to be woken | 20 µs | 36 µs |
| on two CPUs, both with `set_busy_poll()` | 0.8 µs | 1.3 µs |

The system decides where threads run, and may decide otherwise in the next run. So all numbers for Linux below
say where the threads were (`QBUEM_BENCH_CPUS=0,1`). Waking a CPU goes through the virtual machine here; without
one it should take less, but we have not measured that. epoll and io_uring do not differ in this.

`set_busy_poll(limit)` of `App`, `Dispatcher` and `Reactor` looks for work for so long before the thread sleeps.

- It occupies a CPU for each thread while there is little to do. It is off unless you ask for it.
- Every thread needs a CPU **of its own**. On a shared one the threads keep each other waiting:
  `SHMChannel::set_spin()` took 103 µs instead of 0.17.
- It helps between threads and processes of yours. A client that sleeps still has to be woken.
- On macOS it helps channels, but not sockets, which got slower with it.

## HTTP

`bench/bench_server`: a server with **one** thread, a client that uses plain sockets. The time includes the system
calls of the client. HTTP/1.1, kept connections.

| | p50 | p99 | p99.9 | Requests/s |
| :-- | --: | --: | --: | --: |
| Linux epoll, 1 connection, same CPU | 3.1 µs | 5.8 µs | 10 µs | 312,000 |
| Linux io_uring, 1 connection, same CPU | 3.4 µs | 3.7 µs | 9.6 µs | 291,000 |
| Linux epoll, 1 connection, two CPUs | 26 µs | 39 µs | 59 µs | 40,000 |
| the same, the server with `set_busy_poll()` | 9.3 µs | 58 µs | 64 µs | 65,000 |
| macOS, 1 connection | 24 µs | 49 µs | 85 µs | 42,000 |
| Linux epoll, 64 connections at once, two CPUs | 161 µs for all 64 | 251 µs | 310 µs | 387,000 |
| the same, the server with `set_busy_poll()` | 123 µs for all 64 | 160 µs | 173 µs | 513,000 |
| macOS, 64 connections at once | 360 µs for all 64 | 808 µs | 847 µs | 150,000 |

- A handler that is a function allocates no memory per request. One that is a coroutine uses the memory of the one before it,
  and once or twice more if it has to wait.
- macOS takes long to wake a thread. It is fine for development; serve from Linux.
- io_uring is **not** faster here for HTTP/1. It is for HTTP/2 with many streams, below. Epoll is the default.

`bench/bench_web` and `bench/bench_network`, 64 bytes there and back on Linux with epoll. The client is part of
the time, and of the allocations where it is one of ours (marked with *):

| | same CPU, p50 / p99 | two CPUs, p50 / p99 | two CPUs, busy, p50 / p99 | Allocations |
| :-- | --: | --: | --: | --: |
| `UnixSocket` * | 2.1 / 2.1 µs | 23 / 36 µs | 2.0 / 2.2 µs | 0 |
| `TcpStream` * | 2.8 / 3.0 µs | 25 / 40 µs | 3.1 / 4.5 µs | 0 |
| `UdpSocket` * | 3.5 / 3.9 µs | 28 / 41 µs | 2.8 / 3.2 µs | 0 |
| `RudpSocket` * | 3.7 / 4.4 µs | 29 / 46 µs | 3.4 / 3.6 µs | 0 |
| WebSocket | 3.0 / 3.8 µs | 25 / 33 µs | 8.7 / 57 µs | 0 |
| HTTP/2, a function | 3.2 / 3.3 µs | 26 / 42 µs | 9.9 / 57 µs | 0 |
| HTTP/2, a coroutine | 3.5 / 4.4 µs | 28 / 42 µs | 11 / 59 µs | 0 |
| gRPC, unary | 4.0 / 4.6 µs | 28 / 43 µs | 11–32 / 60 µs | 2 |
| gRPC, 10 messages from the server | 4.7 / 8.8 µs | | | 1 |
| gRPC, 10 messages from the client | 4.5 / 11 µs | | | 10 |
| `FetchClient`, HTTP/1.1 * | 4.8 / 5.3 µs | 31 / 41 µs | 4.5 / 9.4 µs | 2 |
| `FetchClient`, 64 KiB to an `app.stream()` handler * | 12 / 16 µs | | | 9 |
| `SseStream`, 10 events, read with `FetchClient` * | 17 / 23 µs | 42 / 59 µs | 15 / 23 µs | 9 |

Where only the server is busy, the sleeping client is what takes the time in the third column.

### Connections, files, tracing

`bench/bench_io`, Linux with epoll, client and server on one CPU:

| | p50 | p99 | Allocations |
| :-- | --: | --: | --: |
| `AcceptLoop`, a frame of 64 bytes there and back | 2.8 µs | 5.8 µs | 0 |
| connect, accept, one byte, close, both sides ours | 9.6 µs | 19 µs | 2 |
| `FetchClient`, a new connection for each request | 15 µs | 24 µs | 13 |
| 1 MiB into a socket: `zero_copy::sendfile()` | 74 µs | 178 µs | 1 |
| `AsyncFile::read_at()` and `write_all()` | 106 µs | 317 µs | 1 |
| `write_all()`, from memory | 38 µs | 198 µs | 1 |
| `zero_copy::send_zerocopy()` | 97 µs | 113 µs | 1 |
| `UdpSocket`, 32 datagrams there, one at a time | 25 µs | 40 µs | 1 |
| the same with `send_batch()` and `recv_batch()` | 16 µs | 33 µs | 1 |
| `UnixSocket`, hand over an open file | 0.7 µs | 0.9 µs | 0 |
| 64 KB from a socket into another: `zero_copy::splice()` | 5.5 µs | 15 µs | 3 |
| the same with `read()` and `write()` | 8.4 µs | 22 µs | 2 |
| 1 KB: `zero_copy::splice()` | 1.0 µs | 1.2 µs | 3 |
| the same with `read()` and `write()` | 0.9 µs | 1.0 µs | 2 |
| an HTTP request | 3.1 µs | 5.8 µs | 0 |
| the same with `make_trace_middleware()`, not recorded | 3.4 µs | 5.4 µs | 0 |
| the same, recorded | 3.7 µs | 4.9 µs | 1 |

The rows from `UdpSocket` to 1 KB are from `bench/bench_parts`, both ends in one thread.

`send_zerocopy()` is slower here: on loopback the kernel copies after all. It is for large pieces over a network card.

### Timers

How late `co_await sleep(1)` is:

| | p50 | p99 |
| :-- | --: | --: |
| macOS | 30 µs | 0.7 ms |
| macOS, `set_busy_poll(2ms)` | 1.4 µs | 26 µs |
| Linux in our virtual machine | 2.0 ms | 3.5 ms |
| the same, `set_busy_poll(2ms)` | 1.3 µs | 4.3 µs |

`TickLoop` on macOS: a thread of its own that ticks every 250 µs and spins for the last 50 is late by 0.04 µs (p50) and
13 µs (p99), one that always spins by 0.5 µs (p99); a coroutine that ticks every 1 ms by 29 µs (p50) and 2.4 ms (p99).

The third line is the virtual machine: a plain `clock_nanosleep()` is just as late there. On a machine of your own
measure with `bench_io`; we had none with Linux.

HTTP/2 without TLS on Linux, one server thread, measured with `h2load`:

| Connections × streams | Requests/s |
| :-- | --: |
| 1 × 1 | 158,000 |
| 1 × 100 | 655,000 |
| 16 × 32, epoll | 720,000 |
| 16 × 32, io_uring | 1,120,000 |
| gRPC, unary, 1 × 1 | 110,000 |
| gRPC, unary, 8 × 32 | 366,000 |

`FetchClient` on macOS: 26 µs for a request on a kept connection, 114 µs on a new one.

## Between threads and processes

| | Linux | macOS |
| :-- | --: | --: |
| `AsyncChannel`: `try_send` and `try_recv`, one thread | 6.7 ns | 7.7 ns |
| `SpscChannel`: the same | 4.2 ns | |
| `SpscChannel`: two threads, per value | 6.3 ns | |
| `SHMChannel`: `try_send` and `try_recv`, one thread | 9.6 ns | 10.3 ns |
| `SHMChannel`: two threads, per value | 11 ns | 3 ns |

There and back, between two reactors in threads of their own, on Linux on two CPUs:

| p50 / p99 | Linux | Linux, busy | macOS | macOS, busy |
| :-- | --: | --: | --: | --: |
| `AsyncChannel`, one after the other | 20 / 36 µs | 0.8 / 1.3 µs | 2.9 / 8.5 µs | 1.2 / 6.3 µs |
| `AsyncChannel`, after 2 ms without a message | 96 / 600 µs | 1.3 / 6.5 µs | 23 / 1100 µs | 2.5 / 27 µs |
| `SHMChannel`, one after the other | 24 / 37 µs | 0.8 / 2.3 µs | 9.0 / 22 µs | 0.6 / 6.6 µs |
| `SHMChannel`, after 2 ms without a message | 110 / 560 µs | 0.6 / 5.8 µs | 81 / 1100 µs | 2.0 / 17 µs |
| `SHMChannel` with `set_spin(50 µs)` | | 0.17 / 0.21 µs | | 0.46 / 0.83 µs |

The same on a Mac whose 10 CPUs are all kept busy by other threads, `bench/bench_signals`, 1,500 times with 1 ms in between:

| `AsyncChannel`, there and back | p50 | p99 | p99.9 | Longest |
| :-- | --: | --: | --: | --: |
| nothing else to do | 5.0 µs | 38 µs | 55 µs | 64 µs |
| nothing else to do, `set_realtime()` | 4.9 µs | 12 µs | 16 µs | 35 µs |
| all CPUs busy | 12 µs | 1,300 µs | 11,500 µs | 13,800 µs |
| all CPUs busy, `set_realtime()` | 6.6 µs | 14 µs | 18 µs | 20 µs |

One item through a `StaticPipeline` that is empty, Linux:

| | p50 | p99 | Allocations |
| :-- | --: | --: | --: |
| 4 stages, coroutines, one thread | 0.54 µs | 0.71 µs | 4 |
| 4 stages, plain functions, one thread | 0.17 µs | 0.21 µs | 0 |
| `chain()` of 4 plain functions in one stage | 0.08 µs | 0.08 µs | 0 |
| 4 stages, plain functions, 4 threads with `set_busy_poll()` | 0.5–0.6 µs | 0.6–2.5 µs | 0 |
| 4 stages, 4 threads on two CPUs | 45 µs | 61 µs | 4 |

- **More threads do not make an item faster**, only more of them per second, and only if the steps have much to do.
- Waking a thread takes most of the time. `set_busy_poll()` avoids it, at the price of a CPU.

What stands around a function, in nanoseconds, `bench/bench_stages`, one thread, without waiting:

| | Linux | macOS | Allocations |
| :-- | --: | --: | --: |
| `RetryAction`, the first try succeeds | 8.7 | 6.4 | 0 |
| `CircuitBreakerAction` | 6.8 | 6.8 | 0 |
| `DlqAction`, the first try succeeds | 8.5 | 8.3 | 0 |
| `DlqAction`, one try, into the queue | 67 | 33 | 0 to 1 |
| `DynamicRouter::route()`, two routes | 31 | 27 | 0 |
| `SHMBus`, publish and receive | 14 | 13 | 0 |
| `PipelineGraph::push()`, and the work of three nodes | 92 | 77 | 0 |
| `BufferedReader::read_line()`, 32 bytes | 11 | 12 | 0 |
| `ConnectionPool`, acquire and give back | 123 | 67 | 0 |

If something has to wait, a coroutine is made, usually in memory that one before it had, and waking up costs what the
first table says.

### Messages between modules

`bench/bench_msg`, macOS, the middle of three runs. A question of 16 bytes to an `Inbox`, and its answer of 4. The other
side sleeps before each one, and most of the time goes into waking it:

| `Address::ask()` | p50 | p99 |
| :-- | --: | --: |
| the same thread | 0.25 µs | 0.33 µs |
| another thread | 3.3 µs | 14 µs |
| another process, `shm:` | 9.5 µs | 28 µs |
| `SHMClient::call()`, for comparison | 8.3 µs | 24 µs |
| another process, `unix:` | 6.4 µs | 20 µs |
| another process, `tcp:`, no network between | 25 µs | 52 µs |
| `TcpStream`, there and back, for comparison | 23 µs | 47 µs |

For one small message after the other a Unix socket is faster here than shared memory. Large data is faster through shared
memory, and 11 to 13 million events per second went through it, against 4.5 to 5.2 million through `tcp:`.

| A `Blob`, until its answer is back, p50 | 100 kB | 8 MB |
| :-- | --: | --: |
| `shm:` | 13 µs | 0.14 ms, of which 0.13 to write the contents |
| `unix:` | 19 µs | 0.82 ms |
| `tcp:` | 53 µs | 1.3 ms |

While blobs of 64 MB go without a pause, a small question over the same link takes 0.12 ms over `tcp:` (p99 0.22) and 0.05 ms
over `unix:` (p99 0.10).

Not measured: a real network, and Linux on a real machine.

## Files

| 4 KB, p50 | Linux | macOS |
| :-- | --: | --: |
| `AsyncFile::read_at()`, the system has it in memory | 0.33 µs (btrfs), 0.54 (container) | 1.1 µs |
| the same if a thread has to do it | 19 µs | 4–5 µs |
| `AsyncFile::write_at()`, always in a thread | 17–24 µs | 5 µs |

## Cryptography

| 1 thread | macOS | Linux |
| :-- | --: | --: |
| AES-128-GCM, 64 KiB | 7.3 GB/s | 7.0 GB/s |
| ChaCha20-Poly1305, 64 KiB | 1.2 GB/s | 0.8 GB/s |
| SHA-256, 64 KiB | 2.2 GB/s | 2.2 GB/s |
| SHA-512, 64 KiB | 1.5 GB/s | 1.4 GB/s |
| HMAC-SHA-256 of 64 bytes, prepared key | 91 ns | 95 ns |
| RS256 token, 2048 bits, `Rs256JwtVerifier::verify()` | 25 µs | 22 µs |
| HS256 token, `verify_jwt_hs256()` | 0.17 µs | 0.19 µs |
| `verify_password()`, 600,000 rounds, slow on purpose | 37 ms | 47 ms |

OpenSSL on the same machine is faster or equal: 8.4 GB/s for AES-128-GCM, 1.8 for ChaCha20-Poly1305,
2.4 for SHA-256, 14 µs for RSA. The code here exists so that no library is needed, not because it is faster.

## Smaller parts

| | Linux | macOS |
| :-- | --: | --: |
| Parse a request of 74 bytes | 101 ns | 116 ns |
| Parse one with 13 headers | 337 ns | 298 ns |
| Find a route, literal, reading the clock included | 55 ns | 44 ns |
| Find a route with one parameter, the same | 117 ns | 72 ns |
| `GridBitset`: count in a box of 8×8 | 6.9 ns | |
| `GridBitset`: is a circle of radius 20 empty? | 271 ns | |
| `Arena`, 64 bytes | 3.2 ns | 3.1 ns |
| `malloc` and `free`, 64 bytes | 7.5 ns | 13.5 ns |
| `SmartCache::get`, 1 thread / each of 4 threads | | 24 / 25 ns |
| `with_timeout()` around a task that does not wait | 11 ns | 15 ns |
| `with_timeout()` around one that does | 80 ns | 58 ns |
| `with_stop()` around one that waits | 24 ns | 48 ns |
| `Dispatcher::spawn()` on its own thread, and run it | 55 ns | 31 ns |
| `LifecycleTracer`: a span, sent and taken out | 130–210 ns | 139 ns |
| `ConfigManager::get<int>()` | 26 ns | 10 ns |
| A tracing span without exporter | | 35 ns |

## Measure

```bash
cmake -B build -DQBUEM_BUILD_TESTS=OFF -DQBUEM_BUILD_EXAMPLES=OFF
cmake --build build -j --target run_bench
build/bench/bench_server uring     # Linux: with io_uring
QBUEM_BENCH_CPUS=0,1 build/bench/bench_latency     # Linux: the threads on these CPUs, in turn
build/bench/bench_web busy         # with set_busy_poll()
```

**Build with optimization.** With `-O0` the server handles less than half as many requests, and channels take seven
times as long. The library chooses `Release` if it is built by itself without a type, but not inside your
project.

## Make it faster

In this order:

1. `Release`, and one `App` thread per CPU that you want to use.
2. Nothing that blocks or computes for long in a handler: `OffloadPool`.
3. Plain functions as handlers where nothing is awaited.
4. `QBUEM_ENABLE_LTO`. Measure whether it helps you.
5. Few threads on the way of a request. `chain()` steps instead of giving each a stage of its own.
6. `set_busy_poll()` with threads pinned to CPUs of their own (`pin_reactor_to_cpu()`), if there are CPUs to spare.
7. `ReactorKind::IoUring` for HTTP/2 with many streams.

## Compared with other libraries

The same loops around each of them, on the same day and machine: Linux arm64 in a virtual machine on an Apple M
processor, GCC 14, `-O3 -march=native`, medians of 5 to 7 runs, versions of December 2026. Nanoseconds. **Bold** is the best.
"There and back" is a value and its answer between two spinning threads; the clock there has steps of 42 ns.

| Queues of 1024 numbers | one thread | there and back | 1 : 1, per value | 2 : 2, per value |
| :-- | --: | --: | --: | --: |
| `SpscQueue` | 3.1 | **125** | **4.2** | |
| `SpscChannel` | 4.2 | **125** | 6.3 | |
| rigtorp `SPSCQueue` | 5.4 | **125** | 4.4 | |
| `atomic_queue`, SPSC | **1.5** | 167 | 14 | |
| `AsyncChannel` | 7.4 | **125–166** | **15** | **52** |
| rigtorp `MPMCQueue` | 25 | 166 | 16 | 87 |
| `atomic_queue` | **5.0** | 250 | 63 | 120 |
| moodycamel `ConcurrentQueue` | 20 | 250 | 53 | 115 |

With two senders and two receivers the times vary by a third from run to run.
A coroutine can wait for the two channels; the other libraries' queues have nothing for that.

| Batches of 32, one thread, per value | |
| :-- | --: |
| `SpscChannel`, `SpscQueue` | **0.7** |
| `AsyncChannel` | 2.8 |
| moodycamel `ConcurrentQueue` | 1.5 |

| Read the header of a request | 28 bytes | 703 bytes, 9 fields |
| :-- | --: | --: |
| `HttpParser`, which also checks the framing and fills a `Request` | 29 | **140** |
| picohttpparser | **17** | 209 |

picohttpparser has vector instructions for x86-64 only, where the second column may look different: not measured.

Between two processes on two CPUs, both polling. "One way" is half of there and back:

| | 8 bytes | 1 KB | 8 KB | |
| :-- | --: | --: | --: | :-- |
| `SHMSender`, one way | **49** | **55** | **52** | the message stays where it is |
| the same | 60 | 102 | 303 | copied into the ring |
| `SHMPublisher`, one way | **49** | 200 | 1800 | copied into the ring and out of it |
| `SHMChannel`, one way | 70 | 73 | 74 | the message stays where it is |
| iceoryx2, `ipc`, one way | 206 | 183 | 199 | likewise, its own benchmark |
| Aeron IPC, there and back, p50 | 375 | 833 | 2375 | copied, its own `ExclusivePingPong`; 32 bytes instead of 8 |
| `SHMSender`, there and back, p50 | **125** | 208 | 667 | copied into the ring |
| `SHMChannel`, there and back, p50 | 167 | **167** | **167** | the message stays where it is |

The payload is not touched, except its first number, or in the rows that say copied. In a stream `SHMChannel` takes 5 to
20 ns per message and `SHMSender` 10 to 33, depending on how the two processes fall into step. iceoryx2 and Aeron do more: several subscribers
without loss, history, and Aeron the same over a network. iceoryx2's measurement uses two threads, ours two processes.

| Ask and get the answer, 8 bytes each, both polling, ns | p50 | p99 |
| :-- | --: | --: |
| `SHMClient`, `SHMServer`, threads without a reactor | **167–208** | **209–709** |
| the same with reactors, `set_busy_poll()` | 208 | 667–1250 |
| iceoryx2, request and response | 625–875 | 917–3708 |

With 1 KB it takes 292 ns, and with 8 KB, copied in, 920 to 960. If both sleep it is 23 µs, which is the system waking them. In
iceoryx2 one request can have many answers, and there can be many servers.

Four steps in order that each add one, 256 items under way or a single one:

| | many, per item | one, p50 / p99 |
| :-- | --: | --: |
| `chain()` in one stage | **35** | 83 / 84 |
| 4 stages, 1 thread | 74 | 167 / 209 |
| 4 stages, 4 threads with `set_busy_poll()` | 48–51 | 540–710 / 625–2500 |
| 4 stages, 4 threads | 127–131 | 40,000 / 61,000 |
| Taskflow `Pipeline`, 1 thread / 4 | **34** / 83 | **42** / 84 |
| oneTBB `parallel_pipeline`, 1 thread / 4 | 150 / 400–530 | 125 / 167 |

Taskflow and oneTBB fetch the items themselves, and one thread carries an item through all steps, like `chain()`. A
stage here can also be fed from outside, wait for something and slow down the one before it.

If items are waiting, a stage with one worker takes up to 16 at once and hands their results on at once. It does so only as long
as all of them together take a few microseconds, and never lets a result wait for an item that waits itself.

Servers with one thread on the same CPU as the client, HTTP/1.1 and WebSocket echo, epoll. Microseconds, p50; with 64
connections for all of them. "No library" is a loop around `epoll_wait()` that looks for the end of a request and answers with a
constant, so it shows what the system takes:

| | no library | uWebSockets | `App` | `App`, io_uring |
| :-- | --: | --: | --: | --: |
| GET, 1 connection | 2.62 | **2.88** | 2.96 | 3.21 |
| GET, 64 connections | 116 | 139 | **135** | 141 |
| the same, 16 requests at once on each | 176 | 480 | 407 | **399** |
| WebSocket, 64 bytes, 1 connection | | **2.62** | 2.71 | 2.79 |
| the same, 64 connections | | 114 | **112** | 115 |
| WebSocket, 16 KB, 1 connection | | **4.54** | 4.58 | 4.62 |
| the same, 64 connections | | 261 | **248** | 249 |

With one connection uWebSockets is 1 to 3 % faster, with 64 `App` is by 2 to 5 %, and with many requests at once by 15 %.
Differences of 2 % are at the limit of what this measures (medians of 5 rounds; the clock has steps of 42 ns). uWebSockets
was built without TLS and compression.

io_uring only tells here that a socket is ready. A loop without a library that also reads and sends through the ring took 10 to 20 %
less than one with `epoll_wait()` for 64 connections, and no less for one. `App` does not do that.

| Hash maps for several threads, ns per operation | `ConcurrentHashMap` | `boost::concurrent_flat_map` 1.83 | `tbb::concurrent_hash_map` |
| :-- | --: | --: | --: |
| read a number by a number, 10,000 entries | **10** | 11 | 16–18 |
| the same with 1,000,000 | **38** | 47 | 116–119 |
| read by a text of 20 characters | 27 | **24** | 35 |
| the same, only writes that change the value | **29** | 32 | 38 |
| numbers as keys, half of them writes | **13** | 14 | 18 |
| 4 threads read, for each | **10** | 37–46 | 97–107 |
| 4 threads, 10 % writes | **21–41** | 39–43 | 41–53 |
| 4 threads, half of them writes, median and middle half | **43–48** (37–64) | 65–72 (51–82) | 78–85 (53–105) |
| 4 threads read the same 8 entries | **5** | 70–107 | 171–184 |

The times of threads that write depend on which cores the machine gives them; the row with half writes is from two times 25
rounds that took turns. An earlier version of this table had five, and by chance TBB ahead. With texts as keys and four
threads the three do not differ by more than one of them does from round to round (medians 46–96 ns), nor do 256 or 1024
locks instead of 64.

Numbers, enums and pointers as keys with plain values of up to 64 bytes are read without a lock. With other types readers
lock too, and four of them wait for each other as in the other two.

| Pools and caches, ns per operation | 1 thread | 4 threads, each |
| :-- | --: | --: |
| `Arena`: 32 pieces of 64 bytes, then `reset()` | **1.0** | |
| `std::pmr::monotonic_buffer_resource` | 3.3 | |
| `FixedPoolResource`: take 16 blocks of 64 bytes and give them back, per block | 2.6 | |
| `boost::pool` / `std::pmr::unsynchronized_pool_resource` | **2.2** / 15 | |
| `BufferPool` / `GenerationPool` with its handles | 13–14 / 15–16 | 15 / 17 |
| `boost::lockfree::stack` of free objects / `std::pmr::synchronized_pool_resource` | 21 / 28–30 | 1000 / 780 |
| `malloc()` and `free()` (glibc) / oneTBB `scalable_malloc()` | **13** / 13 | **13** / 13 |
| `SmartCache::get()`, text as keys / a tenth are `put()` | **30** / **31** | **31** / **55** |
| `std::mutex`, `std::list` and `boost::unordered_flat_map`, the same | 38 / 38 | 430 / 420 |

| Restore lost pieces: compute 2 for 4, ns | 1 KB each | 64 KB each |
| :-- | --: | --: |
| `ErasureCoder` | 235 | 15,200 |
| ISA-L 2.31 | **221** | **13,900** |

| Loggers: a message with a number, a price and a name | p50 | p99 | p99.9 | written, per message |
| :-- | --: | --: | --: | --: |
| `Logger` | **8** | **26–190** | **190–320** | **186–205** |
| quill, macros | **8** | 170–190 | 290–490 | **188–195** |
| spdlog, asynchronous | 170–310 | 1000–1200 | 1800–2800 | 243–259 |

The first three columns are for the thread that logs, in groups of 16 with pauses; the last one is for a million messages without
a pause. There quill takes more memory instead of waiting, so that the caller still needs 10 ns, while ours waits (or drops
messages, if you prefer). quill can do more: many sinks for one logger, filters, a backtrace.

| Coroutines on one thread, ns | qbuem | Asio, `use_awaitable` |
| :-- | --: | --: |
| `co_await` a coroutine that returns at once | **12** | 20 |
| set a timer and cancel it, with 10,000 others | **46** | 410 |
| `co_await yield()`, `post()`: let others run, nobody waits for a socket | **56** | 232 |
| TCP, 64 bytes there and back, both ends on this thread, p50 | **2330** | 2540 |

Asio calls the handler of a timer that was cancelled, which is part of its number; ours does not. It also runs on Windows
and has serial ports and more kinds of completion.

### The format of messages

[The bytes between modules](design/messaging.md), Cap'n Proto 1.1.0 and FlatBuffers 23.5.26: from the struct of a program to
bytes, and back into the struct with everything checked. Debian 13 for arm64 in a virtual machine on an M1 Pro, GCC 14.2, `-O2`, the
middle of 15. Nanoseconds:

| | this library | Cap'n Proto | FlatBuffers |
| :-- | --: | --: | --: |
| 12 numbers: write | **1.9** | 105 | 94 |
| read | **4.9** | 54 | 25 |
| bytes | **88** | 104 | 120 |
| order with 6 texts and 3 lists: write | **44** | 243 | 239 |
| read | **121** | 460 | 154 |
| bytes | **188** | 272 | 256 |
| a text and 1000 `float`: write | **88** | 702 | 115 |
| read | 111 | 495 | **103** |
| look at one number in it, without reading the rest | cannot | 53 | **6** |

The two others are made for the last line, and to be used without a struct of your own: a program that builds its messages with
them from the beginning saves the step that is measured here. They also have other languages, and a description of the messages
that does not depend on a program. Messages are not packed.

With other versions of the struct, on macOS: the 12 numbers are read in 5.8 ns if both sides are the same, 6.8 if the
reader has one more, 20 if they are in another order, and 37 if no two of them are still neighbours.

The same order as JSON with qbuem-json has 337 bytes and took 635 ns to write and 334 to read (macOS).

## Tried and not adopted

- **Reusing the memory of coroutines** was here once: for HTTP requests it made no difference that could be measured, and
  memory errors would have stayed hidden from AddressSanitizer. It is adopted now, because it saves 15 to 45 % where no
  socket is involved, and because builds with a sanitizer do without it. Each thread keeps up to 128 KiB for that;
  `QBUEM_NO_RECYCLER` turns it off.
