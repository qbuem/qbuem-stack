# The bytes between modules

[Modules in other processes](guide/22-links.md) says how to use them. This page says what goes over the wire, why it is that way, and what it costs. You need it if you want to judge the format or find an error, not to write a program.

## One rule

> The members in the order in which they are written, each aligned to its own size, little endian.

That is how the compilers of all supported systems lay out a struct. So a struct with nothing but numbers in it **is** its message, and nothing has to be converted.

| Kind | Bytes | |
| :-- | --: | :-- |
| integers, `float`, `double`, `enum` | 1, 2, 4, 8 | |
| `bool` | 1 | becomes 0 or 1 when it is read: any other value in a `bool` is undefined behaviour |
| `char` | 1 | a letter and not a number, because it has a sign on macOS and none on ARM Linux |
| structs, `std::array` | what is in them | |
| `std::string`, `std::vector` | 8 | position and count, 4 bytes each. The content comes after the struct |
| `std::optional` | 8 | a list with one item or none |
| `Blob` | 8 | below 16 KB like a list of bytes. A larger one goes [another way](#blobs), and its number is here |

`Reserve{.order = 42, .item = 7, .quantity = 4}`:

```text
 0  2a 00 00 00 00 00 00 00   order
 8  07 00 00 00               item
12  04 00 00 00               quantity
```

Gaps between members are sent as zeros. Otherwise they would carry away what was in this memory before.

There is no schema file, no macro and no generator. The compiler itself is asked for the names of the members. Not supported: big endian, 32 bits, `long double`, `std::map`, `std::variant`, more than 64 members in a struct.

## Once for each connection

A struct does not say in each message what it is made of. Both sides tell that once, when a module is opened: names, kinds and sizes of the members. Positions are not sent, because they follow from the rule.

```mermaid
%% title: Decided once, and not for each message
flowchart TD
  h[What the sender's struct<br/>is made of] --> s{The same<br/>as mine?}
  s -->|yes| c[Copy it as a whole]
  s -->|no| f{Does everything fit<br/>into my members?}
  f -->|yes| t[Make a table: which<br/>bytes go where]
  f -->|no| r[Refuse, and say why]
```

Members are found by their name, so their order does not matter. What the sender does not have keeps its default. What is refused, and in which order to update programs: [Two versions at the same time](guide/22-links.md#two-versions-at-the-same-time).

## Frames

Shared memory and sockets have the same frames. The head has 16 bytes:

| At | Bytes | |
| --: | --: | :-- |
| 0 | 4 | bytes that follow |
| 4 | 2 | number of the module and of the message, agreed on when it was opened |
| 6 | 1 | `Tell`, `Ask`, `Answer`, `Failed`, `Credit`, `Ping`, `Open`, `Opened`, `Gone` |
| 7 | 1 | priority, and whether there are blobs |
| 8 | 4 | number of the question |
| 12 | 4 | of a question the time that is left in µs; of `Failed` the error; of `Credit` how many |

- **Time that is left, not a time of day:** the clocks of two machines differ.
- **Errors have numbers of our own:** `timed_out` is 60 on macOS and 110 on Linux. An error of a category of your own arrives as `io_error`.
- **Through a socket** byte 6 has both the kind and the priority, and byte 7 is a CRC-8 of the other 15. TCP lets a wrong bit through now and then. One in the length would make the connection wait for bytes that nobody sends, and one in the number of the question would give the answer to somebody else. If the check is wrong the connection ends, and the link makes a new one. It finds every single wrong bit, and costs 14 ns for writing and reading together (M1 Pro).
- A connection begins with 56 bytes from each side: a fixed number, the version of the protocol, the limits, and a check of all that.

## Not more than fits

```mermaid
%% title: Only as much is sent as the other side has room for
sequenceDiagram
  participant A as Orders
  participant B as Stock
  B->>A: Opened, room for 256
  A->>B: 256 messages
  Note over A: room for 0
  A->>A: tell: no_buffer_space, at once
  B->>A: Credit: 128 are done
  Note over A: room for 128
```

So nothing piles up in the buffers of the system where nobody sees it, and the sender knows at once that the other side is slow.

## The ways

| | `shm:` | `unix:`, `tcp:` |
| :-- | :-- | :-- |
| frames | a ring in shared memory for each direction | a socket |
| that the other one was killed | a Unix socket beside it closes | the socket closes |
| that its machine is gone | | no sign of life for `dead_after`: `Ping` |

A question is sent by the thread that asks, under a short lock. No other thread has to wake up for it. Events that are sent on the thread of the link are collected while it has something to do, and go together.

### Blobs

- **Shared memory:** the block itself is handed to the other process, as an open file over the Unix socket, once for each block. After that a message only says which block it is and how large. How long it is in use is counted through a pipe: if the other process is killed the system closes the pipe, and everything comes back.
- **Sockets:** there is a second connection for them, and each goes there in pieces of 128 KB, after 8 bytes with its size and a check of that. A message waits until its blobs are there. Those without blobs do not wait.

## What is checked

Nothing that arrives is trusted. Sizes, positions and counts are checked before they are used, also those of the description of the structs. All lists together must not take more bytes than the message has: otherwise a small message in which many lists point to the same bytes could fill the memory.

Damaged messages, descriptions and frames are part of the tests, which run with AddressSanitizer, UndefinedBehaviorSanitizer and ThreadSanitizer. `fuzz/fuzz_msg_wire.cpp` looks for others.

**What a message says is not checked**: a wrong bit that TCP lets through in a text is a wrong text. If that must not be, for example over radio, put a checksum into the message, or go through a tunnel such as WireGuard, which throws away everything that has been changed.

This protects against errors and damaged data. It does **not** replace encryption or a login, and there is neither.

## What it costs

[Performance](performance.md#messages-between-modules) has the numbers, also for Cap'n Proto, FlatBuffers and JSON, and where they are better. In short:

- Numbers cost next to nothing. With texts and lists, reading costs more: a `std::string` and a `std::vector` have to be filled.
- Cap'n Proto and FlatBuffers can look at **one member** of a large message without reading the rest. This format always gives you the whole struct. For large data that you only look at, take a `Blob`: it is not read at all.
- They have other languages, and files that describe the messages. This is only for C++ programs with this library.
- Two goals of the design were missed. A question over TCP was to cost at most 1 µs more than the bare socket: it costs about 2 to 3. Through shared memory it was to cost as much as `SHMClient`: it costs about 1 µs more.
