<!-- cpp-all:
struct Session { int user = 0; };
struct Book { double bid = 0; double ask = 0; };
inline Task<Book> load(std::string_view) { co_return Book{}; }
-->
# Memory, containers, codecs

Measure before you use one of these. The general allocator and `std::unordered_map` are good.

## Memory

| | For | Mind |
| :-- | :-- | :-- |
| `Arena` | many objects that end together, like those of a request | destructors do not run; one thread |
| `FixedPoolResource` | equal blocks, taken and given back often | a fixed number; one thread |
| `BufferPool` | the same for any number of threads: each gets the block back that it has returned last | a fixed number |
| `HugeBufferPool` | large buffers with fewer TLB misses (Linux) | falls back to normal pages if none are reserved |

```mermaid
%% title: Which memory?
flowchart TD
  q1{Do all objects end together?} -->|yes| ar[Arena]
  q1 -->|no| q2{All of one size?}
  q2 -->|no| ge[new and delete]
  q2 -->|yes| q3{Several threads?}
  q3 -->|no| fp[FixedPoolResource]
  q3 -->|yes| bp[BufferPool]
```

```cpp
void with_arena() {
  Arena arena;
  for (int request = 0; request < 1000; ++request) {
    auto *numbers = static_cast<int *>(arena.allocate(100 * sizeof(int), alignof(int)));
    numbers[0] = request;
    arena.reset(); // everything at once; the memory stays for the next one
  }
}
```

## Containers

| | |
| :-- | :-- |
| `GenerationPool<T>` | objects by handle; a handle notices when its object is gone |
| `ConcurrentHashMap<K, V>` | for several threads; numbers as keys are read without a lock |
| `IntrusiveList<T>` | the links are in the objects: no allocation |
| `inplace_function<Sig, Size>` | a function that never allocates; what does not fit does not compile |
| `SmartCache<V>` | a cache of fixed size whose readers take no lock |
| `GridBitset`, `TiledBitset`, `SpatialGrid<T>` | what is where on a map |
| `ErasureCoder` | Reed-Solomon: any `m` of `k + m` pieces may be lost |

```cpp
void sessions() {
  GenerationPool<Session> pool(1024);
  auto s = pool.emplace(Session{42});
  if (!s) return; // full
  if (Session *p = pool.resolve(s->handle)) p->user = 43;
  pool.release(s->handle);
  assert(pool.resolve(s->handle) == nullptr);
}

Task<Book> cached(SmartCache<Book> &books, std::string name) {
  if (auto book = books.get(name)) co_return *book; // a copy
  Book book = co_await load(name);
  books.put(name, book, 5'000'000'000); // nanoseconds
  co_return book;
}
```

```mermaid
%% title: A handle of GenerationPool knows the generation of its place, so it cannot reach the next object there
sequenceDiagram
  participant A as Your code
  participant P as GenerationPool
  A->>P: emplace(Session 42)
  P-->>A: handle: place 7, generation 1
  A->>P: release(handle)
  Note over P: place 7 is free, generation 2
  A->>P: emplace(Session 43)
  P-->>A: handle: place 7, generation 2
  A->>P: resolve(the first handle)
  P-->>A: nullptr
```

## Codecs

A codec finds messages in a stream of bytes, `AcceptLoop` does the rest:

```cpp
class Shout : public IConnectionHandler<codec::Line> {
public:
  Step<void> on_connect(int fd, SocketAddr) override {
    fd_ = fd;
    co_return;
  }
  Step<Result<void>> on_frame(codec::Line line) override {
    std::string answer(line.data);
    for (char &c : answer) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    answer += '\n';
    if (!co_await SendAll(fd_, answer.data(), answer.size()))
      co_return unexpected(std::make_error_code(std::errc::broken_pipe));
    co_return Result<void>{};
  }
  Step<void> on_disconnect(std::error_code) override { co_return; }

private:
  int fd_ = -1;
};

Task<void> shout_server() {
  auto factory = [] { return std::make_unique<Shout>(); };
  AcceptLoop<codec::Line, decltype(factory)> loop({
      .addr = *SocketAddr::from_ipv4("0.0.0.0", 9000),
      .factory = factory,
      .codec = [] { return std::make_unique<codec::LineCodec>(); },
  });
  co_await loop.run();
}
```

```mermaid
%% title: AcceptLoop makes a codec and a handler for each connection
flowchart LR
  c([Client]) -->|bytes| al[AcceptLoop]
  al --> co[codec: finds messages]
  co -->|frame| h[your on_frame]
  h -->|SendAll| c
```

After `stop()` nobody new is accepted, and each connection may finish the frame it is working on. One whose client does not take the answer is
closed after `stop_timeout_ms` (5 s), so `run()` always returns.

| | |
| :-- | :-- |
| `LineCodec` | text lines, `\n` or `\r\n` |
| `LengthPrefixedCodec` | 4 bytes of length, then the message, in memory of its own |
| `LengthPrefixedViewCodec` | the same without a copy, for messages that fit into the buffer |

Give the length codecs the largest message you expect: the length comes from the other side.
