<!-- cpp-all:
struct Order { std::array<char, 24> item; int32_t quantity; };
struct Receipt { uint64_t number; int64_t cents; int64_t micros; int32_t core; };
struct News { uint64_t orders; int64_t cents; int32_t core; };
#define Reply OrderReply
struct Reply { std::shared_ptr<AsyncChannel<Result<Receipt>>> to; explicit Reply(std::shared_ptr<AsyncChannel<Result<Receipt>>> t) : to(std::move(t)) {} ~Reply() { to->close(); } };
struct Job { Order order{}; Receipt receipt{}; std::shared_ptr<Reply> reply; };
inline Result<Job> check(Job j) { return j; }
inline Job price(Job j) { return j; }
inline Task<Result<Job>> store(Job j) { co_return j; }
inline std::string to_text(const Receipt &) { return ""; }
inline std::string to_text(const News &) { return ""; }
inline Result<Order> order_from(std::string_view) { return Order{}; }
inline int status_of(std::error_code) { return 503; }
inline Task<Result<Receipt>> ask_core(Order) { co_return Receipt{}; }
struct Deliver { shm::SHMPublisher<News> &news; Result<void> init() { return {}; } Step<Result<void>> sink(const Job &) { return Result<void>{}; } };
-->
# From the web to the core

The parts of this library are made to work together. This chapter follows one order: from a browser through the router and shared memory into a
pipeline of another process, and back. All of it is one program that you can start,
[`order_service`](../../examples/11-advanced-apps/order_service/order_service_example.cpp), and CI does so with every change.

```sh
cmake -B build && cmake --build build --target order_service_example
build/examples/order_service_example &
curl -d '{"item":"tea","quantity":3}' http://localhost:8080/orders
curl -N http://localhost:8080/live
```

## Why two processes

The web process talks to strangers, and the core has the data. Apart from each other

- a crash of one does not end the other,
- the core can be exchanged while browsers stay connected,
- the core gets its CPUs for itself.

It costs a way through shared memory. If you need none of this, let the handler push into the pipeline directly: all else in this chapter stays the same.

```mermaid
%% title: An order goes to the core, and its receipt comes back the same way
flowchart LR
  br([Browser]) <-->|POST /orders| rt
  subgraph web [Web process]
    rt[Router,<br/>handler] <--> cl[SHMClient]
  end
  cl <-->|shared memory| se
  subgraph core [Core]
    se[SHMServer] <--> pi[StaticPipeline]
  end
```

```mermaid
%% title: After each order the core publishes the new sum. All who watch read the same ring
flowchart LR
  subgraph core [Core]
    pi[StaticPipeline] --> pu[SHMPublisher]
  end
  pu --> news[(ring in<br/>shared memory)]
  news --> su
  subgraph web [Web process]
    su[SHMSubscriber] --> ss[SseStream]
  end
  ss -->|GET /live| br([Browsers])
```

| Part | Its task here | Chapter |
| :-- | :-- | :-- |
| `Reactor` | one for each thread; waits for sockets, timers and shared memory at once | [Tasks and threads](02-core-and-async.md#threads) |
| `App`, `Router` | finds the handler for method and path | [HTTP](04-http-and-server.md#routes) |
| middleware | a number for each request, before any handler | [HTTP](04-http-and-server.md#middlewares) |
| `SHMClient`, `SHMServer` | question and answer between the processes | [Shared memory](11-shared-memory.md#question-and-answer) |
| `StaticPipeline` | check, price, store, with a number of workers for each | [Pipelines](03-pipeline.md#steps-in-a-row) |
| `SHMPublisher`, `SHMSubscriber` | live numbers for everybody who watches | [Shared memory](11-shared-memory.md#one-tells-all) |
| `SseStream` | takes them to browsers | [HTTP](04-http-and-server.md#websocket) |

## One order, step by step

```mermaid
%% title: POST /orders. Wherever somebody waits, only a coroutine sleeps, and its thread serves others
sequenceDiagram
  participant B as Browser
  participant R as Reactor,<br/>web
  participant H as Router,<br/>handler
  participant M as Shared<br/>memory
  participant S as SHMServer
  participant P as Pipeline
  B->>R: POST /orders
  R->>H: readable: parse, route
  H->>M: client->call(order)
  Note over R: serves other connections
  M->>S: wakes the core
  S->>P: push(job)
  P->>P: check, price, store
  P-->>S: receipt
  S-->>M: answer
  M-->>H: the handler goes on
  H-->>B: 201 and JSON
```

### 1. What both sides know

Messages in shared memory are plain bytes: numbers and arrays, no pointers and no `std::string`. The compiler refuses anything else.

<!-- cpp: skip, the same as above -->
```cpp
struct Order {
  std::array<char, 24> item;
  int32_t quantity;
};
struct Receipt {
  uint64_t number;
  int64_t cents;
  int64_t micros;
  int32_t core; // process number
};
```

### 2. The route

The router compares paths once, when a request comes; a hundred routes make no difference that you would notice. The handler waits
with `co_await`, so a thread can have thousands of orders on their way.

<!-- cpp: App app; -->
```cpp
app.use(middleware::request_id());

app.post("/orders", [](const Request &req, Response &res) -> Task<void> {
  const auto order = order_from(req.body()); // JSON, with a library of your choice
  if (!order) {
    res.status(400);
    co_return;
  }
  const auto receipt = co_await with_timeout(ask_core(*order), 3s);
  if (!receipt) {
    res.status(status_of(receipt.error())).body(receipt.error().message());
    co_return;
  }
  res.status(201).header("Content-Type", "application/json").body(to_text(*receipt));
});
```

What needs no other process is answered at once, by a plain function:

<!-- cpp: App app; -->
```cpp
app.get("/price/:item", [](const Request &req, Response &res) {
  if (req.param("item") == "tea") res.body("4.50");
  else res.status(404).body("no such item");
});
```

### 3. To the other process

An `SHMClient` belongs to one thread, like all that a reactor waits for. So each thread of the `App` opens its own:

```cpp
Task<Result<Receipt>> ask(Order order) {
  thread_local shm::SHMClient::Ptr client;
  if (!client) {
    auto c = shm::SHMClient::open("orders.call");
    if (!c) co_return unexpected(c.error()); // no core yet
    client = std::move(*c);
  }
  co_return co_await client->call<Receipt>(order);
}
```

### 4. Into the pipeline and out again

A pipeline has a beginning and an end, but no way back. So the order brings along where its answer goes: a channel for one value. Each call is a coroutine that
sleeps at this channel.

```mermaid
%% title: The core. Each order carries the channel for its answer
flowchart LR
  call([call]) -->|push| c1[(channel)]
  c1 --> s1[check, price<br/>one stage]
  s1 --> c2[(channel)]
  c2 --> s2[store<br/>16 workers]
  s2 --> d[Deliver]
  d -.->|receipt| call
  d --> n([publish])
```

```cpp
auto make_orders(shm::SHMPublisher<News> &news) {
  return PipelineBuilder<Job>{}
      .add<Job>(chain(check, price))        // only compute: one stage, no channel in between
      .add<Job>(store, {.min_workers = 16}) // waits for the disk: 16 at the same time
      .with_sink(Deliver{news})             // gives the answer, and tells those who watch
      .build();
}

template <typename Pipeline>
Task<void> serve(shm::SHMServer &calls, Pipeline &orders) {
  co_await calls.serve<Order>([&orders](const Order &order) -> Task<Result<Receipt>> {
    auto answer = std::make_shared<AsyncChannel<Result<Receipt>>>(1);
    Job job{.order = order, .reply = std::make_shared<Reply>(answer)};
    if (!co_await orders.push(std::move(job))) co_return unexpected(std::make_error_code(std::errc::operation_canceled));
    auto result = co_await answer->recv(); // sleeps until its own order is through
    if (!result) co_return unexpected(std::make_error_code(std::errc::io_error));
    co_return *result;
  });
}
```

`Reply` is a small struct of the example. It closes the channel in its destructor. So if an order gets lost on its way, because a step has failed, the one who waits hears of it at once and does
not sleep for ever.

**How the steps are divided:** `check` and `price` only compute, so they are one stage. `store` waits, so it has many workers. When all of them are busy the channel
before them fills, `push()` waits, and in the end the web process has 64 calls on their way and refuses more: nothing fills the memory.

### 5. Live for everybody

After each order the core publishes the new sum. That never waits, whoever listens. Each browser has a coroutine that reads the same ring at its own pace:

<!-- cpp: App app; -->
```cpp
app.get("/live", [&app](const Request &, Response &res) -> Task<void> {
  auto news = shm::SHMSubscriber<News>::open("orders.news", shm::From::Oldest);
  if (!news) {
    res.status(503);
    co_return;
  }
  SseStream sse(res);
  while (sse.is_open()) {
    const auto n = co_await with_stop((*news)->recv(), app.stopping());
    if (!n || !*n) break; // the server ends
    co_await sse.send_async(to_text(**n), "sum");
  }
});
```

There can be 64 subscribers. For more browsers let one coroutine of the web process subscribe, and pass it on with a
[WebSocket](04-http-and-server.md#websocket) room or a [`MessageBus`](03-pipeline.md#branches-and-joins).

## If the core dies

Try it: every answer has the process number of the core. After `kill -9` the program starts a new one, which goes on in the same shared memory. Browsers at `/live`
stay connected.

```mermaid
%% title: Three orders around a crash
sequenceDiagram
  participant W as Web process
  participant M as Shared memory
  participant A as Core
  participant B as New core
  W->>M: order 1
  M->>A: takes it
  Note over A: is killed
  M-->>W: connection_reset
  Note over W: 503: it may have been stored, so it is not repeated
  W->>M: order 2
  M-->>W: connection_refused
  Note over W: nobody has seen it: tries again after 50 ms
  B->>M: goes on in the same memory
  W->>M: order 2
  M->>B: takes it
  B-->>W: receipt
```

| The client gets | It means | The example answers |
| :-- | :-- | :-- |
| `connection_refused` | not done, for certain | nothing yet: it tries again for 2 s |
| `connection_reset` | begun, and nobody knows how far | 503. To repeat it safely, orders need a key: `IdempotencyFilter` with a store that survives |
| `timed_out` | the browser has waited for 3 s | 504 |
| `invalid_argument` | `check` has refused it | 422 |

What the core had in its pipeline is lost with it. In a real service `store` is where an order becomes safe, and only then does the customer get a receipt, as here.

## Where the threads are

```mermaid
%% title: Four threads, each with a reactor that waits for everything that concerns it
flowchart TD
  subgraph w [Web process]
    w1[Thread 1<br/>connections, its SHMClient]
    w2[Thread 2<br/>connections, its SHMClient]
  end
  subgraph c [Core]
    c1[Thread 1<br/>SHMServer, workers]
    c2[Thread 2<br/>workers]
  end
  w1 --> ring[(shared memory)]
  w2 --> ring
  ring --> c1
  c1 --> c2
```

Without load all four sleep, and an order wakes one after the other. That is what takes the time, not the work. If answers have to be faster and there are CPUs to spare,
give both processes `set_busy_poll()`: see [low latency](02-core-and-async.md#low-latency).

## Other shapes with the same parts

| You want | Change |
| :-- | :-- |
| one process only | the handler pushes into the pipeline itself, with the same channel for its answer |
| branches, such as stock and payment at the same time | `PipelineGraph` with `Gather` instead of `StaticPipeline`: [Branches and joins](03-pipeline.md#branches-and-joins) |
| rules that change while it runs | `DynamicPipeline` and `hot_swap()`: [Steps that change](03-pipeline.md#steps-that-change-while-it-runs) |
| no answer, only take it in | `SHMChannel` instead of calls, and 202 at once: [Shared memory](11-shared-memory.md#messages-of-fixed-size) |
| sensors instead of browsers at the beginning | [Signals](12-signals.md) |
| pictures and a network in the core | [`accel::Engine`](09-accelerators.md) as a stage |
| gRPC instead of HTTP and JSON | `grpc::Service` on the same `App`: [gRPC](04-http-and-server.md#http2-and-grpc) |
