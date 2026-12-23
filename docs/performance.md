# Performance

Every number here was measured with the programs in [`bench/`](../bench/) or against the server of the
conformance tests. Your numbers will be others: measure on your machine, with your load.

- **Machine**: Apple M1 Pro. "macOS" is the machine itself with Apple clang; "Linux" is Ubuntu 24.04 with
  GCC 14 in a virtual machine on it. No x86 machine was at hand; CI prints numbers for x86-64 and arm64 with
  every run, from shared machines, which are not steady enough to publish.
- **Loopback**: no network card and no cable. Over a network its latency is added, and it is usually larger
  than everything below.
- **No comparison** with other frameworks. We have not made one that would be fair to them.

## HTTP

`bench/bench_server`: a server with **one** thread, a client that uses plain sockets. The time includes the system
calls of the client. HTTP/1.1, kept connections.

| | p50 | p99 | p99.9 | Requests/s |
| :-- | --: | --: | --: | --: |
| Linux epoll, 1 connection | 3.0 µs | 7.6 µs | 17 µs | 314,000 |
| Linux io_uring, 1 connection | 3.3 µs | 3.8 µs | 14 µs | 293,000 |
| macOS, 1 connection | 24 µs | 51 µs | 94 µs | 41,000 |
| Linux epoll, 64 connections at once | 144 µs for all 64 | 218 µs | 288 µs | 413,000 |
| macOS, 64 connections at once | 361 µs for all 64 | 800 µs | 833 µs | 153,000 |

- A handler that is a function allocates no memory per request; one that is a coroutine, four times.
- macOS takes long to wake a thread. It is fine for development; serve from Linux.
- io_uring is **not** faster here for HTTP/1. It is for HTTP/2 with many streams, below. Epoll is the default.

HTTP/2 without TLS on Linux, one server thread, measured with `h2load`:

| Connections × streams | Requests/s |
| :-- | --: |
| 1 × 1 | 158,000 |
| 1 × 100 | 655,000 |
| 16 × 32, epoll | 720,000 |
| 16 × 32, io_uring | 1,120,000 |
| gRPC, unary, 1 × 1 | 110,000 |
| gRPC, unary, 8 × 32 | 366,000 |

The client of the library: 29 µs for a request on a kept connection, 114 µs on a new one (macOS, loopback).

## Between threads and processes

| | Linux | macOS |
| :-- | --: | --: |
| `AsyncChannel`: `try_send` and `try_recv`, one thread | 6.7 ns | 7.7 ns |
| `SpscChannel`: the same | 8.1 ns | 7.9 ns |
| `SpscChannel`: two threads, per value | 37 ns | 48 ns |
| `SHMChannel`: `try_send` and `try_recv`, one thread | 9.6 ns | 10.3 ns |
| `SHMChannel`: two threads, per value | 11 ns | 3 ns |
| `SHMChannel`: a waiting receiver is woken, p50 / p99 | 40 / 200–480 µs | 78 / 1000–2000 µs |
| `SHMChannel`: values that follow closely, p50 / p99 | 3.3 / 4–7 µs | 8.6 / 23 µs |

- A waiting thread is woken by the system, and that takes most of the time. If tens of microseconds are too many,
  let the receiver call `try_recv()` in a loop, which occupies a CPU.
- `SpscChannel` is **not** faster than `AsyncChannel` when both sides spin without a pause: the two then take the
  same cache lines from each other.

## Cryptography

| 1 thread | macOS | Linux |
| :-- | --: | --: |
| AES-128-GCM, 64 KiB | 7.3 GB/s | 7.0 GB/s |
| ChaCha20-Poly1305, 64 KiB | 1.2 GB/s | 0.8 GB/s |
| SHA-256, 64 KiB | 2.2 GB/s | 2.2 GB/s |
| SHA-512, 64 KiB | 1.5 GB/s | 1.4 GB/s |
| HMAC-SHA-256 of 64 bytes, prepared key | 91 ns | 95 ns |
| RSA-2048, verify | 38 µs | 34 µs |

OpenSSL on the same machine is faster or equal: 8.4 GB/s for AES-128-GCM, 1.8 for ChaCha20-Poly1305,
2.4 for SHA-256, 14 µs for RSA. The code here exists so that no library is needed, not because it is faster.

## Smaller parts

| | Linux | macOS |
| :-- | --: | --: |
| Parse a request of 74 bytes | 101 ns | 116 ns |
| Parse one with 13 headers | 337 ns | 298 ns |
| Find a route, literal | 55 ns | 44 ns |
| Find a route with one parameter | 117 ns | 72 ns |
| `Arena`, 64 bytes | 3.2 ns | 3.1 ns |
| `malloc` and `free`, 64 bytes | 7.5 ns | 13.5 ns |
| `SmartCache::get`, 1 thread / each of 4 threads | | 24 / 25 ns |
| A tracing span without exporter | | 35 ns |

## Measure

```bash
cmake -B build -DQBUEM_BUILD_TESTS=OFF -DQBUEM_BUILD_EXAMPLES=OFF
cmake --build build -j --target run_bench
build/bench/bench_server uring     # Linux: with io_uring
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
5. Pin threads to CPUs (`pin_reactor_to_cpu()`) if the machine has nothing else to do.
6. `ReactorKind::IoUring` for HTTP/2 with many streams.

## Tried and not adopted

- **Reusing the memory of coroutines** instead of allocating it: four allocations less per request, the same p50 and
  p99, 2 % more requests per second, which is within the variation between runs. In return memory errors would stay
  hidden from AddressSanitizer.
