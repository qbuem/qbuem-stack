<!-- cpp-all:
struct Order { int id; double price; };
inline Task<void> serve(TcpStream) { co_return; }
inline void use(double) {}
struct Sum { std::atomic<double> &sum; Result<void> init() { return {}; } Step<Result<void>> sink(const Order &o) { sum = sum + o.price; return Result<void>{}; } };
-->
# Shared memory

Processes of one machine exchange data through memory that they all have. While there is something to read, no system call is made: a message costs some 10 ns
instead of the microseconds of a socket.

How that is possible, and why messages may have no pointers: [Concepts](14-concepts.md#shared-memory).

**Use it** between programs of your own on one machine that exchange a lot, or must answer quickly, and where one may crash without
taking the others with it. **Do not** between programs that do not trust each other, or between machines: take a
[socket](06-net-io-shm.md).

## Which one?

```mermaid
%% title: Four kinds, by who gets a message
flowchart TD
  q1{Do you need an answer?} -->|yes| call[SHMServer, SHMClient]
  q1 -->|no| q2{Who gets a message?}
  q2 -->|"every receiver"| pub[SHMPublisher, SHMSubscriber]
  q2 -->|"one of them"| q3{Fixed size?}
  q3 -->|yes| ch[SHMChannel]
  q3 -->|"no: text, JSON"| by[SHMSender, SHMReceiver]
```

| | Senders : receivers | If the receiver is slow | From one process to another |
| :-- | :-- | :-- | :-- |
| `shm::SHMChannel` | any : any, each message to one | the sender waits | there and back 0.17 µs with `set_spin()`, 24 µs if both sleep |
| `shm::SHMPublisher` | 1 : up to 64, each message to all | it loses the oldest, and knows how many | 0.05 µs, both polling |
| `shm::SHMSender` | 1 : 1, any length | the sender waits | 0.05 µs, both polling |
| `shm::SHMServer` | many clients : 1 | the client waits | there and back 0.17 to 0.21 µs, both polling; 23 µs if both sleep |

Measured on Linux in a virtual machine on an M1 Pro, with a CPU for each side: see [Performance](../performance.md).

## Messages of fixed size

```mermaid
%% title: One place in the ring. tail and head go round, and each message is written and read where it lies
stateDiagram-v2
  direction LR
  [*] --> Free
  Free --> Writing: a sender moves tail past it
  Writing --> Ready: message is complete
  Ready --> Reading: a receiver moves head past it
  Reading --> Free: the view is destroyed
```

```cpp
Task<void> sender() {
  auto ch = shm::SHMChannel<Order>::create("orders", 1024);
  if (ch) co_await (*ch)->send(Order{1, 9.5});
}

Task<void> receiver() { // in another process
  auto ch = shm::SHMChannel<Order>::open("orders");
  if (!ch) co_return;
  while (auto order = co_await (*ch)->recv()) use((*order)->price); // read where it lies
}
```

For values that can be copied byte by byte (`std::is_trivially_copyable`): no pointers, no `std::string`. Any number
of senders and receivers; each value goes to one receiver.

The receiver does not get a copy but an `SHMView`, which points into the ring. The place becomes free when the view is destroyed, so do not keep
it for long: senders cannot go past it. In the same way `try_send_with()` writes a message where it will lie.

`create()` makes a new channel and replaces one of the same name. If you do not know who starts first, use
`open_or_create()` on both sides.

### Sleeping and waking

```mermaid
%% title: Only a receiver that really sleeps has to be woken
sequenceDiagram
  participant S as Sender
  participant M as Ring
  participant R as Receiver
  S->>M: message 1
  R->>M: looks: it is there
  Note over R: nothing else to do: says that it sleeps
  S->>M: message 2
  S->>R: one byte through a named pipe wakes it
  R->>M: takes message 2
```

- A receiver that sleeps has to be woken. There and back that takes 20 to 100 µs. With `set_busy_poll()` on both
  reactors, or `set_spin()` of the channel, it is below 1 µs, but occupies a CPU on each side.
- A thread without a reactor may use `co_await` in a coroutine as well, but then it blocks while it waits.

<!-- cpp: Dispatcher threads(1); shm::SHMChannel<Order> &channel = **shm::SHMChannel<Order>::open("orders"); -->
```cpp
threads.set_busy_poll(1ms); // the reactor looks for work for so long before it sleeps
channel.set_spin(10us);     // or only this channel, and nothing else runs meanwhile
```

### What to know

- Everybody who may open the segment can write anything into it. Do not use it between programs that do not
  trust each other.
- A process may be killed at any moment. What it was writing or reading is lost, and the others go on: after some
  10 ms if they keep asking, after a second if they sleep. This needs processes that can see each other. Between
  containers with process numbers of their own (no `--pid`), the channel stops at that place.
- On Linux the memory is reserved by `create()`, which fails if there is not enough. Containers have 64 MiB of it
  unless you say `--shm-size`.

## One tells all

```mermaid
%% title: SHMPublisher: the ring is written once, each subscriber reads at its own pace
flowchart LR
  p([Publisher]) -->|publish| ring[(ring)]
  ring --> a([Subscriber A<br/>keeps up])
  ring --> b([Subscriber B<br/>keeps up])
  ring -.->|"lost() = 12"| c([Subscriber C<br/>too slow])
```

If **every** receiver shall get **every** value, there is one publisher and any number of subscribers, up to 64:

```cpp
void prices(std::span<const Order> orders) {
  auto out = shm::SHMPublisher<Order>::create("prices", 4096);
  if (!out) return;
  for (const Order &o : orders) (*out)->publish(o); // never waits
}

Task<void> watcher() { // in other processes
  auto in = shm::SHMSubscriber<Order>::open("prices");
  if (!in) co_return;
  while (auto order = co_await (*in)->recv()) use(order->price); // a copy
  std::cout << (*in)->lost() << " were too fast\n";
}
```

A subscriber that is more than the capacity behind misses values and is told how many; `try_recv_latest()` skips to
the newest on purpose. If the publisher starts again it goes on in the same memory, and the subscribers stay. Where
nothing may be lost, give each receiver an `SHMChannel` of its own: then the sender waits.

| | `SHMChannel` | `SHMPublisher`, `SHMSubscriber` |
| :-- | :-- | :-- |
| a value goes to | one receiver | all |
| a slow receiver | makes the sender wait | loses the oldest |
| large values | read where they lie, not copied | copied twice: 8 KB take about 1.8 µs |

## Messages of any length

Text, JSON or anything else without a fixed size goes from one sender to one receiver:

```cpp
Task<void> log_out(std::string line) {
  auto out = shm::SHMSender::create("log", 1 << 20); // bytes; one message can have almost half of it
  if (!out) co_return;
  co_await (*out)->send(line); // waits while there is no room
  if (auto room = (*out)->prepare(64)) { // or write it where it will lie
    (*room)[0] = std::byte{'x'};
    (*out)->commit(1);
  }
}

Task<void> log_in() { // in another process
  auto in = shm::SHMReceiver::open("log");
  if (!in) co_return;
  while (auto msg = co_await (*in)->recv()) std::cout << msg->text() << '\n'; // not copied
}
```

Let go of a message before you receive the next one. Each side may be killed and started again, and goes on where the
one before it was; a message that was being read then comes once more.

## Question and answer

To ask another process and get its answer:

```cpp
Task<void> prices() {
  auto server = shm::SHMServer::create("prices");
  if (!server) co_return;
  co_await (*server)->serve([](std::string_view symbol) -> Result<Order> { // or a Task, to wait for something
    if (symbol != "QBM") return std::unexpected(std::make_error_code(std::errc::invalid_argument));
    return Order{1, 9.5};
  });
}

Task<void> ask() { // in any number of other processes, and as many at the same time as you like
  auto client = shm::SHMClient::open("prices");
  if (!client) co_return;
  Result<Order> order = co_await (*client)->call<Order>("QBM"); // a value
  auto text = co_await (*client)->call("QBM");                  // or bytes, read where they lie
  if (order && text) std::cout << order->price << ' ' << text->size() << '\n';
}
```

```mermaid
%% title: A call, and what happens if the server is killed
sequenceDiagram
  participant C as Client
  participant M as Shared memory
  participant S as Server
  C->>M: request
  M->>S: takes it
  alt normally
    S->>M: answer, or the error of the handler
    M-->>C: Result
  else killed while it worked on it
    Note over M: noticed after a second at most
    M-->>C: connection_reset: it may have been done
  else no server there
    M-->>C: connection_refused: it was not done
  end
```

```mermaid
%% title: The state of a call in shared memory. Who changes it decides who may go on, so no call is done twice
stateDiagram-v2
  [*] --> Free
  Free --> Requested: client writes the request
  Requested --> Running: server takes it
  Running --> Done: server has answered
  Done --> Requested: next call
  Requested --> Free: client gives up
  Running --> Abandoned: client gives up
  Abandoned --> Free: server is ready
```

An error of the handler is the error of the client. A call is done once at most: `connection_refused` says that it was
not done, and `connection_reset` that the server ended while it worked on it. If a server is killed, the next one goes on
with what had not been begun, and the clients stay. `with_timeout()` works as everywhere. A request can have 1008 bytes and
an answer 4064, unless `create()` is told otherwise, and 64 calls can be on their way.

## In a pipeline

```mermaid
%% title: Two programs, one pipeline
flowchart LR
  subgraph a [Process A]
    s1([source]) --> f1[parse]
    f1 --> out[SHMSink]
  end
  subgraph b [Process B]
    in[SHMSource] --> f2[check]
    f2 --> o([sink])
  end
  out --> ring[(orders.raw)]
  ring --> in
```

```cpp
auto process_b(std::atomic<double> &sum) {
  return PipelineBuilder<Order>{}
      .with_source(shm::SHMSource<Order>("orders.raw"))
      .add<Order>([](Order o) -> Result<Order> {
        if (o.price <= 0) return no_result(); // the item ends here
        return o;
      })
      .with_sink(Sum{sum}) // a class of yours
      .build();
}
```

As parts of a pipeline: `SHMSource`, `SHMSink`, `SHMBroadcastSource`, `SHMBroadcastSink`, and `SHMBytesSource`,
`SHMBytesSink` for a `std::string`. `shm::SHMBus` finds
channels by name.

For pictures there is [`video::SharedOutput`](10-video.md#to-another-process), which passes them on without a copy.

## If something goes wrong

| You see | Reason |
| :-- | :-- |
| `no_such_file_or_directory` from `open()` | nobody has made it yet: `open_or_create()`, or try again |
| `invalid_argument` from `open()` | the other program was built with another layout of the message, or another version of the library |
| `address_in_use` from `SHMServer::create()` | there is a server of that name which still runs |
| `resource_unavailable_try_again` from a call | as many calls as `SHMCallOptions::calls` are on their way |
| `create()` fails in a container | not enough shared memory: `--shm-size` |
| memory is left after all have ended | that is on purpose, so that programs can come back. `unlink()` removes it |

Programs to read: [`06-ipc-messaging`](https://github.com/qbuem/qbuem-stack/tree/main/examples/06-ipc-messaging) has all four kinds, and
[`fusion_station`](https://github.com/qbuem/qbuem-stack/tree/main/examples/11-advanced-apps/fusion_station) a whole system.
