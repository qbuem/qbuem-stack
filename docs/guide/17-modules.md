# Modules that send each other events

In a larger program the parts should not call into each other's insides. This chapter shows a shape that has proved itself: **each part has a queue of its own, and the others know only its address**. It is often called *actors* or *active objects*.

All code here is from [`modules_example.cpp`](https://github.com/qbuem/qbuem-stack/blob/main/examples/06-ipc-messaging/modules/modules_example.cpp), which runs and checks itself. Its helpers in [`inbox.hpp`](https://github.com/qbuem/qbuem-stack/blob/main/examples/06-ipc-messaging/modules/inbox.hpp), about 130 lines, are not a part of the library: take them, and change them as you need.

## The idea

```mermaid
%% title: Each module has a queue and one coroutine that empties it
flowchart LR
  w[Web] -->|ask| e
  subgraph stock [Stock]
    e[Entry] --> q1[(queue)]
    e --> q2[(queue)]
    q1 --> s1[Shelf 0]
    q2 --> s2[Shelf 1]
  end
  t[Clock] -->|tell| e
```

- **One message after the other.** Only the module's own coroutine touches its data. So it needs no lock, and there is no race.
- **No thread waits.** Who asks is a coroutine that sleeps, and its thread does something else meanwhile.
- **Messages have types.** The queue knows which ones the module understands. Any other does not compile, and nothing has to be parsed.

## Four ways to send

| | One receiver | Many receivers |
| :-- | :-- | :-- |
| **No answer** | `tell` | `broadcast` |
| **With an answer** | `ask` | `ask_all` |

### A module

<!-- cpp: skip, an excerpt of modules_example.cpp, which is compiled and run -->
```cpp
using ShelfBox = Inbox<Ask<Reserve, Reserved>, PriceChanged, Picture, Halt>; // all that it understands

Task<void> Shelf::run() {
  while (auto message = co_await box_->recv()) {                 // sleeps until there is one
    if (std::holds_alternative<Halt>(*message)) break;
    if (auto *a = std::get_if<Ask<Reserve, Reserved>>(&*message)) reserve(*a);
    else if (auto *price = std::get_if<PriceChanged>(&*message)) cents.store(price->cents);
    // …
  }
}
```

`Inbox` is a [`PriorityChannel`](03-pipeline.md#channels) of a `std::variant`. `dispatcher.spawn_on(2, shelf.run())` puts the module on a thread of your choice. Several modules can share one.

### Tell

`address.tell(PriceChanged{950})` puts a message into the queue and returns at once. It fails if the queue is full or the module has ended. **Decide what full means**, for each kind of message:

| What is sent | If the queue is full |
| :-- | :-- |
| orders, commands | refuse, and tell the caller; or wait with `co_await send()` |
| measurements, positions | leave it out: the next one is better anyway. A slow function that only needs the newest: [`Beside`](03-pipeline.md#branches-and-joins) |

### Ask

```mermaid
%% title: Ask. The coroutine waits, its thread does not
sequenceDiagram
  participant A as Caller
  participant Q as Queue of the module
  participant M as Module
  A->>Q: question, with a channel for the answer
  Note over A: sleeps, the thread goes on with others
  Q->>M: takes it
  M-->>A: answer
  Note over A: goes on in its own thread
```

<!-- cpp: skip, an excerpt of modules_example.cpp, which is compiled and run -->
```cpp
Result<Reserved> r = co_await ask<Reserved>(shelf, Reserve{3}, 1s);
```

With the question goes a channel with one place. If the module drops the question or ends, the channel is closed, and the caller hears of it at once. There are three ways to fail, and they mean different things:

| Error | It means |
| :-- | :-- |
| `not_connected`, `no_buffer_space` | not done, for certain: it never got into the queue |
| `connection_reset` | the module has ended or dropped it |
| `timed_out` | **nobody knows**: it may still be done |

### Ask all

<!-- cpp: skip, an excerpt of modules_example.cpp, which is compiled and run -->
```cpp
std::vector<Result<Reserved>> counts = co_await ask_all<Reserved>(shelves, Reserve{0}, 1s);
```

All are asked at the same time, with one time limit for all. There is a result for each: the answer, or why there is none. So one module that is down does not spoil the answers of the others, and the caller decides whether two of three are enough.

## A request from beginning to end

One request from a browser, through a module, and back:

```mermaid
%% title: Six steps. While one of them waits, no thread does
sequenceDiagram
  participant B as Browser
  participant H as Handler
  participant M as Module
  B->>H: 1 bytes, JSON
  Note over H: 2 makes a struct of it
  H->>M: 3 ask
  Note over M: 4 takes it, does it
  M-->>H: 5 reply
  H-->>B: 6 status, JSON
```

**1. Define it.** A request and its answer are plain structs. `Ask<Reserve, Reserved>` says that they belong together:

<!-- cpp: skip, an excerpt of modules_example.cpp, which is compiled and run -->
```cpp
struct Reserve { int32_t quantity; };        // the question
struct Reserved { int32_t shelf, left; };    // its answer
using ShelfBox = Inbox<Ask<Reserve, Reserved>, PriceChanged, Halt>;   // what the module understands
```

**2, 3 and 6. Make it, send it, use the answer.** This is all that the web handler does:

<!-- cpp-top: struct Reserved { int32_t shelf, left; }; struct Stock { Task<Result<Reserved>> reserve(int32_t); }; Result<int32_t> quantity_of(std::string_view); std::string to_json(const Reserved &); -->
<!-- cpp: App app; Stock stock; -->
```cpp
app.post("/reserve", [&stock](const Request &req, Response &res) -> Task<void> {
  const auto quantity = quantity_of(req.body());          // with the JSON library of your choice
  if (!quantity) {
    res.status(400);
    co_return;
  }
  const auto r = co_await stock.reserve(*quantity);       // sleeps until the answer is there, or its time is over
  if (r) res.status(200).body(to_json(*r));
  else if (r.error() == std::errc::timed_out) res.status(504);
  else if (r.error() == std::errc::no_buffer_space) res.status(503);
  else res.status(409);
});
```

**4 and 5. Take it, do it, answer.** `reply` is a function that came with the question. It knows the way back:

<!-- cpp: skip, an excerpt of modules_example.cpp, which is compiled and run -->
```cpp
void Shelf::reserve(Ask<Reserve, Reserved> &a) {
  if (a.question.quantity > left_) return a.reply(unexpected(error(std::errc::result_out_of_range)));
  left_ -= a.question.quantity;
  a.reply(Reserved{number_, left_});
}
```

### Does `co_await` block?

It stops **this one request** at this line. It stops no thread:

| While a handler is at `co_await ask(…)` | |
| :-- | :-- |
| the lines after it | wait. They need the answer |
| the thread | goes on with other connections and coroutines |
| other requests | are served, also by the same thread |
| the module | works on its queue, one message after the other |
| the memory | keeps the local variables of the handler |

So a thousand requests can wait at the same time on one thread. What does block is a call *without* `co_await` that takes long: `sleep_for`, reading a file, a long calculation. Then everything on this thread stands still.

Two questions that do not depend on each other need not wait for each other: [`TaskGroup`](02-core-and-async.md#several-things-at-once), or `ask_all`.

## What takes long

A module works on one message at a time. If one takes a second, all behind it wait for a second. So it must not do such work in its loop. There are two ways, depending on how long.

### Up to some seconds: answer later

The module gives the reply away and takes the next message at once. Who has the reply answers when it is ready:

<!-- cpp: skip, an excerpt of modules_example.cpp, which is compiled and run -->
```cpp
// In the loop: begin it, and go on.
work_.spawn(audit(*pool_, left_, std::move(slow->reply)));   // work_ is a TaskGroup

static Task<Result<void>> audit(OffloadPool &pool, int32_t left, Reply<Audited> reply) {
  reply(co_await pool.run([left] { return count(left); }));  // blocks a thread of the pool, not this one
  co_return Result<void>{};
}
```

```mermaid
%% title: The answer comes later. Another question overtakes it
sequenceDiagram
  participant A as Caller 1
  participant C as Caller 2
  participant M as Module
  participant P as OffloadPool
  A->>M: Audit
  M->>P: takes the reply with it
  C->>M: Reserve
  M-->>C: at once
  P-->>A: result
```

For the caller nothing changes: `co_await ask<Audited>(…)`. Give the work a **copy** of the data that it needs. The module goes on meanwhile, and its data changes.

### Longer: a job

Nobody should hold a connection for minutes. So the first answer is only a number, and the rest comes as messages to a queue of the one who asked:

<!-- cpp: skip, an excerpt of modules_example.cpp, which is compiled and run -->
```cpp
struct Progress { int32_t job, percent; };
struct Finished { int32_t job; Audited result; };
using ReportBox = Inbox<Progress, Finished>;
struct StartAudit { Address<ReportBox> report_to; };         // the way back is a part of the request

auto job = co_await ask<Started>(shelf, StartAudit{Address<ReportBox>(reports)}, 1s);   // a number, at once
while (auto m = co_await reports->recv()) { /* Progress, Progress, Finished */ }
```

If the one who asked is gone, `tell` fails, and the work can end early.

| How long | In the module | For the browser |
| :-- | :-- | :-- |
| microseconds | in its loop | 200 with the result |
| up to some seconds | reply later | 200, a little later; the time limit of `ask` is above it |
| longer | a job | **202** with the number. Then `GET /jobs/17`, or [`SseStream`](04-http-and-server.md) or a [WebSocket](04-http-and-server.md#websocket) that passes on each `Progress` |

That is only the good case. What if there is too much to do, the work fails, or the client goes away? **[Requests that take long](19-long-work.md)** goes through all of it.

## When something must really wait

Sometimes the next step may only begin when the one before is done. That is an **order**, not a reason to stop a thread: `co_await` gives the order, and the thread stays free.

While a module waits with `co_await` inside of its loop, its *own* queue stands still, so nothing changes under its hands. That is often what you want. But then beware:

- **Two that ask each other** wait for ever. The time limit of `ask` ends it. Better let questions go in one direction only, from the outside to the inside, and use `tell` for the way back.
- **A long wait** delays all that is in the queue. Give such work a coroutine of its own, and let that `tell` the module the result.

A thread that is not one of a reactor, such as `main()`, can wait with a `std::future`, as at the end of the example. Never do that in a thread that runs a reactor: all its coroutines would stand still.

## One way in

A group of modules is a layer, or later a service. Give it **one entry**, and give nobody the addresses behind it:

<!-- cpp: skip, an excerpt of modules_example.cpp, which is compiled and run -->
```cpp
class Stock { // others get this one and never the address of a shelf
public:
  Task<Result<Reserved>> reserve(int32_t quantity) {
    if (quantity <= 0) co_return unexpected(error(std::errc::invalid_argument)); // checked once for all shelves
    co_return co_await ask<Reserved>(shelves_[next_.fetch_add(1) % shelves_.size()], Reserve{quantity}, 1s);
  }
  // …
};
```

What is checked at the entry (rights, limits, sizes) need not be checked behind it. How many shelves there are, and who does what, can change without anyone noticing. And when the layer moves to another process, only the entry changes.

## Small messages and large data

Send commands and large data in different ways, or a picture holds up the command to stop.

| | Commands, events | Pictures, tensors, files |
| :-- | :-- | :-- |
| In a process | the queue; `Priority::High` for what must overtake | a `shared_ptr` in the message: only the owner changes, nothing is copied |
| Between processes | [`SHMChannel`, `SHMClient`](11-shared-memory.md#which-one) | pictures: [`SharedOutput`](10-video.md#to-another-process); others: a channel of their own |
| Between machines | a connection for them alone | a second connection, in pieces |

The order of messages holds for one sender, one receiver and one priority. Nothing is promised beyond that.

## In which form?

| Where to | Form | Why |
| :-- | :-- | :-- |
| the same process | the struct itself | nothing to convert |
| another process on this machine | a struct without pointers | as above: it lies in memory that both see |
| another machine, own program | bytes with a length before them ([frames](07-buffers-codecs-middleware.md#codecs)), or JSON | JSON is easier to keep compatible, and slower |
| browsers, others | JSON | everybody can read it |

JSON costs its time in **each** message, on both sides. For a message with 12 numbers, writing and reading took 250 ns with qbuem-json and 3 ns as a struct; for 1000 `float` about 30 µs and 0.06 µs (M1 Pro, one thread, without a network). A way through sockets takes 3 to 28 µs, so for *small* messages JSON is not what makes a service slow. For large lists, or if a message is converted again at each of five stations, it is.

This library prefers no JSON library. Where it needs one, as in `EntityRouter`, you give it a struct with two functions, `write` and `read`.

**If structs change**, both sides have to notice. In shared memory `open()` refuses if the size differs. That is not enough: a new small field can lie in the unused bytes at the end of the old struct, and the size stays the same. So put a version into the name, such as `orders.v2`, whenever a struct changes.

## Name or address?

[`MessageBus`](03-pipeline.md#branches-and-joins) finds the receivers by the name of a topic. That is the same mechanism with one step before it: in the end, the message lies in a queue.

| | Address | Topic of a bus |
| :-- | :-- | :-- |
| Who is known | the sender knows the receiver | the sender knows nobody |
| Types | checked by the compiler | checked when it is sent |
| Put in and taken out, in one thread | 10 ns | 53 ns |
| For | commands, questions | events that anybody may want to hear |

Waking the other thread takes microseconds, so the difference in time rarely matters. In the example a question to a module in a sleeping thread and its answer take 3.3 µs (p50) and 8 to 15 µs (p99) on an M1 Pro.

> `MessageBus` gives a message to **all** subscribers, `SHMBus` to **one** of them. For all, between processes, take [`SHMPublisher`](11-shared-memory.md#one-tells-all).

## What is not here yet

Said plainly, so that you can plan:

- `Inbox`, `Address`, `ask` and `ask_all` are code of the example, not classes of the library.
- They work within one process. Between processes there are [calls](11-shared-memory.md#question-and-answer) and channels, with other names and other functions.
- Between machines there is HTTP, gRPC as a server, WebSocket, TCP and [reliable UDP](06-net-io-shm.md), but no bus and nothing that stores messages on disk until they are done. See [the message bus](16-architecture.md#the-message-bus).
