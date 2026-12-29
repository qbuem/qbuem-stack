# Modules that send each other events

In a larger program the parts should not call into each other's insides. This chapter shows a shape that has proved itself: **each part has a queue of its own, and the others know only its address**. It is often called *actors* or *active objects*.

The classes are in `<qbuem/msg.hpp>`. The code here is close to that of [`modules_example.cpp`](https://github.com/qbuem/qbuem-stack/blob/main/examples/06-ipc-messaging/modules/modules_example.cpp), which runs and checks itself. The same modules can be in other processes and on other machines: that is [the next chapter](22-links.md).

<!-- cpp-all:
namespace stock {
struct Left { int32_t left; };
struct Reserve { using Answer = Left; int64_t order = 0; int32_t item = 0; int32_t quantity = 1; };
struct Restocked { int32_t item; int32_t quantity; };
using Api = Protocol<Reserve, Restocked>;
}
struct Stock {
  Result<stock::Left> on(stock::Reserve &);
  void on(stock::Restocked &);
};
-->

## The idea

```mermaid
%% title: Each module has an inbox and one coroutine that empties it
flowchart LR
  w[Web] -->|ask| q1
  t[Clock] -->|tell| q1
  subgraph stock [Stock]
    q1[(inbox)] --> s1[on Reserve<br/>on Restocked]
  end
  s1 -->|tell| q2
  subgraph mail [Mail]
    q2[(inbox)] --> s2[on Placed]
  end
```

- **One message after the other.** Only the module's own coroutine touches its data. So it needs no lock, and there is no race.
- **No thread waits.** Who asks is a coroutine that sleeps, and its thread does something else meanwhile.
- **Messages have types.** Any that the module does not understand does not compile, and nothing has to be parsed.

Where threads meet, and what is safe there:

| | |
| :-- | :-- |
| Many threads send to one inbox | safe: each claims its own place in the queue, without a lock |
| The message | belongs to the module alone, which may change it. What a *pointer* in it leads to is still shared: do not change that after sending |
| The answer | has a place of its own for each question. If it comes too late it is dropped |
| `serve(module, 8)`, several at a time | all on one thread, so there is no race. But after a `co_await` another `on()` may have changed the module: look again |
| One `Reply` | may move to another thread, but two threads must not call it at once |

## A module from beginning to end

**1. What it understands.** Messages are plain structs. One with an `Answer` is a question, any other is an event:

<!-- cpp-top:
#define stock another_stock
-->
```cpp
namespace stock {
struct Left      { int32_t left; };
struct Reserve   { using Answer = Left; int64_t order; int32_t item; int32_t quantity = 1; };
struct Restocked { int32_t item, quantity; };
using Api = Protocol<Reserve, Restocked>;
}
```

**2. What it does.** One function for each message. If one is missing, it does not compile:

<!-- cpp-top:
#define Stock AnotherStock
-->
```cpp
class Stock {
public:
  Result<stock::Left> on(stock::Reserve &m) {
    // no lock: only this module comes here
    int32_t &left = items_[m.item];
    if (left < m.quantity) return unexpected(std::make_error_code(std::errc::result_out_of_range));
    return stock::Left{left -= m.quantity};
  }
  void on(stock::Restocked &m) { items_[m.item] += m.quantity; }

private:
  std::map<int32_t, int32_t> items_;
};
```

**3. Where it runs.** On a thread of your choice, which several modules may share:

<!-- cpp: Dispatcher dispatcher; -->
```cpp
Stock stock;
// so many may wait, for each priority
Inbox<stock::Api> inbox(1024);
dispatcher.spawn(inbox.serve(stock));
```

**4. Who uses it** has the address, and nothing else. It may be copied, and used from any thread:

<!-- cpp-top: std::string to_json(const stock::Left &); Result<stock::Reserve> reserve_from(std::string_view); -->
<!-- cpp: App app; Address<stock::Api> address; -->
```cpp
app.post("/reserve", [address](const Request &req, Response &res) -> Task<void> {
  // with the JSON library of your choice
  const auto question = reserve_from(req.body());
  if (!question) {
    res.status(400);
    co_return;
  }
  // sleeps until the answer is there, or its time is over
  const auto r = co_await address.ask(*question, 300ms);
  if (r) res.status(200).body(to_json(*r));
  // may be sent again
  else if (surely_not_done(r.error())) res.status(503);
  else if (r.error() == std::errc::timed_out) res.status(504);    // nobody knows
  else res.status(409);
});
```

This handler looks nearly the same for every question. So there is [`expose()`](#from-the-web), which writes it for you.

### Does `co_await` block?

It stops **this one request** at this line. It stops no thread:

| While a handler is at `co_await stock.ask(…)` | |
| :-- | :-- |
| the lines after it | wait. They need the answer |
| the thread | goes on with other connections and coroutines |
| other requests | are served, also by the same thread |
| the module | works on its queue, one message after the other |
| the memory | keeps the local variables of the handler |

So a thousand requests can wait at the same time on one thread. What does block is a call *without* `co_await` that takes long: `sleep_for`, reading a file, a long calculation. Then everything on this thread stands still.

Two questions that do not depend on each other need not wait for each other: [`TaskGroup`](02-core-and-async.md#several-things-at-once), or `Group::ask`.

## Ways to send

| | One receiver | Many receivers |
| :-- | :-- | :-- |
| **No answer** | `address.tell(event)` | `group.tell(event)` |
| **No answer, but wait for room** | `co_await address.send(event, limit)` | |
| **With an answer** | `co_await address.ask(question, limit)` | `co_await group.ask(question, limit)` |
| **From a thread without a reactor**, such as `main()` | `address.ask_blocking(question, limit)` | |

### Tell

`tell` puts a message into the inbox and returns at once. It fails if the inbox is full or the module has ended. **Decide what full means**, for each kind of message:

| What is sent | If the inbox is full |
| :-- | :-- |
| orders, commands | refuse, and tell the caller; or wait with `co_await address.send()` |
| measurements, positions | leave it out: the next one is better anyway. A slow function that only needs the newest: [`Beside`](03-pipeline.md#branches-and-joins) |

### Ask

```mermaid
%% title: Ask. The coroutine waits, its thread does not
sequenceDiagram
  participant A as Caller
  participant Q as Inbox
  participant M as Module
  A->>Q: question, with the right to answer
  Note over A: sleeps, the thread goes on with others
  Q->>M: takes it
  M-->>A: answer
  Note over A: goes on in its own thread
```

There is always an answer, and always in time. If the module drops the question or ends, the caller hears of it at once. What an error means decides what you may do next:

| Error | It means | Send it again? |
| :-- | :-- | :-- |
| `not_connected`, `no_buffer_space` from the library | **surely not done**: it never got in. `surely_not_done(error)` is true | yes |
| `timed_out` | **nobody knows**: it may still be done | only if twice is like once |
| `connection_reset` | nobody knows: the module has ended or dropped it | only if twice is like once |
| any other | the module says so | that depends on what it says |

So do not use `no_buffer_space` and `not_connected` for errors of your own: for "sold out", for example, take `result_out_of_range`. The library never sends anything a second time by itself.

A question whose time is over before the module has seen it is not begun any more.

### Many at once

<!-- cpp: Address<stock::Api> north, south; -->
```cpp
Group<stock::Api> all({north, south});
size_t heard = all.tell(stock::Restocked{.item = 7, .quantity = 100});
std::vector<Result<stock::Left>> answers = co_await all.ask(stock::Reserve{.quantity = 0}, 300ms);
```

All are asked at the same time, with one time limit for all. There is a result for each: the answer, or why there is none. So one module that is down does not spoil the answers of the others, and the caller decides whether two of three are enough. Members can be added and removed at any time, also while others send.

## What takes long

A module works on one message at a time. If one takes a second, all behind it wait for a second. There are three ways out, depending on how long it takes.

**It only waits**, for a database or another module. Then `on()` is a coroutine, and `serve(module, 16)` lets 16 of them wait at the same time. They still share one thread, so between two `co_await` nobody disturbs them; but after a `co_await` the data of the module may have changed.

**It computes, up to some seconds: answer later.** The module takes the right to answer, gives it away, and takes the next message at once:

<!-- cpp-top: struct Audit { using Answer = int32_t; }; int32_t count(int32_t); -->
```cpp
class Shelf {
public:
  void on(Audit &, Reply<int32_t> reply) { work_.spawn(audit(pool_, left_, std::move(reply))); }

private:
  // a copy of what it needs
  static Task<Result<void>> audit(OffloadPool &pool, int32_t left, Reply<int32_t> reply) {
    // blocks a thread of the pool, not this one
    reply(co_await pool.run([left] { return count(left); }));
    co_return Result<void>{};
  }
  OffloadPool pool_{2};
  TaskGroup work_;
  int32_t left_ = 0;
};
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

For the caller nothing changes. If a reply is forgotten, the caller hears `connection_reset`: nobody waits for ever.

**Longer: a job.** Nobody should hold a connection for minutes. So the first answer is only a number, and the caller asks with it how far it is: `Jobs`, in [Requests that take long](19-long-work.md).

| How long | In the module | For the browser |
| :-- | :-- | :-- |
| microseconds | in `on()` | 200 with the result |
| up to some seconds | `Reply`, later | 200, a little later; the time limit of `ask` is above it |
| longer | `Jobs` | **202** with the number. Then `GET /jobs/17`, or [`SseStream`](04-http-and-server.md) |

## When something must really wait

Sometimes the next step may only begin when the one before is done. That is an **order**, not a reason to stop a thread: `co_await` gives the order, and the thread stays free.

While a module waits with `co_await` inside of `on()`, its *own* queue stands still, so nothing changes under its hands. That is often what you want. But then beware:

- **Two that ask each other** wait for ever. The time limit of `ask` ends it. Better let questions go in one direction only, from the outside to the inside, and use `tell` for the way back.
- **A long wait** delays all that is in the queue. Give such work a coroutine of its own, and let that `tell` the module the result.

A thread that is not one of a reactor, such as `main()`, can wait with `ask_blocking()`. Never do that in a thread that runs a reactor: all its coroutines would stand still.

## One way in

A group of modules is a layer, or later a service. Give it **one entry**, a module as well, and give nobody the addresses behind it:

<!-- cpp-top: std::vector<Address<stock::Api>> shelves_; size_t next_ = 0; -->
```cpp
struct Entry {
  Task<Result<stock::Left>> on(stock::Reserve &m) {
    // checked once for all shelves
    if (m.quantity <= 0) co_return unexpected(std::make_error_code(std::errc::invalid_argument));
    co_return co_await shelves_[next_++ % shelves_.size()].ask(m, 1s);
  }
};
```

What is checked at the entry (rights, limits, sizes) need not be checked behind it. How many shelves there are, and who does what, can change without anyone noticing. Let such an entry `serve(entry, 64)`, or it asks one shelf after the other.

## Small messages and large data

A picture must not hold up the command to stop. So large data goes into a [`Blob`](22-links.md#large-data): the message stays small, and within a process nothing is copied. And `Priority::High` lets a message overtake all others that wait:

<!-- cpp-top: namespace view { struct Picture { int32_t width, height; Blob pixels; }; struct Stop {}; using Api = Protocol<Picture, Stop>; } -->
<!-- cpp: Address<view::Api> viewer; Blob pixels; -->
```cpp
(void)viewer.tell(view::Picture{.width = 1920, .height = 1080, .pixels = pixels}, Priority::Low);
(void)viewer.tell(view::Stop{}, Priority::High);
```

What one thread sends to one inbox with one priority arrives in that order. Nothing is promised beyond that.

## From the web

JSON is only for those outside. This library has none. Bring one, as a type with two functions:

<!-- cpp: skip, needs a JSON library -->
```cpp
#include <qbuem/msg/expose.hpp>

struct Json { // here with qbuem-json. Any other will do
  template <typename T> static Result<T> read(std::string_view text) { return qbuem::json::read<T>(text); }
  template <typename T> static std::string write(const T &value) { return qbuem::json::write(value); }
};

// POST: JSON in, ask, JSON out
expose<stock::Reserve, Json>(app, "/reserve", address, 300ms);
```

A question gives 200 and its answer, an event 202. Errors become the status that fits: 503 with `Retry-After` if it was surely not done, 504 if nobody knows, 422, 403, 404 or 409 for what the module says, and 500 without details for all else. It takes only `application/json`, because forms on other websites can send all else in the name of a visitor.

**Everybody who reaches the server can call it.** Who may do that is for [middleware](05-crypto-and-security.md) to decide, as with every route.

## Name or address?

[`MessageBus`](03-pipeline.md#branches-and-joins) finds the receivers by the name of a topic. That is the same mechanism with one step before it: in the end, the message lies in a queue.

| | Address | Topic of a bus |
| :-- | :-- | :-- |
| Who is known | the sender knows the receiver | the sender knows nobody |
| Types | checked by the compiler | checked when it is sent |
| Put in and taken out, in one thread | 10 ns | 53 ns |
| For | commands, questions | events that anybody may want to hear |

Waking the other thread takes microseconds, so the difference in time rarely matters: a question and its answer take 0.3 µs within a thread and 3.3 µs to another one that sleeps (p50, M1 Pro). See [Performance](../performance.md#messages-between-modules).

> `MessageBus` gives a message to **all** subscribers, `SHMBus` to **one** of them. For all, between processes, take a `Group`, or [`SHMPublisher`](11-shared-memory.md#one-tells-all) if some may be lost.

## The end

Close from the outside to the inside: first the web server, then each inbox. `close()` takes nothing new, `serve()` returns when all that waited is done, and `Dispatcher::drain()` waits for that. Who asks a module that has ended hears `not_connected`.
