# Designing a system: monolith or services

How many programs should it be? This library works in all shapes, and the same functions can move from one to another. This chapter is about how to choose, what to think of beforehand, and how the parts talk to each other. The next one, [One shop, three shapes](21-shapes.md), is a program that runs in each of them.

**In short:** begin with one program made of modules with clear borders. Take a module out into a process of its own when there is a reason that you can name. Go over the network when one machine is not enough, or when several teams have to deliver independently.

## Three shapes

```mermaid
%% title: One process with modules. They call each other
flowchart LR
  b([Browser]) --> h
  subgraph p [One process]
    h[HTTP] --> o[Orders]
    o --> s[Stock]
    o --> m[Mail]
  end
  s --> d[(database)]
```

```mermaid
%% title: Several processes on one machine. They talk through shared memory
flowchart LR
  b([Browser]) --> h
  subgraph w [Web process]
    h[HTTP]
  end
  h <-->|SHMClient| o
  subgraph c [Core]
    o[Orders, stock]
  end
  o -->|SHMChannel| m
  o --> d[(database)]
  subgraph x [Mail process]
    m[Mail]
  end
```

```mermaid
%% title: Services on several machines, each with its own data. They ask each other, or tell each other through a bus
flowchart LR
  b([Browser]) --> h[Gateway]
  h -->|asks| o[Orders]
  h -->|asks| s[Stock]
  o --> od[(orders)]
  s --> sd[(stock)]
  o -->|tells| bus[(message bus)]
  bus --> s
  bus --> m[Mail]
```

| | One process | Processes on one machine | Services on several machines |
| :-- | :-- | :-- | :-- |
| A call to another part, there and back | nanoseconds; between threads 0.8 to 20 µs | 0.2 µs polling, 23 µs and more sleeping | your network, and on top the 3 to 28 µs of the sockets at both ends |
| If one part crashes | all is gone | the others go on | the others go on, if they were built for it |
| One transaction over all data | yes | yes, with the same database | **no** |
| Deliver a part alone | no | yes | yes |
| Use more machines | only copies of the whole | likewise | each part as it needs |
| Find an error | one debugger, one log | several logs, one clock | needs tracing over all of them |
| To run it you need | a program | something that starts processes again | deployment, discovery, monitoring, a bus |

The times are those of [Performance](../performance.md), measured without a real network.

## Which one?

```mermaid
%% title: Reasons to divide, in the order in which to ask
flowchart TD
  a{Several teams that must<br/>deliver independently?} -->|yes| s[Services]
  a -->|no| b{More load than one<br/>machine can take?}
  b -->|"yes, all of it alike"| c[Copies of the monolith]
  b -->|"yes, a single part"| s2[Take out that part]
  b -->|no| d{A part that may crash,<br/>or needs its own CPUs?}
  d -->|yes| e[Processes on one machine]
  d -->|no| f[One process with modules]
```

**Good reasons for a process of its own:** it runs code that may crash (codecs, drivers, plugins). It needs CPUs for itself, because its latency must not depend on the load of the web. It has rights that the rest must not have, such as the password of the database. It has to be exchanged while the others go on.

**Bad reasons:** "services are modern"; order in the code, for which modules are enough; speed, because every border costs time.

**The worst of both** is services that can only be delivered together, or that share one database: all the costs of dividing, and none of the freedom. If two parts change together all the time, they are one part.

## Borders that can move

What makes it possible to change your mind later is that no part knows where the other one is. Each module has messages, plain structs that go in and come out, and the others have only its `Address`:

<!-- cpp-top: namespace stock { struct Left { int32_t left; }; struct Reserve { using Answer = Left; int64_t order; int32_t item, quantity; }; using Api = Protocol<Reserve>; } -->
```cpp
class Orders {
public:
  explicit Orders(Address<stock::Api> stock) : stock_(std::move(stock)) {}
  Task<Result<stock::Left>> place(int64_t order, int32_t item) {
    co_return co_await stock_.ask(stock::Reserve{order, item, 1}, 300ms);
  }

private:
  Address<stock::Api> stock_;   // here, in another process or on another machine
};
```

`main()` chooses: `inbox.address()` for a module in this process, `link->address<stock::Api>("stock")` for one elsewhere. [Modules](17-modules.md) and [Modules in other processes](22-links.md) show both, and [One shop, three shapes](21-shapes.md) is a whole program. Write even inside of one process as if it could become two:

- Pass **values**, no pointers into the other module.
- **Every question can fail**, and takes time.
- **Each table belongs to one module.** Others ask it, and do not read its tables. This is the border that is hardest to draw afterwards.

What does *not* stay the same: a function in your process either ran or did not. Over a border there is a third case, "nobody knows", and a call that takes 10 ns can take 100 ms. A chatty interface with ten small calls for each request is nothing in one process and slow between machines.

## Ask or tell

How to do both is shown in [Modules that send each other events](17-modules.md), and [between processes and machines](22-links.md).

Parts talk in two ways, and the difference matters more than the technology:

| | Ask (call) | Tell (event) |
| :-- | :-- | :-- |
| Means | "Do this and say how it went" | "This has happened" |
| Who knows whom | the caller knows the other one | the sender does not know who listens |
| If the other one is down | the caller fails, or has to wait | the message waits, *if the bus stores it* |
| When is it done | with the answer | some time later |
| Take it for | what the user is waiting for: is it in stock? | what follows from it: mail, statistics, search index |

**Ask as little as possible in a chain.** If A asks B, B asks C, and each is up 99.9 % of the time, all three are only 99.7 % of it, and their times add up. What the answer to the user does not need, tell.

## The message bus

A bus takes messages by topic and gives them to all who have subscribed. There are three kinds, and most trouble comes from taking one for another:

| Kind | A subscriber that is away | For |
| :-- | :-- | :-- |
| **Passing on**: whoever is there gets it | misses it | prices, positions, live views |
| **Queue**: each message to *one* worker of a group, until it has confirmed it | gets it later | jobs: send a mail, make a thumbnail |
| **Log**: all messages stay in order, each reader has its place | goes on where it was, or reads all once more | events of a business, several systems that build their own view |

### What there is here, and what is not

| Between | Passing on | Queue | Log |
| :-- | :-- | :-- | :-- |
| modules of a process | [`Group`](17-modules.md#many-at-once), [`MessageBus`](03-pipeline.md#branches-and-joins) | `AsyncChannel` with several receivers | [`FileSink` and `Replay`](12-signals.md#the-same-once-more), to record and play back |
| processes of a machine | [`SHMPublisher`](11-shared-memory.md#one-tells-all) | [`SHMChannel`](11-shared-memory.md#messages-of-fixed-size), [`SHMSender`](11-shared-memory.md#messages-of-any-length) for one receiver | not here |
| machines | [`Group`](17-modules.md#many-at-once) over [links](22-links.md) to modules that you know; Redis with [qbuem-db](15-together.md) | not here | not here |

**These channels are in memory.** They survive a killed process, not a power failure, and they do not confirm that a message has been *processed*. A question with `using Answer = void;` does confirm it, but whoever asks has to keep the message until then. If messages have to wait for those who are away, take a message broker that exists: NATS, RabbitMQ or Kafka. This library has no client for them; their own C and C++ clients block or have threads of their own, so call them in an [`OffloadPool`](02-core-and-async.md#work-that-blocks). With qbuem-db there is Redis: its publish and subscribe only passes on, what is sent during a lost connection is missing.

**Do you need one?** Not as long as the parts know each other: then an address or a `Group` is enough, also between machines. For jobs that must not get lost, a table in the database that you have already is often enough: one row for each job, and a worker that marks what is done.

### Behind an interface

Write your modules so that they do not know which bus it is:

```cpp
struct OrderPlaced { int64_t order; int64_t cents; };

class Events {
public:
  virtual ~Events() = default;
  virtual Task<Result<void>> tell(OrderPlaced e) = 0;
};

class EventsHere : public Events { // all subscribers are in this process
public:
  explicit EventsHere(MessageBus &bus) : bus_(&bus) {}
  Task<Result<void>> tell(OrderPlaced e) override { co_return co_await bus_->publish("orders.placed", e); }

private:
  MessageBus *bus_;
};
```

For processes of a machine the same class holds an `SHMPublisher<OrderPlaced>`, for several machines the client of your broker.

## What messages do that calls do not

As soon as messages cross a border, plan for all of these. They will happen.

### They come twice

If a confirmation gets lost, the message is sent again. No bus can prevent that, whatever it promises: only the receiver knows what it has done. So give every message a number that stays the same when it is sent again, and remember what is done, best **in the same transaction** as the work. `IdempotencyFilter` does this with a store of your own; the one in memory forgets with the process.

### Stored, but not told

The order is in the database, and then the process dies before it tells the bus. Or the other way round. Two systems cannot be changed in one step, but one can. So write the event into a table of the *same* database, in the same transaction, and let somebody else send it:

```mermaid
%% title: The outbox. Whatever fails, the event is sent at least once
sequenceDiagram
  participant O as Orders
  participant D as Database
  participant R as Relay
  participant B as Bus
  O->>D: begin
  O->>D: insert the order
  O->>D: insert the event into outbox
  O->>D: commit: both or none
  loop as long as it runs
    R->>D: what is not sent yet?
    R->>B: publish
    B-->>R: has it
    R->>D: mark as sent
  end
```

If the relay dies before the mark, the event is sent twice. That is the case before this one, and solved there.

### No transaction over all

Stock and payment are two services, and the payment is refused after the stock was reserved. Nobody can roll back both. So each step gets a step that undoes it:

```mermaid
%% title: A saga. What has been done is undone in reverse order
stateDiagram-v2
  direction LR
  [*] --> Placed
  Placed --> InStock: reserved
  InStock --> Paid: charged
  Paid --> [*]
  InStock --> Undoing: refused
  Undoing --> Cancelled: given back
  Cancelled --> [*]
```

`SagaOrchestrator` runs such steps within one process. If the process itself may die in the middle, where it was has to be in a database.

Undoing is not the same as never having happened: a customer may have seen the state in between. Decide what they are shown.

### They overtake each other

"Changed" arrives before "placed". Order holds, if at all, only within one queue with one worker. So send all messages about the *same* thing through the same one, by its number, or give each message a version, and ignore what is older than what you have.

### Old and new at the same time

Services are not replaced at the same moment. So a new version has to understand old messages, and an old one the new. Only add fields, never change the meaning of one, and give those that are missing a default. In shared memory a struct has to be the same on both sides: put the version into the name, such as `orders.v2`, and offer both until the last old program is gone.

### They pile up

If the receivers are slower than the senders, something has to give. Within a machine [back-pressure](14-concepts.md#channels-and-back-pressure) does it by itself. A broker takes everything until its disk is full. Watch how old the oldest message is: that says more than how many there are. And decide where a message goes that fails every time, so that it does not hold up all the others: `DeadLetterQueue`.

## Things to decide before you begin

| Question | Why now | A good beginning |
| :-- | :-- | :-- |
| Which data belongs to whom? | nearly impossible to change later | one owner for each table |
| What may get lost, and what may come twice? | decides on the kind of bus | orders: neither, with keys; live numbers: both |
| How fast must it be, for how many of 100? | decides on threads and borders | write down a p99, and measure it from the first day |
| How much at the same time? | sizes of channels, pools, limits | twice the peak that you expect, then refuse |
| What does the user see if a part is down? | needs a decision, not technology | what does not depend on it still works |
| How long does one wait for an answer? | without a limit, a slow part stops all | `with_timeout()` at each border, shorter on the inside than on the outside |
| Who may try again? | if all layers try three times, one request becomes 27 | only one layer, with `RetryAction` and growing pauses, and a `CircuitBreaker` |
| Who may do what? | a border is also one for rights | check the token at the edge, and again where the data is |
| How do you find one request in all logs? | cannot be added in the middle of a problem | `request_id()` and `make_trace_middleware()` from the beginning, and pass `traceparent` on |
| How do you exchange a part while it runs? | the first update comes soon | `drain()`, `readiness_endpoint()`, old and new messages side by side |

## From one to many

You need not decide it all today. This way each step can be the last one, and each gives something of use:

1. **One process**, modules behind addresses. Copies of it behind a proxy, if all state is in the database.
2. **Take the web out**, as in [From the web to the core](13-web-to-worker.md). A crash of the core does not end connections any more. The address leads somewhere else then, the module does not change.
3. **An outbox** as soon as an event must not get lost, even without any broker: at first the relay calls the modules itself.
4. **One service on its own**, with the best reason and the fewest borders. It gets its own tables. Now you need a broker, tracing and deployment: learn that with one, not with ten.
5. **More of them** only when the last one was worth it.

## Before you call it done

- [ ] Kill each process with `kill -9` under load. What is lost, and does it say so?
- [ ] Stop each part for a minute. Do the others recover without help?
- [ ] Make one part slow, not dead: that is worse. Do the timeouts hold?
- [ ] Send each message twice, and two in the wrong order.
- [ ] Run the old and the new version side by side.
- [ ] Follow one request through all logs.
- [ ] [Before production](../production-checklist.md) for each server.
