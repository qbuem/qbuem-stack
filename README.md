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

**[Getting started](docs/guide/01-getting-started.md)** · [Guide](docs/guide/README.md) ·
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

- **a server with TLS or HTTP/3 in the program itself.** There is neither; put a proxy in front. The HTTP client can do
  https if you link to `qbuem-stack::tls`, which needs OpenSSL
- a framework that many others have run for years. This one is young, few people use it, and nobody outside the
  project has audited it
- Windows
- a stable interface: version 3 has changed much, see [CHANGELOG.md](CHANGELOG.md)
- maximum speed on macOS: a round trip takes 24 µs there

## What is in it

| | | |
| :-- | :-- | :-- |
| **Tasks and threads** | `Task`, reactors with epoll, io_uring or kqueue, timers, fixed time steps, a pool for blocking work | [Guide](docs/guide/02-core-and-async.md) |
| **Pipelines** | channels, stages with several workers, graphs, changes at run time, retry, circuit breaker, dead letters, saga, windows | [Guide](docs/guide/03-pipeline.md) |
| **HTTP** | server and client, router, middlewares, static files, streams, server-sent events, templates | [Guide](docs/guide/04-http-and-server.md) |
| **WebSocket, gRPC** | rooms and broadcast; all four kinds of gRPC calls, server only | [Guide](docs/guide/04-http-and-server.md#websocket) |
| **Security** | password hashes, authenticated encryption, HMAC, checking JWTs (HS256, RS256), rate limits, CORS | [Guide](docs/guide/05-crypto-and-security.md) |
| **Network, files** | TCP, UDP, Unix sockets with file passing, files, shared memory | [Guide](docs/guide/06-net-io-shm.md) |
| **Memory, data** | arenas, pools, hash map, cache, spatial indexes, Reed-Solomon codes | [Guide](docs/guide/07-buffers-codecs-middleware.md) |
| **Operation** | settings, secrets, tracing with OTLP, Prometheus metrics, interfaces for databases | [Guide](docs/guide/08-db-tracing-config.md) |

Drivers for PostgreSQL, MySQL, SQLite and Redis: [qbuem-db](https://github.com/qbuem/qbuem-db). JSON:
[qbuem-json](https://github.com/qbuem/qbuem-json). Login with OAuth: [qbuem-auth](https://github.com/qbuem/qbuem-auth).

## Use it

```cmake
include(FetchContent)
FetchContent_Declare(qbuem-stack
    GIT_REPOSITORY https://github.com/qbuem/qbuem-stack.git
    GIT_TAG        v3.0.0)
FetchContent_MakeAvailable(qbuem-stack)
target_link_libraries(app PRIVATE qbuem-stack::qbuem)
```

`find_package(qbuem-stack 3)` works after `cmake --install`. There are
[components](docs/guide/01-getting-started.md#use-it-in-a-project) if you need only a part.

| CMake option | Default | |
| :-- | :-- | :-- |
| `QBUEM_BUILD_TESTS`, `QBUEM_BUILD_EXAMPLES`, `QBUEM_BUILD_BENCH`, `QBUEM_INSTALL` | on if built by itself | |
| `QBUEM_IOURING` | on | the io_uring reactor, if `liburing` is found. Epoll stays the default |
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

## License

[MIT](LICENSE)
