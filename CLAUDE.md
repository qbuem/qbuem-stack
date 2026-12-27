# Working on qbuem-stack

C++23, Linux and macOS. What the library does: [README.md](README.md), [docs/guide](docs/guide/README.md).

## Rules

- **English** in code, comments, documentation and messages.
- **No dependencies**, not even optional ones, anywhere in this repository: the C++ standard library and the operating system,
  also for tests, benchmarks and examples. `tool/check_dependencies.py` checks it. What needs another library is an interface
  here (`set_tls()`, `add_loader()`, `add_encoder()`, `add_opener()`, the format of `EntityRouter`) and is written elsewhere.
- **No claims without a measurement.** Say with what and on which machine it was measured, and when something is *not*
  good. Words like "zero latency" or "maximum performance" do not belong here.
- Errors are values: `Result<T>`. Exceptions of user code are caught where a task would otherwise be lost.
- Nothing on a reactor thread may block. The kernel's non-blocking calls, or `OffloadPool`.
- Data from outside has a limit, for its size and for the time it may take.
- A public function says who may call it (which threads) and how long the arguments must live.

## Coroutines: what goes wrong

- A `Task` starts when it is awaited or resumed; `detach()` does **not** start it. Use `Dispatcher::spawn()`.
- A lambda with captures that is a coroutine refers to its closure. If it is spawned, the closure must live longer:
  use a function with parameters. `tool/check_coro_spawn.sh` looks for this.
- References as parameters of a spawned coroutine dangle. Take values.
- After every `co_await` the world may have changed: iterators, `this`, the connection.
- GCC 13 has errors with some aggregates and temporaries in `co_await` expressions. Name the value first.

## Where things are

| | |
| :-- | :-- |
| `include/qbuem/version.hpp` | the version; CMake reads it |
| `include/qbuem/`, `src/` | headers; reactors, dispatcher, HTTP, server |
| `CMakeLists.txt` | one `qbuem_module()` per component, with what it depends on |
| `tests/`, one directory per module | `support/`: what tests are written with; `whole/`: questions to all modules; `conformance/`: h2spec and curl; `package/`: the installed library from outside |
| `tests/whole/soak.cpp`, `tool/soak.py` | hours of work with processes that are killed |
| `fuzz/run_fuzz.sh` | all fuzzers: `CXX=clang++ TIME=30 fuzz/run_fuzz.sh` |
| `bench/` | `cmake --build build --target run_bench` |
| `tool/` | checks that CI runs |

## Before a pull request

```bash
cmake -B build && cmake --build build -j && ctest --test-dir build --output-on-failure
cmake -B build-asan -DQBUEM_SANITIZE=asan && cmake --build build-asan -j && ctest --test-dir build-asan
cmake -B build-tsan -DQBUEM_SANITIZE=tsan && cmake --build build-tsan -j && ctest --test-dir build-tsan
tool/check_headers.sh && python3 tool/check_docs.py
```

A bug gets a test that fails without the fix. A parser gets a fuzzer. A reactor feature is tested with every
reactor: `tests/support/reactor_kinds.hpp`. A change of behaviour gets a line in `CHANGELOG.md`.

To release, set the version in `version.hpp`, add its section to `CHANGELOG.md`, and push a tag `vX.Y.Z`:
`release.yml` tests again and builds the packages.
