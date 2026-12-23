<!-- cpp-all:
struct Order { int id; double price; };
inline Task<void> serve(TcpStream) { co_return; }
inline void use(double) {}
-->
# Network, files, shared memory

All of these are used in coroutines on a reactor. Sockets belong to one thread.

## TCP

```cpp
Task<void> echo(TcpStream s) {
  std::array<std::byte, 4096> buf;
  while (true) {
    auto n = co_await s.read(buf);
    if (!n || *n == 0) co_return; // an error, or the end
    if (!co_await s.write_all(std::span(buf).first(*n))) co_return;
  }
}

Task<void> server(Dispatcher &threads) {
  auto listener = TcpListener::bind(*SocketAddr::from_ipv4("0.0.0.0", 9000));
  if (!listener) co_return;
  while (auto client = co_await listener->accept()) threads.spawn_on(0, echo(std::move(*client)));
}

Task<Result<void>> client() {
  auto s = co_await with_timeout(connect_tcp("example.com", 80), 2s);
  if (!s) co_return unexpected(s.error());
  co_return Result<void>{};
}
```

`read()` gives what is there, `write()` may take less than asked: use `write_all()`. `BufferedReader` reads
lines and pieces of known size. For a protocol of your own see
[`AcceptLoop`](07-buffers-codecs-middleware.md#codecs), which has timeouts and limits.

Host names are resolved in two threads of their own, because the system function blocks.

## UDP

`UdpSocket` sends and receives datagrams, on Linux up to 64 with one system call, and multicast.

`RudpSocket` sends messages over UDP that arrive once each, in order or not as you choose, with congestion
control. It is a protocol of this library: both ends need it. **Nothing is encrypted**, and it does not
find a way through NAT. For anything else use TCP, or a QUIC library.

## Unix sockets

`UnixSocket` is like TCP within a machine, tells who is at the other end (`peer()`), and can hand over open
files (`send_fds()`).

## Files

```cpp
Task<Result<size_t>> head(std::string path) {
  auto file = co_await AsyncFile::open(path, O_RDONLY);
  if (!file) co_return unexpected(file.error());
  std::array<std::byte, 4096> buffer;
  co_return co_await file->read_at(buffer, 0);
}
```

The system has no non-blocking files, so other threads do the work. That costs microseconds per call: read
in large pieces. A plain `read()` is faster if the file is in memory, but the reactor stands still if it is not.

## Shared memory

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

- A receiver that waits is woken in some 40 to 80 µs, because a thread has to be woken. If values follow each
  other closely it takes 3 to 9 µs from one process to the other. `try_recv()` in a loop on a CPU of its
  own is the fastest, some ten nanoseconds.
- Everybody who may open the segment can write anything into it. Do not use it between programs that do not
  trust each other.
- If a process is killed while it writes a value, that place is skipped after a while. See the header.

`shm::SHMBus` finds channels by name.
