# Getting started

## What it needs

- Linux (x86-64 or ARM64) or macOS on Apple silicon. No Windows. Other POSIX systems are not tested.
- GCC 13, Clang 18 or a current Xcode, and CMake 3.20.
- Optional on Linux: `liburing`, for the io_uring reactor. Without it there is epoll.

Nothing else: the library uses the C++23 standard library and the system. qbuem-json is only
fetched for its own tests and examples.

## Use it in a project

```cmake
include(FetchContent)
FetchContent_Declare(qbuem-stack
    GIT_REPOSITORY https://github.com/qbuem/qbuem-stack.git
    GIT_TAG        v3.0.0)
FetchContent_MakeAvailable(qbuem-stack)

add_executable(app main.cpp)
target_link_libraries(app PRIVATE qbuem-stack::qbuem)
```

Or install it, and use `find_package(qbuem-stack 3 REQUIRED)`:

```bash
cmake -B build -DCMAKE_BUILD_TYPE=Release -DQBUEM_BUILD_TESTS=OFF -DQBUEM_BUILD_EXAMPLES=OFF -DQBUEM_BUILD_BENCH=OFF
cmake --build build --parallel
cmake --install build --prefix /opt/qbuem
```

Link to less if you need less. Each component brings what it depends on:

| Component | Contains |
| :-- | :-- |
| `qbuem` | everything |
| `reactor` | tasks, reactors, dispatcher, timers |
| `pipeline`, `pipeline-graph`, `resilience`, `channel` | channels and pipelines |
| `http` | parser, router, HTTP client, HTTP/2 protocol, without the server |
| `net`, `io`, `codec`, `transport`, `server-base` | sockets, files, framing |
| `crypto`, `arena`, `buf`, `result`, `context`, `tracing`, `metrics` | headers only |

## A server

```cpp
#include <qbuem/qbuem_stack.hpp>

using namespace qbuem;

int main() {
  App app; // a thread per core

  app.get("/hello", [](const Request &, Response &res) { res.body("hello"); });

  app.get("/users/:id", [](const Request &req, Response &res) -> Task<void> {
    co_await sleep(10); // other requests go on
    res.header("Content-Type", "text/plain").body("user " + std::string(req.param("id")));
  });

  return app.listen(8080) ? 0 : 1; // until SIGINT or SIGTERM
}
```

A handler that returns `Task<void>` may wait with `co_await`. One that returns `void` must not
block: its thread serves other connections too. See [blocking work](02-core-and-async.md#work-that-blocks).

## Options of the build

| Option | Default | Meaning |
| :-- | :-- | :-- |
| `QBUEM_BUILD_TESTS`, `_EXAMPLES`, `_BENCH`, `QBUEM_INSTALL` | on, if this is the main project | |
| `QBUEM_IOURING` | on | Linux: build the io_uring reactor if liburing is found |
| `BUILD_SHARED_LIBS` | off | |
| `QBUEM_ENABLE_LTO` | off | link-time optimization |
| `QBUEM_ENABLE_NATIVE_CRYPTO` | off | compile for the machine of the build. Rarely needed: AES, SHA-2 and base64 choose their instructions when the program runs |
| `QBUEM_SANITIZE` | | `asan` (with UBSan) or `tsan` |
| `QBUEM_WERROR` | off | warnings are errors |

## Run the tests

```bash
cmake -B build -DQBUEM_SANITIZE=asan && cmake --build build --parallel && ctest --test-dir build
CXX=clang++ TIME=30 fuzz/run_fuzz.sh
```
