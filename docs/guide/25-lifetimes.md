# Who lives how long

Most crashes of C++ programs at their end, and many before, have one cause: something is used that is gone. This chapter says for all parts of the library who owns what, what may be destroyed before what, and how a program ends well.

## In short

1. **Declare first what the others use**: `Dispatcher` or `App`, then modules, pipelines and links, then what talks to them. C++ destroys local variables and members in the reverse order, so what was declared first goes last.
2. **End from the outside to the inside**: no new requests, then no new items, then wait, then stop the threads.
3. **Give values or `shared_ptr` to coroutines**, not references to something that may go first.

```mermaid
%% title: Declared from top to bottom, destroyed from bottom to top
flowchart TD
  a["1. settings, loggers, tracers"] --> b["2. Dispatcher"]
  b --> c["3. channels, pools, inboxes, shared memory"]
  c --> d["4. pipelines, graphs, doors, links"]
  d --> e["5. App, whose handlers use all of them"]
```

## Why the dispatcher comes before the pipeline

A worker that has nothing to do sleeps in the list of its channel, and leaves there which reactor shall wake it. The reactors belong to the dispatcher. So if the dispatcher goes first, a pipeline that ends afterwards has workers to wake, and nobody who could do that.

<!-- cpp-top: Task<Result<int>> twice(int n); -->
```cpp
Dispatcher threads(2);                                       // 1: goes last
auto numbers = PipelineBuilder<int>{}.add<int>(twice).build(); // 2: goes first, and its workers can still end
if (!numbers.start(threads)) return;
```

**Since 4.3.0 the other order does no harm either.** Before, it was a use of freed memory. Now:

| What was still there when the dispatcher went | What happens |
| :-- | :-- |
| Pipelines, graphs, actions, accumulating subscribers of a `MessageBus` | The dispatcher stops them first, as their own `stop()` would. Their workers end, and what they hold is freed. Items that had not been begun are lost. |
| Coroutines of yours that wait for a channel, an answer, shared memory, a socket, a timer | They do not go on any more. Whoever wakes or closes what they wait for does no harm. Their memory stays until the program ends, as nobody knows whether what they refer to still exists. |
| A `Task` that you have kept yourself after `start()` or `resume()`, and that waits for any of these | It does not go on any more. It may be destroyed then, and what it holds is freed. In 4.3.0 that was still a use of freed memory in most cases. |
| Inboxes, doors, links, servers, connections, pools, viewers | They can be used and destroyed. `tell()`, `close()` and `stop()` do no harm, and nobody answers. |

While there are such coroutines, the dispatcher leaves its reactors in memory, closed.

It is a safety net and not a way to end: what was on its way is lost. So keep to the order above, and `drain()` first. And it is for reactors of a `Dispatcher` or an `App`: one that you have made yourself, with `make_reactor()`, has to outlive everything that waits on it.

Nor does it help if another thread still uses the dispatcher, or something on it, **while** it is being destroyed. End those threads first.

## To end well

```mermaid
%% title: From the outside to the inside
sequenceDiagram
  participant M as main()
  participant A as App
  participant P as Pipeline
  participant D as Dispatcher
  M->>A: stop()
  A-->>M: listen() returns: the last responses are out
  M->>P: drain()
  P-->>M: everything received is through
  M->>D: drain()
  D-->>M: run() returns: no coroutine is left
  Note over M: now everything is destroyed, in any order
```

<!-- cpp-top: Task<Result<int>> store(int n); -->
```cpp
int main() {
  Dispatcher threads(2);
  auto orders = PipelineBuilder<int>{}.add<int>(store).build();
  if (!orders.start(threads)) return 1;

  App app;
  app.post("/orders", [&orders](const Request &, Response &res) {
    res.status(orders.try_push(1) ? 202 : 503);               // full: say so at once
  });

  std::thread working([&] { threads.run(); });
  const auto served = app.listen(8080);                       // until SIGTERM, and the last responses are out

  threads.spawn(orders.drain());                              // takes nothing new, finishes what is there
  const size_t left = threads.drain(std::chrono::seconds(5)); // waits for both, then stops the threads
  working.join();
  return served && left == 0 ? 0 : 1;
}
```

`Dispatcher::drain()` returns how many coroutines had not ended in that time. If that is not 0, something waits that nobody has told to end: an inbox, a door or a link without `close()`, a channel without `close()`, a loop that does not look at its `stop_token`.

| To end it | call | `Dispatcher::drain()` waits until |
| :-- | :-- | :-- |
| `App` | `stop()` | it has no threads of the dispatcher: `listen()` returns |
| Pipeline, graph, action | `drain()`, or `stop()` to throw away what is left | the workers have ended |
| `Inbox`, `Jobs` | `close()` | `serve()` and `run()` have returned |
| `Door`, `Link` | `close()` | `serve()` and `run()` have returned |
| Channels, also in shared memory | `close()` | all who wait have gone on |
| `SHMServer`, `Acceptor`, `WsServer` | `stop()` | their loops have returned |
| A loop of yours | `request_stop()` of its `std::stop_source` | it has looked at the token |

## Who owns what

| | Owned by | May it go before the others? |
| :-- | :-- | :-- |
| What a stage needs, its function included | the stage and its workers together | yes: the last one frees it |
| Items in a channel | the channel, then whoever received them | yes |
| `Blob` | all copies of it, in all processes | yes, also before its `BlobPool` |
| `Address` of a module | itself: it does not keep the module | yes, and if the module goes first the answer is `not_connected` |
| `MessageBus::Subscription` | you: the subscription ends with it | yes, in any order |
| A connection out of a pool | you: it goes back when it is destroyed | yes, also after its pool |
| `Task` | whoever has it: with it goes the coroutine, also in the middle of a wait | on the thread of its reactor |
| A coroutine after `spawn()` or `detach()` | itself, until it has ended | |

## What the library cannot know

### References that you give

What is given by reference is not copied and not kept alive. It has to stay for as long as the last column says.

| | What | Until |
| :-- | :-- | :-- |
| `Inbox::serve(handler)` | the handler | `serve()` has returned |
| `App` | what handlers and middlewares capture by reference, also `compress(encoder)`, `bearer_auth(verifier)`, loggers, tracers, and for video `panel` and `live` | the `App` is gone: a handler that was still waiting may end together with it |
| `DynamicRouter::add_route()`, sources and sinks for a `MessageBus` | channels, the bus | the router or the pipeline is gone |
| `Panel::add()`, `ControlSet::add()` | the controls, the variable | they are removed, or the panel is gone |
| `Span`, `ActiveSpan` | the tracer | the span has ended |
| `AsyncLogger`, `TraceLogger` | the file, the sink | the logger is gone |
| `SignalWatch::run()` | the watch | `run()` has returned |

Most of them come as arguments of a constructor. Then they have to exist before, and the order is right by itself. Look twice at what is given **later**, with `start()`, `add()`, `use()`, `set_...()`: nothing forces the right order there. If you can, give a `shared_ptr`: `bearer_auth()` and `Panel::add()` take one, and a handler can capture one.

### Coroutines

A coroutine copies its parameters into its frame, but a reference stays a reference, and **the captures of a lambda belong to the lambda**, not to the coroutine.

<!-- cpp-top: struct Shop { int orders = 0; }; -->
```cpp
void begin(Dispatcher &threads, std::shared_ptr<Shop> shop) {
  // Wrong: the lambda is gone at the end of this line, and its captures with it.
  //   threads.spawn([shop]() -> Task<void> { co_await sleep(10); ++shop->orders; }());

  // Right: what the coroutine needs is a parameter.
  threads.spawn([](std::shared_ptr<Shop> s) -> Task<void> {
    co_await sleep(10);
    ++s->orders;
  }(shop));
}
```

It is the same with `this`: a member function that is a coroutine refers to the object. Let the object live until the coroutine has ended, or give the coroutine a `shared_ptr` of it. Handlers and stages are different: `App` and the pipelines keep the function object itself, so there captures are right.

### Views

They cost nothing because they own nothing. None of them may be kept longer than this:

| | Until |
| :-- | :-- |
| `Request::body()`, `header()`, `param()`, `attribute()` | the handler has returned, or its coroutine has ended |
| `BufferView`, `IOSlice`, `scattered_span` | the buffer is gone or changes |
| What `recv()` of an `SHMBus` subscription points to | the next `recv()` |
| A message of an `SHMReceiver` | it is destroyed; it may not outlive its channel, and senders wait for it |
| `Blob::bytes()` | the last copy of the blob is gone |
| Text and bytes in a row or a `db::Value` | the row, or what the value was made from |

To keep more, copy it, or keep the owner: a `Blob` instead of its `bytes()`.

## Members of a class

The same rule holds for members: they are destroyed from the bottom to the top.

<!-- cpp-top: Task<Result<int>> twice(int n); -->
```cpp
class Service {
public:
  Service() : numbers_(PipelineBuilder<int>{}.add<int>(twice).build()) {}
  bool start() { return numbers_.start(threads_).has_value(); }

private:
  Dispatcher threads_{2};           // first: destroyed last
  StaticPipeline<int, int> numbers_;
  std::jthread thread_{[this] { threads_.run(); }}; // last: ends before the others are destroyed ...

public:
  ~Service() { threads_.stop(); }   // ... and this lets it end
};
```

Without the line in the destructor `thread_` would wait for ever for `run()`.

## To find mistakes

Run your tests with AddressSanitizer: `-fsanitize=address`. It names the line that uses something, the line that has destroyed it, and the line that has made it. On Linux it also reports what is never freed; `Dispatcher::drain()` tells how many coroutines that are.

The library itself is tested with everything in the wrong order, in the middle of its work: [`lifecycle_test.cpp`](https://github.com/qbuem/qbuem-stack/blob/main/tests/whole/lifecycle_test.cpp) and [`lifecycle_features_test.cpp`](https://github.com/qbuem/qbuem-stack/blob/main/tests/whole/lifecycle_features_test.cpp).
