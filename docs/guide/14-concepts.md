<!-- cpp-all:
inline Task<Result<size_t>> read_some() { co_return size_t{1}; }
inline void use(size_t) {}
-->
# Concepts

The ideas behind this library, from the beginning. You can use everything without having read this. But if a program is slower than you expect, or you wonder why an
interface is as it is, the reason is mostly here. The numbers are measured, see [Performance](../performance.md): Linux in a virtual machine on an M1 Pro, unless it says otherwise.

## Latency and throughput

**Throughput** is how many things are done in a second. **Latency** is how long one of them takes. They are not the same, and often one costs the other: a bus takes more people per hour than a
car, but you wait for it.

| What happens | takes about |
| :-- | --: |
| a value into a channel and out again, on one thread | 7 ns |
| the same through shared memory | 10 ns |
| find one of 100 routes | 18 ns |
| start a coroutine on its own thread | 55 ns |
| one item through four plain steps in one thread | 170 ns |
| there and back between two threads that do not sleep | 0.8 µs |
| a request and its answer over a socket, both on one CPU | 3 µs |
| there and back between two threads that sleep | 20 µs |
| write to a disk and wait until it is safe (macOS) | 10 ms |

Two things follow. **Waking a sleeping thread takes longer than nearly all work on a message.** So the question is seldom how fast the code is, but how often somebody has to be woken.
And **every way to another thread costs more than a small step of work**, so more threads make a single item slower, not faster.

**Percentiles.** p50 is the median: half of all are faster. p99 is what 99 of 100 stay below. If a page needs 100 answers, most pages have at least one that is slower than the p99.
That is why this documentation gives both, and why a mean says little.

## Waiting without a thread

A server mostly waits: for the client, the database, the disk. In the simplest design each connection has a thread that waits with it. That is easy to read, but each of them needs a stack,
and the system has to switch between them.

```mermaid
%% title: Two connections with one thread. While one waits, the other is served
sequenceDiagram
  participant K as Kernel
  participant T as Thread with a reactor
  participant A as Connection A
  participant B as Connection B
  T->>K: wait for anything
  K-->>T: A is readable
  T->>A: go on
  A-->>T: needs the database: sleeps
  T->>K: wait for anything
  K-->>T: B is readable
  T->>B: go on
  B-->>T: answer is sent: sleeps
  K-->>T: the database has answered A
  T->>A: go on
```

An **event loop**, called reactor here, turns this around: one thread asks the kernel for *anything* that is ready, and goes on with what waits for it. The kernel has three ways to ask:

| | Idea | Used here |
| :-- | :-- | :-- |
| kqueue | register once what you want to know, then collect events | macOS |
| epoll | the same | Linux, by default |
| io_uring | write wishes into a ring that the kernel reads, and read results from another one: several with one system call | Linux, on request |

With kqueue and epoll the reactor registers a socket once and is told of *changes* (edge-triggered). The registration stays after an event, so a connection that is read again and again costs no
system call for it each time.

The price: whoever does not give the thread back holds up all others on it. That is the one rule of this design, and the reason for the
[`OffloadPool`](02-core-and-async.md#work-that-blocks).

## Coroutines

Without help, an event loop makes programs of callbacks: "when the bytes are there, call this, and it calls that". A **coroutine** is a function that can stop in the middle and go on later. So the code reads
from top to bottom as if it blocked:

```cpp
Task<void> connection() {
  while (true) {
    const auto n = co_await read_some(); // may sleep here, and the thread serves others
    if (!n || *n == 0) co_return;
    use(*n);
  }
}
```

What the compiler makes of it is an object, the **frame**, with the local variables and the place where to go on:

```mermaid
%% title: What a coroutine consists of
classDiagram
  class Frame {
    parameters, copied or moved
    local variables
    place where to go on
  }
  class Promise {
    result or exception
    who waits for the result
  }
  class Task {
    owns the frame
  }
  class Awaiter {
    await_ready(): is it there already?
    await_suspend(): sleep, and who wakes me
    await_resume(): the value
  }
  Task *-- Frame
  Frame *-- Promise
  Frame --> Awaiter : co_await
```

`co_await x` asks `x` three questions. *Are you ready?* If so, the function simply goes on, without having slept. If not, *who wakes me?* The awaiter leaves the coroutine's handle where the event will come,
and the thread returns to the reactor. When the event is there, the reactor calls the handle, and the awaiter gives *the value*.

- The frame usually lies on the heap. That is the allocation that the tables count. Memory of a frame that has ended is used for the next one of that size.
- A function that need not wait costs nothing of it. `Step<T>` is made for that: a value, or a `Task` if it really has to wait.
- As a frame holds *references* only as references, what they refer to must live as long as the coroutine. Pass values, and all is well.
- Giving up is destroying the frame where it sleeps. All destructors run, and each awaiter takes back what it had asked for. This is how `with_timeout()` works.

## Channels and back-pressure

A **channel** is a queue with a limit. The limit is the point. If a step takes 10 ms and gets an item each millisecond, a queue without one grows until the memory is full, and every item waits longer than the one before. With a limit, the sender has to wait when
the queue is full. The one before it has to wait then too, and so on back to the source. That is **back-pressure**: the slowest step sets the speed, and nothing piles up.

```mermaid
%% title: The slowest step sets the pace of all, and only as much waits as the channels hold
flowchart LR
  s([source<br/>1000 per s]) --> c1[(full)]
  c1 --> a[parse<br/>50 000 per s]
  a --> c2[(full)]
  c2 --> b[store<br/>100 per s]
  b --> c3[(empty)]
  c3 --> d[report]
```

What to do when it is full is a decision about your data, not about technology:

| If full | Take | For |
| :-- | :-- | :-- |
| wait | `send()`, `push()` | orders, files: nothing may be lost |
| drop the new one, and know it | `try_send()`, `try_push()` | log lines, statistics |
| drop the oldest | `SHMPublisher`, a camera's pictures | prices, positions, pictures: only the newest counts |
| refuse at the door | `rate_limit()`, `set_max_connections()` | requests of strangers |

**How large?** A channel need only be large enough to bridge the fluctuations. In one that is always full, items wait for `capacity × time per item`: 256 places before a step of 1 ms are a quarter of a second. For pictures and control take 1 to 4.

**How many workers?** As many as items are in a step at the same time: `items per second × seconds per item`. 500 orders per second that wait 20 ms each for a database need 10. For a step that computes, more workers than CPUs are of no use.

## Without locks

A lock makes threads wait for each other, and if the one that has it is put to sleep by the system, all wait. The rings of this library do without. This is how `AsyncChannel` works, and `SHMChannel` in the main:

```mermaid
%% title: The number of a place says whose turn it is. Here for place 2 of a ring with 4
stateDiagram-v2
  direction LR
  state "number 2<br/>free for sender 2" as f
  state "number 3<br/>full, for receiver 2" as g
  state "number 6<br/>free for sender 6" as h
  [*] --> f
  f --> g: written
  g --> h: read
```

1. Senders have a common counter, `tail`. Whoever wants to send looks whether the place with that number is free, and moves the counter on with a single atomic instruction, compare-and-swap. If somebody else was faster, it takes the next number.
2. Now the place belongs to this sender alone. It writes the value, and *then* the new number of the place.
3. A receiver does the same with `head`. It sees by the number that the value is there.

Two details decide whether this is fast:

- **Cache lines.** CPUs exchange memory in pieces of 64 or 128 bytes. If `head` and `tail` were in one piece, senders and receivers would take it away from each other all the time although they do not even use the same number: *false sharing*. So each has a line of its own.
- **Order.** CPUs and compilers may change the order of writes. The value must be visible before the number: the number is written with `release` and read with `acquire`, which guarantees just that and is cheaper than a full order.

If there is only one sender and one receiver, nobody else can take the place, and compare-and-swap is not needed: that is `SpscChannel`.

## Sleeping and being woken

Polling all the time is fastest, but needs a CPU for each thread. Sleeping needs none, but must not miss anything. The danger is the moment between the last look and falling asleep:

```mermaid
%% title: Why a receiver looks once more after it has said that it sleeps
sequenceDiagram
  participant R as Receiver
  participant C as Channel
  participant S as Sender
  R->>C: look: nothing there
  R->>C: note: I sleep
  S->>C: writes a message
  S->>C: somebody asleep? then wake it
  R->>C: look once more
  alt there is something
    R->>C: take back the note, go on
  else nothing
    Note over R: now sleep: every later sender sees the note
  end
```

One writes the note and then looks for messages, the other writes the message and then looks for notes. So at least one of them sees the other. If nobody sleeps, a sender needs no system call at all, which is why a busy channel takes nanoseconds and an idle
one microseconds.

`set_busy_poll()` moves this border: the reactor looks for a while before it sleeps. If the next message comes within this time, nobody has to be woken.

## Shared memory

Each process has an address space of its own, so one cannot see the data of another. Normally the kernel copies: from the sender into the kernel, and from there to the receiver. With **shared memory**, both have the same pages in their address space. What one writes, the other
can read at once.

```mermaid
%% title: The same page of memory, at different addresses
flowchart LR
  subgraph a [Process A]
    a1[address 0x1000<br/>Order, 9.5]
  end
  subgraph b [Process B]
    b1[address 0x7000<br/>Order, 9.5]
  end
  a1 <--> p[(one page<br/>of memory)]
  p <--> b1
```

From this follow its rules:

- **No pointers in messages.** The address of one process means nothing in the other. A `std::string` has a pointer inside, so it does not work either. The compiler checks that a type can be copied byte by byte, but it cannot see a raw pointer in it.
- **The same layout on both sides.** If one program is newer and has another field, the size differs, and `open()` refuses.
- **A crash leaves traces.** If a process dies while it writes, the place stays half written. So everybody who takes a place leaves a number that says who it was. If a place stays occupied, the others look whether its owner still lives, and go on without it.
- **Trust.** Whoever may open the memory may write anything into it, at any time. It is for programs of your own.
- **Waking** needs the kernel. Here it is one byte through a named pipe, because a reactor can wait for that together with its sockets.

## Pipelines

A pipeline divides work into **stages**. Each has its own workers and a channel before it. That is worth it for two reasons:

- **Different speeds.** A step that waits gets 16 workers, one that computes gets one.
- **Several items at once.** While item 1 is being stored, item 2 is being checked.

```mermaid
%% title: Three items in a pipeline with three stages. The second does not wait for the first to be through
sequenceDiagram
  participant A as check
  participant B as price
  participant C as store
  A->>B: item 1
  par
    B->>C: item 1
  and
    A->>B: item 2
  end
  par
    C->>C: item 1
  and
    B->>C: item 2
  and
    A->>B: item 3
  end
```

It costs a channel for each stage, and the way to another thread if the stage is there. For steps of some nanoseconds that is more than the work itself: put them into one stage with `chain()`.

**Order.** With one worker for each stage, items come out in the order in which they went in. With several workers they may overtake each other. If the order counts, use one worker, or give items a number.

**Groups.** When many items wait, a worker takes several at once, which saves much of the cost of the channel. Such a group grows only as long as it takes less than a microsecond, and an item that comes alone never waits for others.

## Time

There are two times, and mixing them up is a common mistake: when something **happened**, and when the program **hears** of it. Over a network, or from a slow sensor, these differ, and values arrive in another order than they were measured.

- To combine values of the same moment, compare the times of the *measurements*: [`stream_align()`](12-signals.md#what-belongs-to-the-same-moment).
- To compute sums per minute, count each value in the minute in which it *happened*. But then, when is a minute complete? The **watermark** is the answer: the latest time seen so far. Once it is past the end of a window, the window is given out. What comes later than that
  opens it again, which gives a second result.
- To measure how long something takes, use a clock that never jumps: `steady_clock`. The time of day (`system_clock`) can be set.

If a program never asks a clock but takes all times from its data, the same data always leads to the same result. That makes errors repeatable: [Replay](12-signals.md#the-same-once-more).

## When something fails

If an answer does not come, there are two possibilities: the question was lost, or the answer. From outside they look the same. So a caller has the choice:

```mermaid
%% title: No answer. Was it done?
flowchart TD
  q{Is it known that it was not done?} -->|"yes: connection_refused"| r[try again]
  q -->|"no: connection_reset, timed_out"| i{Does doing it twice do harm?}
  i -->|"no: read, set to a value"| r
  i -->|"yes: charge, order"| k{Has it a key?}
  k -->|"yes: the other side knows it"| r
  k -->|no| e[tell the user, do not repeat]
```

- **At most once**: never repeat. Something may be missing.
- **At least once**: repeat until there is an answer. Something may happen twice.
- **As if exactly once**: repeat, and the receiver recognizes by a key what it has done already. That is what `IdempotencyFilter` is for, with a store that survives a restart.

Other means against failures: *waiting longer each time* (`RetryAction`), so that a service that is overloaded can recover; *not asking at all for a while* (`CircuitBreaker`); *undoing* what has been done already (`SagaOrchestrator`).

## Words

| | |
| :-- | :-- |
| **awaiter** | what stands behind `co_await`: knows whether something is there, and how to be woken |
| **back-pressure** | a slow receiver makes the sender wait |
| **busy polling** | to look again and again instead of sleeping |
| **event loop, reactor** | a thread that waits for many things at once and goes on with what is ready |
| **frame** | the memory of a coroutine: its variables and where it is |
| **idempotent** | may be done twice without harm |
| **MPMC, SPSC** | many or a single producer and consumer: how many threads may send and receive |
| **p50, p99** | half, or 99 of 100, are faster than that |
| **ring** | a queue in an array whose end is followed by its beginning |
| **stage, worker** | a step of a pipeline, and a coroutine that does its work |
| **watermark** | up to that time everything is thought to have arrived |
| **zero copy** | the receiver reads the bytes where the sender has written them |
