# Modules in other processes

[Modules](17-modules.md) know only each other's address. So a module can move to another process or another machine, and nobody who uses it has to change. This chapter shows how, and what is different then: things break, versions differ, and data has to travel.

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

## A door and a link

The process that has the module opens a **door** and says which of its modules others may use:

<!-- cpp: Dispatcher dispatcher; Stock stock; Inbox<stock::Api> inbox(1024); dispatcher.spawn(inbox.serve(stock)); -->
```cpp
// or "tcp:0.0.0.0:7000", "unix:/run/shop.sock"
auto door = Door::listen("shm:shop");
// address_in_use: somebody has that door already
if (!door) return;
// as many modules as you like, each with a name
door->open("stock", inbox.address());
dispatcher.spawn(door->serve());
```

Any other process makes a **link** to it and gets addresses:

<!-- cpp: Dispatcher dispatcher; -->
```cpp
// or "tcp:stock.internal:7000"
auto link = Link::to("shm:shop");
if (!link) co_return;
Address<stock::Api> stock = link->address<stock::Api>("stock");
// connects, and again whenever the connection is lost
dispatcher.spawn(link->run());

// if you want to wait for it. You need not
(void)co_await link->ready(5s);
auto left = co_await stock.ask(stock::Reserve{.order = 1, .item = 7}, 300ms);
```

```mermaid
%% title: Only main() knows where a module is
flowchart LR
  subgraph a [Process: web]
    h[Handler] -->|ask| ad[Address]
    ad --- l[Link]
  end
  l <-->|shm, unix or tcp| d
  subgraph b [Process: stock]
    d[Door] --> i[(inbox)]
    i --> s[Stock]
  end
```

`stock` is an `Address` like any other. If `main()` takes `inbox.address()` instead, everything is in one process: [One shop, three shapes](21-shapes.md) does exactly that.

| Where | For | A question and its answer, p50 |
| :-- | :-- | --: |
| the same process, same thread | a monolith | 0.3 µs |
| the same process, another thread | a monolith on several cores | 3.3 µs |
| `unix:PATH` | processes of one machine, small messages | 6 µs |
| `shm:NAME` | processes of one machine, many messages or large data | 9.5 µs |
| `tcp:HOST:PORT` | several machines | 25 µs without a network between |

On an M1 Pro, both processes asleep before each question. Most of it is waking them. More: [Performance](../performance.md#messages-between-modules).

`shm:` and `unix:` are only for processes of the same user. The doors can be opened and the links made in any order. A link does its work on the thread of `run()`; if several threads ask very much, give each a link of its own.

## When something breaks

| What happens | Who waits for an answer | Who sends something new |
| :-- | :-- | :-- |
| the other process is killed | `connection_reset`, at once | `not_connected` until it is back |
| its machine loses its power, the cable is cut | `connection_reset` after `dead_after`, 5 s; or its own time limit | the same |
| the module has ended, the process goes on | gets its answer | `not_connected` |
| the module is slow | waits | `no_buffer_space` when `window` messages, 256, are under way |

- **Nothing is kept and nothing is sent again.** After `not_connected` and `no_buffer_space` it is certain that nothing was done: `surely_not_done(error)`. After `connection_reset` and `timed_out` nobody knows, so ask again only for what may be done twice, such as "reserve for order 17". [`retry()`](24-failures.md#somebody-does-not-answer) does that.
- The link connects again by itself, with pauses that grow from 10 ms to 1 s.
- An event with `tell` can get lost with the connection, without anybody noticing. If that must not be, make it a question with `using Answer = void;` and send it until there is an answer. The shop does that with its mails.
- To be sure that something is done although *you* may be killed, write it into your database first: [the outbox](16-architecture.md#stored-but-not-told).

## Two versions at the same time

During an update an old and a new program talk to each other. When a module is opened, both sides tell what their structs are made of, and compare:

| What was changed | Result |
| :-- | :-- |
| a member was added | works. If the sender does not have it, it keeps the default in your struct |
| a member was removed, or the order changed | works |
| `int32_t` to `int64_t`, `float` to `double` | works if the *receiver* has the wider one, otherwise the module is refused |
| a message was added | works. Sending it to one who does not know it: `not_supported` |
| a member got another name | like removed and added: **its value is lost**. Do not do that |
| a member means something else now | nobody can notice. **Give it a new name** |

If something does not fit, it is refused when the module is opened, and not with the first message. `on_change` tells what it was:

```cpp
auto link = Link::to("tcp:stock.internal:7000", {.on_change = [](LinkChange change, std::string_view text) {
  // stock::Reserve.order: int64 does not fit into int32
  if (change == LinkChange::Refused) std::cerr << text << '\n';
  // stock::Reserve.color: the sender does not have it
  if (change == LinkChange::Different) std::clog << text << '\n';
}});
```

`.strict = true` refuses any difference. That is good for tests, and wrong for updates without a pause.

To make a number wider, update first **who receives it**: for a question the module, for an answer those who ask.

## Large data

Pictures, tensors and files go into a `Blob`. It is a member like any other:

<!-- cpp-top: struct Camera { void read_into(std::span<std::byte>); }; void show(std::span<const std::byte>); -->
```cpp
namespace view {
struct Picture { int64_t id; int32_t width, height; Blob pixels; };
using Api = Protocol<Picture>;
}

// so many bytes at the most
BlobPool pool(256 << 20);

void take_one(Camera &camera, const Address<view::Api> &viewer, int64_t id) {
  auto pixels = pool.make(1920 * 1080 * 4, [&](std::span<std::byte> to) { camera.read_into(to); });
  // the viewer still has all the others: leave this one out
  if (!pixels) return;
  (void)viewer.tell(view::Picture{id, 1920, 1080, std::move(*pixels)});
}

struct Viewer {
  // keep p.pixels as long as you need them
  void on(view::Picture &p) { show(p.pixels.bytes()); }
};
```

| The module is | What happens to the bytes | Copies |
| :-- | :-- | --: |
| in this process | nothing | 0 |
| behind `shm:` | the other process sees the same memory, if they are from a `BlobPool` | 0 |
| | otherwise they are copied into such memory first | 1 |
| behind `tcp:` or `unix:` | they have a connection of their own | |

- **The memory comes back** when the last copy of the `Blob` is gone, also if the other process is killed. It has no name in the system, so nothing is left behind.
- **Small messages do not wait** for large ones. While 64 MB blobs went through TCP without a pause, a question took 0.12 ms (p50) and 0.22 ms (p99) on an M1 Pro.
- A message is handed over when all of its blobs are there. So over `tcp:` and `unix:` a message with a large blob can arrive after small ones that were sent later. All others keep their order.
- 8 MB through shared memory took 0.14 ms, of which 0.13 ms are for writing them. Through a Unix socket it was 0.8 ms, through TCP on one machine 1.3 ms.
- **A container has 64 MB of shared memory** if you say nothing more (`docker run --shm-size`, `shm_size:` in a compose file), and containers share it only with `--ipc`. If there is none left, `make()` gives `no_buffer_space`.
- Each piece of a pool needs a file descriptor as long as the pool has it. So there is a limit for them, too: half of `ulimit -n`, at most 1024, or what you say: `BlobPool(bytes, pieces)`.
  For thousands of small things take a `std::vector<uint8_t>` in the message. Who receives a blob needs no file for it.
- **A pool keeps what it once needed**, up to its limits, because making memory takes longer than using it again. After a rush `pool.trim()` gives back to the system what nobody uses, and
  the other processes let go of it within a second. Blobs that are in no pool are copied into `BlobPool::for_copies()`, which has the same functions.
- Over sockets, `max_blobs` limits what may be on its way or in use, 256 MB if you say nothing.

### Memory that you have already

A `Blob` is a pointer with a size and a shared owner. So it can point to what is there, without a copy:

<!-- cpp-top: struct Frame { std::vector<uint8_t> pixels; }; void give_back_to_driver(const void *); -->
```cpp
Blob of_a_frame(std::shared_ptr<const Frame> frame) {
  const auto bytes = std::as_bytes(std::span(frame->pixels));
  return Blob::part_of(std::move(frame), bytes);
}

// a plain pointer, for example from a driver: say what has to be done at the end
Blob of_a_driver(const std::byte *data, size_t size) {
  std::shared_ptr<const void> owner(data, [](const void *p) { give_back_to_driver(p); });
  return Blob::part_of(std::move(owner), {data, size});
}
```

- **Who has it last lets it go**, on whatever thread that is. If a driver wants its memory back on a certain thread, send it there.
- **Do not change the bytes after that.** Others may be reading them, also on other threads. A `Blob` gives only `const` bytes, but it cannot stop you from writing through a pointer that you have kept.
- To another process such bytes are copied once. If that may come later, let the camera write into a `BlobPool` from the beginning.

## What can be in a message

Numbers, `bool`, `char`, `enum class`, `std::string`, `std::vector`, `std::array`, `std::optional`, `Blob`, and plain structs of them: no constructors, no private members, no base classes, at most 64 members. For anything else the compiler says what is wrong. Within *one* process a message may be any type.

Local structs and those in unnamed namespaces need a name that is the same everywhere: `static constexpr std::string_view kName = "shop::Order";`.

How it looks in bytes: [The bytes between modules](../message-format.md).

## Who may connect

- A wrong bit that TCP has let through can change a text or a number in a message, as with HTTP: [what is checked](../message-format.md#what-is-checked).
- **`tcp:` has no encryption and no login.** Whoever reaches the port can send, and whoever sees the network can read. Use it only in a network of your own, or inside of a tunnel such as WireGuard, never on the internet. `tcp::7000` listens on this machine only; for others you have to say `tcp:0.0.0.0:7000`.
- What arrives is checked: sizes, positions, counts, versions. Damaged bytes end the connection. Nobody can make this process read or write where it should not, and `max_message`, `window` and `max_blobs` limit what one connection can make it keep.
- The sender chooses the priority of a message, and `High` goes before everything else, whatever waits. A client that never stops sending with `High` leaves the others without an answer. With the same priority all have their turn.
- `shm:` and `unix:` belong to your user, and other users cannot open them. With `shm:` both sides write into the same memory: a program of yours that is broken on purpose could still stop the other one.

## Is it for you?

| You need | Take |
| :-- | :-- |
| modules of your own programs that talk to each other | this |
| the last microsecond between two processes, without questions and versions | [`SHMSender`, `SHMChannel`](11-shared-memory.md) |
| programs in other languages | [HTTP with JSON, or gRPC](04-http-and-server.md) |
| messages that survive a power failure, many services that listen | [a message broker](16-architecture.md#the-message-bus) |
| somebody who finds out where services are, or moves them | [an orchestrator](20-orchestration.md). This library takes the address that you give it |
