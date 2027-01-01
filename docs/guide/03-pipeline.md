<!-- cpp-all:
struct Raw { std::string text; };
struct Order { int id = 0; int qty = 0; int priority = 0; std::string shop; };
struct Receipt { int id = 0; };
inline Task<Result<Order>> parse_order(Raw r) { co_return Order{.shop = r.text}; }
inline Task<Result<Order>> check_order(Order o) { co_return o; }
inline Task<Result<Receipt>> store_order(Order o) { co_return Receipt{o.id}; }
inline Task<Result<Order>> reserve(Order o) { co_return o; }
inline Task<void> release(Order) { co_return; }
inline Task<Result<int>> charge(int n) { co_return n; }
-->
# Pipelines

Work that passes through several steps, each with its own workers. Channels between them have a fixed
size: if a step is slow, those before it wait instead of filling the memory.

**Use one** when steps have different speeds, or some of them wait (database, network) and others compute.
**Do not** when a function that calls three others would do. Every channel between two threads costs
something: about 10 to 60 ns per item with many of them on the way, and a wake-up of another thread, that
is microseconds, if it sleeps.

## Which one?

```mermaid
%% title: The way to the right kind
flowchart TD
  q1{Steps known when you compile?} -->|yes| q2{Branches or joins?}
  q1 -->|"no, they change while it runs"| dyn[DynamicPipeline]
  q2 -->|no| q3{Does a step wait or take long?}
  q2 -->|yes| graph[PipelineGraph]
  q3 -->|no| chain["chain() in one stage"]
  q3 -->|yes| stat[StaticPipeline]
```

| | Types | Shape | Change while it runs | One item through four plain steps |
| :-- | :-- | :-- | :-- | --: |
| `chain()` in one stage | each step its own | a row | no | 0.08 µs |
| `StaticPipeline` | each step its own | a row | no | 0.17 µs |
| `PipelineGraph` | one for all | any without a circle | no | |
| `DynamicPipeline` | one for all | a row | add, remove, replace, switch off | 0.58 µs |

Measured on Linux in a virtual machine on an M1 Pro, all in one thread: see [Performance](../performance.md).

## Channels

```cpp
Task<void> producer(AsyncChannel<int> &numbers) {
  for (int i = 0; i < 1000; ++i) co_await numbers.send(i); // waits while it is full
  numbers.close();
}

Task<void> consumer(AsyncChannel<int> &numbers) {
  while (auto n = co_await numbers.recv()) std::cout << *n << '\n'; // until closed and empty
}
```

A channel has two ends and a fixed number of places between them. That is what keeps a fast sender from filling the memory:

```mermaid
%% title: Back-pressure: the sender sleeps while the channel is full
sequenceDiagram
  participant S as Sender
  participant C as Channel with 2 places
  participant R as Receiver
  S->>C: send(1)
  S->>C: send(2)
  S->>C: send(3): full, the coroutine sleeps
  R->>C: recv()
  C-->>R: 1
  C-->>S: there is room: goes on
```

| | Senders : receivers | |
| :-- | :-- | :-- |
| `AsyncChannel<T>` | any : any | the usual one |
| `SpscChannel<T>` | 1 : 1 | less work per item |
| `PriorityChannel<T>` | any : any | three levels |
| `ArenaChannel<T>` | within one thread | no atomics |
| `SpscQueue<T>` | 1 : 1 | for threads that never sleep: only `try_…` |
| `shm::SHMChannel<T>` | between processes | [Shared memory](11-shared-memory.md) |
| `shm::SHMPublisher<T>` | 1 : all, between processes | the same chapter |
| `shm::SHMSender`, `SHMReceiver` | 1 : 1, between processes | messages of any length |

`try_send()` and `try_recv()` never wait and can be called from any thread. `send_batch()` and `try_recv_batch()` of a
`std::span` cost little more than a single value.

## Steps in a row

A step is a function from `In` to `Out`, `Result<Out>` or, if it has to wait for something, `Task<Result<Out>>`. An
error ends the way of this item, not the pipeline. Take a plain function where nothing is awaited: no memory is
allocated for it. Steps that only compute are fastest in one stage, `.add<Out>(chain(parse, check, price))`.

```cpp
Task<void> run(Dispatcher &threads) {
  auto shop = PipelineBuilder<Raw>{}
                  .add<Order>(parse_order)
                  .add<Order>(check_order)
                  .add<Receipt>(store_order, {.min_workers = 4})
                  .build();
  shop.start(threads);
  co_await shop.push(Raw{"..."});
  co_await shop.drain(); // no more input; returns when all of it is through
}
```

```mermaid
%% title: The pipeline above. Each stage has workers of its own and a channel before it
flowchart LR
  push([push]) --> c1[(channel)]
  c1 --> p[parse_order]
  p --> c2[(channel)]
  c2 --> k[check_order]
  k --> c3[(channel)]
  c3 --> s[store_order<br/>4 workers]
  s --> o([output])
```

The results of the last stage are in `output()`. Somebody has to take them out, or the pipeline comes to a halt when that is full.
Mostly it is easier to give the pipeline a [beginning and an end](#beginning-and-end) of its own.

Types are checked by the compiler. A step may take more parameters: `std::stop_token`, or an `ActionEnv`
with the context of the item, the number of the worker and the `ServiceRegistry`:

```cpp
Task<Result<Order>> traced(Order o, ActionEnv env) {
  if (const RequestId *id = env.ctx.get_ptr<RequestId>()) std::cout << id->value << '\n';
  co_return o;
}
```

### What a stage is

```mermaid
%% title: The classes behind a pipeline. An Action can also be used alone
classDiagram
  class StaticPipeline {
    push(), try_push()
    start(), drain(), stop()
    output()
  }
  class Action {
    function In to Out
    scale_to(n)
  }
  class ActionConfig {
    min_workers, max_workers
    channel_cap, auto_scale
    on_error, observer, slo
  }
  class AsyncChannel {
    send(), recv()
    close()
  }
  class ContextualItem {
    value
    ctx: trace, request, time
  }
  class ActionEnv {
    ctx, stop, worker_idx
    registry
  }
  StaticPipeline *-- Action : stages
  Action *-- ActionConfig
  Action --> AsyncChannel : takes from
  AsyncChannel o-- ContextualItem
  Action --> ActionEnv : gives to the function
```

Each worker is a coroutine with a simple loop:

```mermaid
%% title: The loop of a worker
flowchart LR
  r[recv] --> f[your function]
  f -->|a value| s[send to the next]
  f -->|an error| e[on_error]
  f -->|no_result| r
  s --> r
  e --> r
```

- `min_workers` is how many of them there are. They are spread over the threads of the dispatcher, so your function is called by several at the same time if there is more than one. With `auto_scale` there
  are more, up to `max_workers`, while the channel is more than half full.
- `keep_order` gives the results in the order of the items although there are several workers: [Several CPUs](23-several-cpus.md#a-stage-with-several-workers).
- `channel_cap` is the size of the channel *before* the stage. When it is full, the stage before waits: [Back-pressure](14-concepts.md#channels-and-back-pressure).
- `on_error` gets the error and the context of an item whose function has failed. Without it the item is gone silently. An exception counts as an error.
- The context goes along with each item through all stages: the trace, the number of the request, the time of the event.

**At the end** each stage waits for the one before: `drain()` closes the first channel; its workers finish what is in it, and then close the next one.

```mermaid
%% title: drain(): the end goes through the pipeline like an item
sequenceDiagram
  participant C as Caller
  participant A as Stage 1
  participant B as Stage 2
  C->>A: drain(): close the channel
  A->>A: finish what is there
  A->>B: last item
  A->>B: close the channel
  B->>B: finish what is there
  B-->>C: all is through
```

How to divide the steps, by what counts for you (one item, four steps that do almost nothing):

| | One item | Many, each |
| :-- | --: | --: |
| one stage, `chain(a, b, c, d)` | 0.08 µs | 35 ns |
| four stages, one thread | 0.17 µs | 100 ns |
| four stages, four threads that poll (`set_busy_poll()`) | 0.6 µs | 80 to 110 ns |
| four stages, four threads that sleep | 40 µs | 150 ns |

So more stages are for steps that take long or wait, and more threads for steps that take longer than a microsecond.

### Beginning and end

A source is a class with `init()` and `next()`, a sink one with `init()` and `sink()`. Then nobody has to push, and nobody has to take the results out:

```cpp
struct Count {
  int to;
  int n = 0;
  Result<void> init() { return {}; }           // an error here is the error of start()
  Step<std::optional<int>> next() {            // or a Task, to wait for something
    if (n == to) return std::optional<int>{};  // nothing: the end
    return std::optional<int>{++n};
  }
};
struct Add {
  std::atomic<int> &sum;
  Result<void> init() { return {}; }
  Step<Result<void>> sink(const int &v) {
    sum += v;
    return Result<void>{};
  }
};

auto doubled(std::atomic<int> &sum) {
  return PipelineBuilder<int>{}.with_source(Count{100}).add<int>([](int n) { return n * 2; }).with_sink(Add{sum}).build();
}
```

There are sources and sinks for [shared memory](11-shared-memory.md#in-a-pipeline), files (`FileSource`, `FileSink`), topics (`MessageBusSource`) and cameras.

`drain()` closes the first input and waits until everything is through. `stop()` throws away what has not been begun.

`stop()` does not wait: a worker that is in the middle of an item, or waits for something there, ends after that. So if the threads end as well, end them
with `dispatcher.drain()`, which waits for the workers. After `dispatcher.stop()` alone, those that still wait are never resumed, and what they hold is not
destroyed.

```mermaid
%% title: The life of a pipeline
stateDiagram-v2
  direction LR
  [*] --> Built: build()
  Built --> Running: start(threads)
  Running --> Draining: drain()
  Draining --> Ended: all is through
  Running --> Ended: stop()
  Ended --> [*]
```

### Steps that change while it runs

`DynamicPipeline<T>` has steps from `T` to `T` that can be added, replaced, switched off and removed while it runs. It is slower:
use it if you need that.

```cpp
Task<void> changing(Dispatcher &threads) {
  DynamicPipeline<Order> p;
  p.add_stage("check", check_order);
  p.add_stage("reserve", reserve, 2); // two workers
  p.start(threads);
  co_await p.push(Order{.id = 1});
  p.hot_swap("reserve", check_order); // for all items from now on
  p.set_enabled("check", false);      // items pass by it
  p.remove_stage("check");            // finishes what it has received
  co_await p.drain();
}
```

No item is lost when the steps change. Newer items may overtake those that a removed step still has.

## Branches and joins

```mermaid
%% title: The graph below: a condition for each way
flowchart LR
  push([push]) --> check[check]
  check -->|"qty > 1000"| large[large<br/>4 workers]
  check -->|"qty <= 1000"| small[small]
  large --> o([output])
  small --> o
```

```cpp
Task<void> branches(Dispatcher &threads) {
  PipelineGraph<Order> g;
  g.node("check", check_order).node("small", check_order).node("large", check_order, 4)
      .edge_if("check", "large", [](const Order &o) { return o.qty > 1000; })
      .edge_if("check", "small", [](const Order &o) { return o.qty <= 1000; })
      .source("check").sink("small").sink("large");
  if (!g.start(threads)) co_return; // a cycle, or a name that does not exist
  co_await g.push(Order{.id = 1, .qty = 5000});
}
```

An item goes along **every** edge whose condition is true. Without conditions each branch gets a copy, which is how one result
is given to several. A node that nobody has a condition for drops nothing: an item that fits no edge ends there. `to_mermaid()` and
`to_dot()` give a picture of your own graph.

To make one item again of what several branches have made of it, there is `Gather` in `pipeline/join.hpp`:

```mermaid
%% title: Fan out and gather: both branches get each item, and Gather waits for both parts
flowchart LR
  split[split] -->|copy| a[a<br/>4 workers]
  split -->|copy| b[b]
  a -->|part| g[gather<br/>1 worker]
  b -->|part| g
  g -->|one item| o([output])
```

```cpp
Task<void> together(Dispatcher &threads) {
  auto gather = make_gather<Order>(2, [](const Order &o) { return o.id; },           // what belongs together
                                   [](Order &all, const Order &part) { all.qty += part.qty; });
  PipelineGraph<Order> g;
  g.node("split", check_order).node("a", check_order, 4).node("b", check_order).node("gather", std::ref(gather))
      .edge("split", "a").edge("split", "b").edge("a", "gather").edge("b", "gather")
      .source("split").sink("gather");
  if (!g.start(threads)) co_return;
  co_await g.push(Order{.id = 1, .qty = 5});
  co_await g.drain();
}
```

The branches may be out of order. If a part never comes, the item is given up when `most_open` younger ones wait. If something fast
must not wait for something slow at all, such as pictures for a neural network, use `Beside`: the slow function works on the newest
item, and the pipeline goes on with its latest result.

```mermaid
%% title: Beside: pictures do not wait for the slow function, and each gets the latest answer
sequenceDiagram
  participant P as Pipeline
  participant B as Beside
  participant N as Slow function
  P->>B: picture 1
  B->>N: picture 1
  B-->>P: no answer yet
  P->>B: picture 2
  B-->>P: no answer yet, 2 is skipped
  N-->>B: answer to 1
  P->>B: picture 3
  B->>N: picture 3
  B-->>P: answer to 1
```

A stage that has nothing to pass on returns `no_result()`. The item ends there, in any kind of pipeline, and `on_error` does
not hear of it. So a filter is `if (!interesting(x)) return no_result();`.

`MessageBus` distributes by topic, `DynamicRouter` by conditions or in turn. After `Subscription::cancel()`, called in the
thread of the subscriber, its handler is not called again.

Declare the dispatcher before the pipelines and graphs that run on it, so that it outlives them. If it goes first it stops them, and what they had not begun is
lost: see [Who lives how long](25-lifetimes.md).

## When something fails

```cpp
Task<void> careful(Dispatcher &threads) {
  auto lost = std::make_shared<DeadLetterQueue<int>>();
  auto again = make_retry_action<int, int>(charge, {.max_attempts = 5, .strategy = BackoffStrategy::Jitter});
  auto p = PipelineBuilder<int>{}.add<int>(DlqAction<int, int>(again, lost, 1)).build();
  p.start(threads);
  co_await p.push(100);
}
```

| | Does | Does not |
| :-- | :-- | :-- |
| `RetryAction` | tries again, after longer and longer waits | know whether the first try had an effect: the step must bear being done twice |
| `CircuitBreaker` | stops calling what keeps failing, tries one call after a while | |
| `DeadLetterQueue` | keeps items that failed, up to a limit | survive the end of the program |
| `SagaOrchestrator` | undoes the finished steps in reverse order if a later one fails | survive the end of the program: for money, write down the steps in a database |
| `IdempotencyFilter` | lets each key through once | work across processes with the in-memory store |

**The circuit breaker** has three states. While it is open nobody asks the service that is down, and callers get their error at once
instead of after a timeout:

```mermaid
%% title: CircuitBreaker, with the settings that decide
stateDiagram-v2
  [*] --> Closed
  Closed --> Open: failure_threshold in a row
  Open --> HalfOpen: timeout is over
  HalfOpen --> Closed: success_threshold have worked
  HalfOpen --> Open: one has failed
```

**A saga** goes back the way it has come if a step fails:

```mermaid
%% title: SagaOrchestrator: the third step fails
sequenceDiagram
  participant C as Caller
  participant S as Saga
  participant A as reserve
  participant B as charge
  participant D as ship
  C->>S: run(order)
  S->>A: execute
  S->>B: execute
  S->>D: execute
  D-->>S: error
  S->>B: compensate
  S->>A: compensate
  S-->>C: the error of ship
```

```cpp
Task<Result<Order>> buy(Order o) {
  SagaOrchestrator<Order> saga;
  saga.add_step(SagaStep<Order, Order>{.name = "reserve", .execute = reserve, .compensate = release});
  saga.add_step(SagaStep<Order, Order>{.name = "check", .execute = check_order, .compensate = {}});
  co_return co_await saga.run(o, Context{});
}
```

`compensate` gets what the step had got. If undoing needs what the step has made, such as the number of a booking, set
`.undo` instead: it gets the result of the step.

## Time

```mermaid
%% title: The three kinds of windows
flowchart TD
  q{What shall belong together?} -->|"each hour for itself"| t[TumblingWindow]
  q -->|"the last hour, every 5 minutes"| s[SlidingWindow]
  q -->|"until nothing comes for a while"| e[SessionWindow]
```

`WindowedAction` groups items by key and time (tumbling, sliding, session). It goes by the time in the items, if they have
an `EventTime`; one that comes after its window was given out opens it again, which gives a second result. `BatchAction` gives a
function several items at once, for bulk inserts. `DebounceAction` and `ThrottleAction` limit how often something happens.

All of them have `time` in their configuration. Put a `ManualClock` there in a test, and an hour passes when you call `advance(1h)`.

## Signals with rates of their own

Values that were measured at the same moment, signals that have fallen silent, and recordings that are played once more have
[a chapter of their own](12-signals.md).

## After a restart

`CheckpointedPipeline` counts what it has accepted and saves the number now and then. With `FileCheckpointStore` it is still there after a
crash of the program or of the machine:

```cpp
Task<void> go_on(Dispatcher &threads) {
  CheckpointedPipeline<int> numbers("numbers", std::make_shared<FileCheckpointStore>("/var/lib/station"));
  numbers.pipeline().add_stage("charge", charge);
  numbers.enable_checkpoint(5s, 10'000); // whichever comes first
  (void)co_await numbers.resume_from_checkpoint(); // fails if there is none yet
  numbers.pipeline().start(threads);
  for (uint64_t i = numbers.items_processed(); i < 1'000'000; ++i) (void)co_await numbers.push_counted(static_cast<int>(i));
}
```

`push_counted()` waits for the disk when a checkpoint is due: about 10 ms on our Mac, 0.2 ms with `FileCheckpointStore(directory, false)`, which
survives a crash of the program only. What was accepted and not finished is not repeated; drain the pipeline first if that
matters.

## Look inside

`ActionMetrics` counts items and errors and has a histogram of the times; `BackpressureMonitor` shows how
full the channels are; `HealthRegistry` in `pipeline/health.hpp` gives all of it as JSON. For traces see
[chapter 8](08-db-tracing-config.md#tracing).

Examples: [`05-pipeline`](https://github.com/qbuem/qbuem-stack/tree/main/examples/05-pipeline),
[`07-resilience`](https://github.com/qbuem/qbuem-stack/tree/main/examples/07-resilience).
