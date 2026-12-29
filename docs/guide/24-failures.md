# When things go wrong

A queue is full, a service is gone, the memory is used up, your own function throws. This chapter says for all parts of the library what happens then, and what is left for you to decide.

<!-- cpp-all:
namespace stock {
struct Left { int32_t left; };
struct Reserve { using Answer = Left; int64_t order = 0; int32_t quantity = 1; };
using Api = Protocol<Reserve>;
}
-->

## Rules for all parts

1. **What can be expected is a `Result`**, not an exception: a lost connection, a full queue, a time limit, a wrong input.
2. **What you throw stays where it belongs.** An exception in a handler, a stage or a job is an error of that request, item or job. The others go on.
3. **What nobody can catch is reported.** The exception of a coroutine that nobody awaits, or of a callback, goes to `set_unhandled_exception_handler()`, or to stderr if there is none. The program goes on.
4. **No memory is `std::bad_alloc`** for whoever asked for something, and that has not been done. Whoever waits is woken without memory, and `close()` and `stop()` of modules, jobs and stages need none either.
5. **A wait with a limit has one.** If there is no memory for the timer it ends at once with an error. It does not become a wait without end.
6. **What runs for a long time survives a failure.** Loops that accept connections, take messages or run jobs lose one connection, message or job, and take the next one.

```mermaid
%% title: Where an error goes
flowchart TD
  e[something fails] --> a{Does somebody wait for it?}
  a -->|yes| r["it gets the error: a Result, or the exception"]
  a -->|no| b{Is it an item of a pipeline?}
  b -->|yes| o["on_error of the stage, or a DeadLetterQueue"]
  b -->|no| h["set_unhandled_exception_handler(), or stderr"]
```

A handler for the third rule belongs into every program. If it is better for yours to end and be started again, the handler is the place for that, too:

```cpp
void at_the_start() {
  set_unhandled_exception_handler([](std::exception_ptr e) {
    try {
      std::rethrow_exception(e);
    } catch (const std::exception &x) {
      std::fprintf(stderr, "nobody caught: %s\n", x.what());
    }
  });
}
```

## Too much to do

Every queue between two sides that do not wait for each other has an end. There is none for what your own code piles up:

- `Dispatcher::post()` and `spawn()`: each call takes memory until it has run.
- an `OffloadPool` without `set_most_waiting()`.
- `FetchClient`: a connection for each request that is under way. `set_max_idle_per_host()` limits only those that are kept.
- a response that is written in pieces without `co_await` of `flush()`.

So limit what comes in, and these have a limit as well. When a queue is full there are three answers, and none of them is right everywhere:

- **Wait**: nothing is lost, and whoever sends becomes as slow as whoever receives. Right between the steps of one calculation.
- **Refuse**: the sender knows at once and can do something else. Right where requests come in from outside.
- **Leave out**: the newest counts. Right for progress, pictures, measured values.

| Where | Waits | Refuses at once | Leaves out |
| :-- | :-- | :-- | :-- |
| channels, `SHMChannel` | `send()` | `try_send()`: false | |
| pipelines and stages | `push()` | `try_push()`: false | |
| `MessageBus` | `publish()` | | `try_publish()`: false if somebody did not get it |
| `SHMPublisher` | | | the oldest. Each receiver sees how many in `lost()` |
| a module | `send()`, not longer than its limit | `tell()`, `ask()`: `no_buffer_space` | |
| a link to another process | `send()` | after `window` messages under way: `no_buffer_space` | |
| `Jobs` | | `start()`: `no_buffer_space` | `progress()` |
| `OffloadPool` | | with `set_most_waiting()`: `no_buffer_space` | |
| `ConnectionPool` | `acquire()`, not longer than `acquire_timeout_ms` | | |
| the web server | `flush()` of a response, and the body of a request | `set_max_connections()`: 503 | |
| a WebSocket | | a client that has more than `max_send_queue` to take is disconnected | |
| pictures for viewers | | | the viewer misses some, up to the next key picture |
| `Logger` | with `wait_if_full` | | otherwise messages, and says how many |

**Put the refusal at the entrance.** A request that is refused after 1 ms costs nearly nothing. One that is given up after three steps has cost the work of all three.

```cpp
void entrance(OffloadPool &pool, App &app) {
  app.set_max_connections(10'000); // more get 503
  pool.set_most_waiting(200);      // more get an error at once, instead of an answer after a minute
}
```

## Somebody does not answer

If the reason is a short one, the best answer is to ask again. But only if nothing happens twice: see [what an error means](14-concepts.md#when-something-fails). `retry()` does what belongs to it:

```cpp
Task<Result<stock::Left>> reserve(Address<stock::Api> to, CircuitBreaker &stock_works, int64_t order) {
  co_return co_await retry(
      [&](auto left) { return to.ask(stock::Reserve{.order = order}, left); },
      {.attempts = 4, .limit = 2s, .breaker = &stock_works});
}
```

- **Only what is safe.** Without `again` it repeats only what surely has not been done: `not_connected`, `no_buffer_space`, `connection_refused`. The stock knows the number of the order and reserves only once for it, so here `.again = &may_pass` would be right as well: it also repeats after a connection was lost.
- **One time limit for everything.** The function gets what is left. So the caller has its answer after 2 s, however many tries there were.
- **Pauses** become twice as long each time, with a random part, so that not all come back at the same moment.
- **The circuit breaker** belongs to the service, not to the request: one for all who ask. After five failures in a row nobody asks for a while, and all get their error at once. A service that is coming back is not flooded.

In a pipeline `RetryAction` and `CircuitBreakerAction` do [the same for a stage](03-pipeline.md#when-something-fails).

A stage, a handler or whatever you give to `with_timeout()` can be destroyed at a `co_await`, when its time is over or there is no memory to wait for it. Destructors run then, as with an exception. Do not refer to local variables from a `TaskGroup` or from `spawn()` in such a coroutine: those tasks go on.

**Retry in one place only.** If three layers try three times each, one request becomes 27.

## What is lost when

| What goes away | What is lost | What comes back by itself |
| :-- | :-- | :-- |
| a process behind a link | questions under way: `connection_reset`. Events under way, silently | the connection, with pauses from 10 ms to 1 s |
| a process with shared memory | what it had taken out and not finished | its places in the channel and its blobs, for the others |
| one of several modules behind a `Spread` | nothing that is safe to repeat | the others take over |
| the machine | everything in memory: channels, inboxes, jobs, dead letters | |
| the disk is full | the recorder leaves pictures out, and counts them | recording, with the next key picture |

What must not get lost has to be in a database before you say yes. How to do that together with a message: [stored, but not told](16-architecture.md#stored-but-not-told).

## No memory

On most systems a program is killed before `new` fails. It does happen with a limit for the address space, with `ulimit -v`, and with very large requests. The library is tested for it: [`no_memory_test.cpp`](https://github.com/qbuem/qbuem-stack/blob/main/tests/no_memory_test.cpp) lets each allocation of each scenario fail once, and then checks that everything ends, that nothing is lost without a word, and that the next request works.

What that means for your own code:

- Catch `std::bad_alloc` where you can do without the result: around a request, not around each line.
- A coroutine that serves others, such as `co_await box.serve(module)`, can fail **before it begins**, if there is no memory for the coroutine itself. Then nobody serves. If your program has to survive that, begin it again.
- A link that has no memory for what arrives, such as a large `Blob`, closes the connection, as nobody could tell what is missing. All questions under way get `connection_reset` at once, and the link connects again. `max_blobs` limits how much that can be.
- `noexcept` on a function that allocates turns no memory into the end of the program.

## Before production

- [ ] A handler for exceptions that nobody catches is set, and somebody reads what it writes.
- [ ] Each entrance has a limit, and you have seen what a client gets when it is reached.
- [ ] Each `ask()` has a time limit that is shorter than that of whoever asks you.
- [ ] Only one layer repeats. What it repeats has a key, or may be done twice.
- [ ] You have killed each process once while it was working, with `kill -9`, and looked at what the others did.
