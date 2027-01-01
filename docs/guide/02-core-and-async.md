<!-- cpp-all:
struct Row { int id; };
inline Task<Result<Row>> load(int id) { co_return Row{id}; }
inline Task<Result<size_t>> read_something() { co_return size_t{0}; }
inline void on_error(std::string_view) {}
inline void update(uint64_t) {}
-->
# Tasks and threads

## Task

A function that returns `Task<T>` and uses `co_await` or `co_return` is a coroutine. It begins to run
when somebody awaits it. Errors that one has to expect are values: `Result<T>` is
`std::expected<T, std::error_code>`.

```cpp
Task<Result<int>> twice(int id) {
  auto row = co_await load(id);
  if (!row) co_return unexpected(row.error());
  co_return row->id * 2;
}
```

```mermaid
%% title: The life of a task
stateDiagram-v2
  direction LR
  [*] --> Created: call it
  Created --> Running: co_await, spawn
  Running --> Waiting: nothing there yet
  Waiting --> Running: it has come
  Running --> Done: co_return
  Done --> [*]
```

- **A `Task` that nobody awaits does nothing.** Start it with `Dispatcher::spawn()`, a `TaskGroup`, or
  `resume()`. `detach()` does not start it; it only says that the coroutine cleans up after itself.
- An exception goes to whoever awaits. If nobody does, it goes to `set_unhandled_exception_handler()`,
  or to stderr if there is no handler, and the program goes on. See [when your code throws](#when-your-code-throws).
- Parameters by reference must live until the task has ended. This matters most for lambdas: a coroutine
  lambda refers to its captures, so the lambda object has to outlive the task. Pass values instead.

### What GCC does wrong

**After `co_return a && co_await b;` GCC 13 and 14 run `b` even if `a` is false**, and give no warning. It is the same with
`||` and `?:`, in the condition of a loop, in the arguments of a function, and in an `if` where something without a
`co_await` comes last. If `a` was to protect `b`, the program reads what is not there. Clang is right everywhere, so a program
that works on a Mac can fail on Linux. Safe with both is only the last operand of a plain `if`. Write everything else as
two statements:

```cpp
Task<Result<int>> first_of(TcpStream *conn) {
  std::array<std::byte, 1> b{};
  if (conn != nullptr && !co_await conn->read_exact(b)) co_return -1; // right with all of them
  if (conn == nullptr) co_return 0; // not: co_return conn ? co_await conn->read_exact(b) : ...
  co_return static_cast<int>(b[0]);
}
```

`tool/check_co_await.py src` of this repository finds such places in your code too.

## Threads

A `Reactor` waits for sockets and timers in one thread. A `Dispatcher` has several, each with its own.
`App` contains one. Why it is done that way: [Waiting without a thread](14-concepts.md#waiting-without-a-thread).

```mermaid
%% title: Who has whom
classDiagram
  class App {
    get(), post(), ws()
    listen(port)
  }
  class Dispatcher {
    spawn(task), spawn_on(n, task)
    post_to(n, function)
    run(), stop(), drain()
  }
  class Reactor {
    one for each thread
    sockets, timers, functions
  }
  class Task {
    runs on the thread that begins it
  }
  class OffloadPool {
    threads that may block
    run(function)
  }
  App *-- Dispatcher
  Dispatcher *-- Reactor
  Reactor --> Task : goes on with
  Task ..> OffloadPool : co_await run
```

| To begin something | On which thread | When |
| :-- | :-- | :-- |
| `co_await task` | this one | now, and wait for the result |
| `group.spawn(task)` | this one | now, and wait for all later |
| `threads.spawn(task)` | the next in turn | when it gets there |
| `threads.spawn_on(n, task)` | that one | likewise |
| `pool.run(f)` | one of the pool, which may block | as soon as one is free |


```cpp
Task<void> job(int n) {
  co_await sleep(100);
  std::cout << n << '\n';
}

int main() {
  Dispatcher threads(4);
  std::thread runner([&] { threads.run(); }); // returns after stop()
  threads.spawn(job(1));                      // on any thread
  threads.spawn_on(2, job(2));                // on that one
  threads.post_to(0, [] { std::cout << "a function, no coroutine\n"; });
  threads.drain(std::chrono::seconds{1});     // wait for the jobs
  threads.stop();
  runner.join();
}
```

```mermaid
%% title: One turn of a reactor. It begins again until stop()
flowchart LR
  a[wait in the kernel] --> b[callbacks of sockets]
  b --> c[coroutines that can go on]
  c --> d[functions of post]
  d --> e[timers that are over]
  e --> a
```

Everything in this circle runs one after the other. If one step takes 10 ms, all the others come 10 ms later: that is why long
work belongs [elsewhere](#work-that-blocks).

A coroutine stays on the thread where it waits. Objects used by one thread only need no lock, and that is
where the speed comes from: keep the data of a connection on its thread.

| | Reactor | Notes |
| :-- | :-- | :-- |
| macOS, BSD | kqueue | |
| Linux | epoll | the default |
| Linux, on request | io_uring | `make_reactor(ReactorKind::IoUring)`, `App(threads, ReactorKind::IoUring)`. Used for readiness. Faster than epoll with many small requests at once in our tests, not with few. Containers often forbid it. |

The same tests run on all of them.

### Low latency

A thread that sleeps has to be woken, and on another CPU that takes ten times as long as everything else. If a CPU
can be spared for it, let the thread look for work before it sleeps:

```cpp
Dispatcher threads(2);
pin_reactor_to_cpu(threads, 0, 2); // Linux; <qbuem/core/numa.hpp>
pin_reactor_to_cpu(threads, 1, 3);
threads.set_busy_poll(std::chrono::milliseconds{1});
```

`App` and `Reactor` have `set_busy_poll()` as well. Never with more such threads than CPUs: they would keep each
other waiting. [Numbers](../performance.md#first-where-the-threads-are).

If other programs keep the CPUs busy, a thread that is woken has to wait until one of them is stopped, which can take
milliseconds. `set_realtime()` puts the threads of a `Dispatcher` or `App` before all ordinary ones:

<!-- cpp: Dispatcher threads(2); -->
```cpp
threads.set_realtime({.period = 1ms, .work = 200us, .within = 1ms}); // before run()
```

On a Mac whose CPUs were all busy the p99 between two threads went from 1300 to 14 µs. Use it for threads that sleep most of
the time, and not together with `set_busy_poll()`. Linux only allows it with `CAP_SYS_NICE` or a limit for `rtprio`; `realtime_error()` says
whether it worked. For threads of your own there is `Thread::set_current_realtime()`.

Functions that seldom wait, like `Response::flush()`, `Request::read()` or `push()` of a pipeline, return a
`Step<T>`: the value if it is there, or a `Task`. `co_await` it like a task. Return one from your own functions, and
no memory is allocated unless they do wait:

```cpp
Step<int> cached(int key, std::unordered_map<int, int> &cache) {
  if (const auto it = cache.find(key); it != cache.end()) return it->second;
  return [](int k) -> Task<int> {
    co_await sleep(10); // ask somebody
    co_return k * 2;
  }(key);
}
```

If you write an awaiter of your own whose coroutine another thread resumes: from that moment the coroutine, and the
awaiter in it, may be gone, so `await_suspend()` must not touch them any more. With Clang 18 that goes for its local
variables, too, if the awaiter has no members and is awaited in a loop: they are kept in the coroutine. Mark such an
`await_suspend()` with `[[gnu::noinline]]`. GCC 14, Apple clang 21 and Clang 23 do not need it.

## Several things at once

```mermaid
%% title: Three tasks take as long as the slowest of them, not as long as all together
sequenceDiagram
  participant A as all()
  participant G as TaskGroup
  participant T as Three load()
  A->>G: spawn, spawn, spawn
  G->>T: begin
  A->>G: co_await join_all()
  Note over A: sleeps
  T-->>G: 2
  T-->>G: 1
  T-->>G: 3
  G-->>A: results in the order 1, 2, 3
```

```cpp
Task<Result<std::vector<Row>>> all(std::vector<int> ids) {
  TaskGroup group;
  for (int id : ids) group.spawn(load(id));
  co_return co_await group.join_all<Row>(); // in this order, or the first error
}
```

### The same for many items, so many at once

A `TaskGroup` begins all of them, and with 10,000 items that is 10,000 questions to your database at the same moment. `for_all()` has a limit:

```cpp
#include <qbuem/core/for_all.hpp>

Task<void> report(std::vector<int> ids) {
  const auto rows = co_await for_all(ids, load);                      // one after the other
  const auto same = co_await for_all(ids, load, {.at_once = 4});      // four at the same time: as soon as one has ended the next begins
  const auto each = co_await try_all(ids, load, {.at_once = 4});      // some may fail
  if (!rows || !same) co_return;                                      // Result<std::vector<Row>>, in the order of ids
  for (const auto &one : each) if (!one) on_error(one.error().message()); // std::vector<Result<Row>>
}
```

| | `for_all()` | `try_all()` |
| :-- | :-- | :-- |
| gives | all values, or the first error | a `Result` for each item |
| after an error | no more are begun. It returns when those under way have ended | goes on |

- **One after the other is the default**, and a number switches between the two. So it can come from a file with settings.
- **All run in this thread**, one until it waits, then the next. That helps if they wait: 100 items that wait for 5 ms each took 520 ms one after the
  other, 126 ms with 4 at once and 35 ms with 16 (M1 Pro). For computations it does nothing: take a [`Team`](23-several-cpus.md#one-computation-on-several-cpus).
- Variables that they share need no lock, as long as nobody keeps a value over a `co_await` and writes it back afterwards, and none of them goes on in another thread.
- **More is not always faster.** Whoever is asked has a limit, too: the connections of a pool, one GPU. Measure it, and take the smallest number that helps.
- If the function has a second parameter, it gets a `std::stop_token`. It says that one of the others has failed, or that `options.stop` has come.
- Inside of `with_timeout()` what is under way is destroyed when the time is over. Nothing goes on by itself, as it would with a `TaskGroup`.

## Giving up

```cpp
Task<void> patient(std::stop_token stop) {
  auto a = co_await with_timeout(read_something(), 500ms); // errc::timed_out
  auto b = co_await with_stop(read_something(), stop);     // errc::operation_canceled
  if (!a || !b) on_error("too late");
}
```

It works with what channels give as well: `co_await with_timeout(channel.recv(), 1s)` is a `Result<std::optional<T>>`.
What has not been received in time stays in the channel.

```mermaid
%% title: with_timeout(): what comes first counts
sequenceDiagram
  participant C as Your coroutine
  participant T as with_timeout
  participant I as Inner task
  C->>T: co_await with_timeout(task, 500ms)
  T->>I: start
  alt it is ready in time
    I-->>T: value
    T-->>C: Result with the value
  else 500 ms are over
    T->>I: destroy it: sockets and timers are given back
    T-->>C: errc::timed_out
  end
```

The inner task is destroyed where it waits, its destructors run, and its sockets and timers are taken
back. It has to wait on the same reactor. What another thread is doing for it cannot be interrupted.

## Work that blocks

Files, `getaddrinfo()`, long calculations and libraries that block belong into other threads:

```cpp
Task<std::string> hash(OffloadPool &pool, std::string password) {
  co_return co_await pool.run([password = std::move(password)] {
    return crypto::password_hash(password).value_or("");
  });
}
```

```mermaid
%% title: Blocking work in an OffloadPool
sequenceDiagram
  participant C as Coroutine
  participant R as Its reactor
  participant P as Thread of the pool
  C->>P: co_await pool.run(f)
  Note over R: serves other coroutines
  P->>P: f() may block
  P->>R: ready
  R->>C: goes on with the result, on its own thread
```

There and back takes some 5 to 20 µs, so it is not worth it for less than about 50 µs of work. With
`pool.set_busy_poll()` and a reactor that has it too it is below 1 µs, while the thread occupies a CPU.

Work that comes in small pieces can stay on the thread: `co_await yield()` after every 100 µs or so lets sockets, timers
and other coroutines have a turn.

Loops over a channel, a stream, an `Inbox` or a socket do that by themselves: `co_await` lets the others go first after
about 100 µs, even if the next item is there already. One that only calls `try_recv()` does not, and neither does a single
item that takes long.

### When your code throws

What you hand to the library is of two kinds.

| It throws | What happens |
| :-- | :-- |
| A handler of a route, a stage of a pipeline, a handler of a message | an error of that request, item or message, and nothing else |
| `on_message`, `on_open` of a WebSocket | that connection ends with code 1011 |
| `on_request` of a WebSocket | the client gets status 500 |
| What only looks on: `on_error`, `on_state_change`, `on_rollback`, observers, access logs, `on_close`, the output of a `Logger` | it is reported, and everything goes on |
| `spawn(task)`, and nobody awaits it | that coroutine ends, it is reported, and everything else goes on |
| `post()`, a callback of a timer or an fd that you have registered yourself | it is reported, and the next one runs. If you call `poll()` yourself, it comes out there |

"Reported" means `set_unhandled_exception_handler()`, or a line on stderr if there is none. A program that has to stay up
should set one in any case.

A limit such as `std::chrono::milliseconds::max()` means for ever, everywhere where a duration is asked for.

## Regular work

| | For | Precision |
| :-- | :-- | :-- |
| `co_await sleep(10)`, `sleep(250us)` | timeouts, polling | never early; late by what the system needs to wake a thread, or by 1 to 2 µs with `set_busy_poll()` |
| `MicroTicker` | intervals below a millisecond; missed ticks are left out | µs, uses CPU while it waits for the last part |
| `TickLoop` | simulation: every tick happens, late ones are caught up | the same with `run_pinned()` |
| `TickScheduler` | several systems at different rates on a `TickLoop`, pause, slow motion, seeds | |

```cpp
void simulate() {
  TickLoop loop({.interval = 50ms, .max_catchup = 4});
  loop.run_pinned([&](TickInfo t) {
    update(t.index);
    if (t.index == 100) loop.stop();
  });
  std::cout << loop.stats().jitter_p99_ns << " ns late in 99% of the cases\n";
}
```

No program on a normal system can promise a tick: the system may run something else.

## Logging

```cpp
int main() {
  Logger log({.write = RotatingFile("app.log", 100 << 20, 5)}); // or .out = a FILE *; stderr if you say nothing
  std::string customer = "Kim";
  log.info("order {} at {:.2f} for {}", 17, 9.5, customer);     // like std::format, checked by the compiler
  log.set_level(LogLevel::Warn);                                // from any thread, at any time
}
```

gives `2026-01-31T23:59:59.123456Z INFO  [1] order 17 at 9.50 for Kim`, or JSON with `.format = LogFormat::Json`.

The thread that logs copies the arguments and goes on, which takes about 8 ns; another one puts them into words and
writes them, at the latest after a millisecond. Types that it cannot copy safely are formatted at once: see the table in
`logger.hpp`. If messages come faster than they can be written, they are dropped and counted, or, with
`.wait_if_full = true`, the thread waits. What a crash finds in memory is lost; `fatal()` and `flush()` return when
everything is written.

`AsyncLogger` is an access log that a thread of its own formats and writes. If that thread cannot keep up,
lines are dropped and counted; requests do not wait.

```cpp
int main() {
  AsyncLogger log;
  log.start();
  App app;
  app.set_access_logger(log.make_callback());
  return app.listen(8080) ? 0 : 1;
}
```
