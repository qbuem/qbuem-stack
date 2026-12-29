# Is it enough for your project?

This page is meant to save you from a wrong decision, in either direction. It says what has been shown to work, what you have to add, and what you should not try.

## By kind of project

| Project | | What to know |
| :-- | :-- | :-- |
| Sensors, fusion, control loops on one machine | **fits** | [Signals](12-signals.md), pipelines, shared memory. Give the loop a thread of its own with [`TickLoop`](02-core-and-async.md#regular-work): a tick that is a coroutine was late by 2.4 ms in 1 % of the cases on macOS, the thread by 13 µs |
| Cameras and neural networks | **fits**, on Macs best | Core ML and Metal on a Mac. On Linux ONNX and others only with [a loader of yours](09-accelerators.md). No sound |
| A web service with a database and logins | **fits, with** a proxy for TLS and [three more libraries](15-together.md) | JSON, databases and logins are not in this one |
| Several processes on one machine | **fits** | [An example](13-web-to-worker.md) that goes on after a process was killed |
| A monolith of modules | **fits** | [Modules](17-modules.md), and [the same program in three shapes](21-shapes.md) |
| Services on several machines | **possible, in a network of your own** | [Links](22-links.md) connect your programs, without encryption. No message broker, no discovery, no gRPC client: take a broker and an orchestrator that exist |
| Jobs and events that must never get lost | **only with a database or broker** | all channels here are in memory |
| Anything on Windows | **no** | |
| Payment, medicine, control of machines that can hurt somebody | **not on its own word** | nobody outside of the project has audited it |

## What stands behind "fits"

- Each change is built with three compilers and tested on Linux (x86-64, ARM64) and macOS, also with AddressSanitizer, UndefinedBehaviorSanitizer and ThreadSanitizer. The parsers are fuzzed.
- The examples of this site are compiled, and the larger ones run and check themselves.
- All numbers have been measured, and [Performance](../performance.md) says how. Also where others are faster.

## What has not been shown

- **Months in production.** The library is young, and few use it.
- **Linux on a real machine.** The numbers for Linux come from a virtual machine. Measure yours.
- **A real network.** Servers and links were measured on one machine, with the client beside them.
- **Cameras on Linux**: tested without a real device.
- **Runs over weeks**, with all that happens slowly: memory that grows bit by bit, clocks that are set, disks that fill up.

## How to find out for your project

Do not begin with the whole. Build the *narrowest way through*: one real input, one real calculation, one real output, and nothing else. It should answer these questions:

```mermaid
%% title: From the narrowest way through to the first real version
flowchart TD
  a[One way through] --> b{Fast enough,<br/>99 of 100?}
  b -->|yes| d{Survives kill -9<br/>and a slow part?}
  d -->|yes| e{Ran for a day,<br/>memory constant?}
  e -->|yes| f[Build the rest]
  b -->|no| c[Measure each part,<br/>change it, begin again]
  d -->|no| c
  e -->|no| c
```

1. **Write the numbers down first**: how many per second, how late at most, how much memory. "Fast" cannot be tested.
2. **Put your own test into CI** with `-fsanitize=address,undefined` and `-fsanitize=thread`.
3. **Fix the version** of the library, and read [the changes](https://github.com/qbuem/qbuem-stack/blob/main/CHANGELOG.md) before you take a new one: major versions break things.
4. **Keep the way out open.** If your modules know messages and interfaces instead of the classes of this library, each part can be replaced.
