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

| | Senders : receivers | |
| :-- | :-- | :-- |
| `AsyncChannel<T>` | any : any | the usual one |
| `SpscChannel<T>` | 1 : 1 | less work per item |
| `PriorityChannel<T>` | any : any | three levels |
| `ArenaChannel<T>` | within one thread | no atomics |
| `SpscQueue<T>` | 1 : 1 | for threads that never sleep: only `try_…` |
| `shm::SHMChannel<T>` | between processes | [chapter 6](06-net-io-shm.md#shared-memory) |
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

Types are checked by the compiler. A step may take more parameters: `std::stop_token`, or an `ActionEnv`
with the context of the item, the number of the worker and the `ServiceRegistry`:

```cpp
Task<Result<Order>> traced(Order o, ActionEnv env) {
  if (const RequestId *id = env.ctx.get_ptr<RequestId>()) std::cout << id->value << '\n';
  co_return o;
}
```

How to divide the steps, by what counts for you (one item, four steps that do almost nothing):

| | One item | Many, each |
| :-- | --: | --: |
| one stage, `chain(a, b, c, d)` | 0.08 µs | 35 ns |
| four stages, one thread | 0.17 µs | 100 ns |
| four stages, four threads that poll (`set_busy_poll()`) | 0.6 µs | 80 to 110 ns |
| four stages, four threads that sleep | 40 µs | 150 ns |

So more stages are for steps that take long or wait, and more threads for steps that take longer than a microsecond.

`DynamicPipeline<T>` has steps from `T` to `T` that can be added, replaced (`hot_swap()`), switched off and
removed while it runs. It is slower: use it if you need that.

## Branches and joins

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

To make one item again of what several branches have made of it, there is `Gather` in `pipeline/join.hpp`:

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

A stage that has nothing to pass on returns `no_result()`. The item ends there, in any kind of pipeline, and `on_error` does
not hear of it. So a filter is `if (!interesting(x)) return no_result();`.

`MessageBus` distributes by topic, `DynamicRouter` by conditions or in turn. After `Subscription::cancel()`, called in the
thread of the subscriber, its handler is not called again.

The dispatcher has to outlive pipelines and graphs that run on it: declare it before them.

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

`WindowedAction` groups items by key and time (tumbling, sliding, session). It goes by the time in the items, if they have
an `EventTime`; one that comes after its window was given out opens it again, which gives a second result. `BatchAction` gives a
function several items at once, for bulk inserts. `DebounceAction` and `ThrottleAction` limit how often something happens.

All of them have `time` in their configuration. Put a `ManualClock` there in a test, and an hour passes when you call `advance(1h)`.

## Signals with rates of their own

`pipeline/signals.hpp` is for values that carry the time at which they were measured, `Timed<T>`.

**What belongs to the same moment.** A camera gives 30 pictures per second and the speed comes 100 times. For each picture you want
the speed at that time, not the latest one:

<!-- cpp-top: struct Picture {}; void use(const Picture &, double, double); -->
```cpp
Task<void> together(Stream<Timed<Picture>> pictures, Stream<Timed<double>> speed, Stream<Timed<double>> distance) {
  auto moments = stream_align({.pick = Pick::Between, .most_apart = 20ms, .most_wait = 100ms},
                              std::move(pictures), std::move(speed), std::move(distance));
  while (auto m = co_await moments.next()) {
    if (!m->is_complete()) continue; // nothing within 20 ms from one of them
    use(m->lead, m->other<0>()->value, m->other<1>()->value);
  }
}
```

| `pick` | gives |
| :-- | :-- |
| `Pick::Nearest` | the value closest in time |
| `Pick::Before` | the last one that was known then: for switches and modes |
| `Pick::Between` | a value computed from the one before and the one after; types of your own need `interpolate(a, b, part)` |

A picture waits until the other signals have got as far as that, so it is given when the next value of the slowest one has come. If
one falls silent it is not waited for longer than `most_wait`. Set `out_of_order` if the values of *one* signal may overtake each other,
for instance over UDP. `Align` is the same without streams, for a stage with one worker.

**What has fallen silent.** `SignalWatch` tells once when a signal is lost and once when it is back:

<!-- cpp-top: void tell(std::size_t signal, bool lost); -->
```cpp
Task<void> watch_them(Dispatcher &threads, std::stop_token stop) {
  static SignalWatch watch({20ms, 200ms}, [](const SignalWatch::Change &c) { // how long each may be silent
    tell(c.signal, c.lost);
  });
  threads.spawn(watch.run(stop)); // sleeps until a limit may be over
  watch.seen(0);                  // for each value, from any thread
  co_return;
}
```

**The same once more.** Record what comes in with a `FileSink`, and give it to the same pipeline later, at the pace at which it came,
faster, or without waiting:

<!-- cpp-top: Result<Timed<double>> judge(Timed<double> v); -->
```cpp
auto again(std::string file) {
  return PipelineBuilder<Timed<double>>{}
      .with_source(Replay(FileSource<Timed<double>>(file), [](const Timed<double> &v) { return v.at; }, {.speed = 10}))
      .add<Timed<double>>(judge)
      .build();
}
```

`Align` never looks at a clock, and `SignalWatch` does not if you call `look()` with the time of the values instead of `run()`. So
the same values in the same order lead to the same decisions, to the last digit:
[`record_replay`](https://github.com/qbuem/qbuem-stack/blob/main/examples/05-pipeline/record_replay/record_replay_example.cpp) shows that.
Record the values of all signals in one file, because their order among each other counts.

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
