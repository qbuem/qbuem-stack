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

Up to 256 KB that the system has in memory are read at once, in about a microsecond. For everything else, and
for writing, another thread waits for the disk, which costs 5 to 25 µs more: read and write in large pieces.

## Serial lines

Sensors, GPS receivers and microcontrollers. No thread is needed for a line, it is waited for like a socket:

```cpp
Task<Result<void>> listen_to(std::string path) { // /dev/ttyUSB0, on macOS /dev/cu.usbserial-110
  auto port = SerialPort::open(path, {.baud = 115200});
  if (!port) co_return unexpected(port.error());
  std::array<std::byte, 256> buffer;
  for (;;) {
    const auto n = co_await port->read(buffer); // what is there: a part of a line, or several
    if (!n || *n == 0) co_return n ? Result<void>{} : unexpected(n.error()); // it was pulled out
  }
}
```

It was tested with the terminals of macOS and Linux that stand for a line, not with a real one yet.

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

- A receiver that sleeps has to be woken. There and back that takes 20 to 100 µs. With `set_busy_poll()` on both
  reactors, or `set_spin()` of the channel, it is below 1 µs, but occupies a CPU on each side.
- Everybody who may open the segment can write anything into it. Do not use it between programs that do not
  trust each other.
- A process may be killed at any moment. What it was writing or reading is lost, and the others go on: after some
  10 ms if they keep asking, after a second if they sleep. This needs processes that can see each other. Between
  containers with process numbers of their own (no `--pid`), the channel stops at that place.
- On Linux the memory is reserved by `create()`, which fails if there is not enough. Containers have 64 MiB of it
  unless you say `--shm-size`.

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

An error of the handler is the error of the client. A call is done once at most: `connection_refused` says that it was
not done, and `connection_reset` that the server ended while it worked on it. If a server is killed, the next one goes on
with what had not been begun, and the clients stay. `with_timeout()` works as everywhere. A request can have 1008 bytes and
an answer 4064, unless `create()` is told otherwise, and 64 calls can be on their way.

As parts of a pipeline: `SHMSource`, `SHMSink`, `SHMBroadcastSource`, `SHMBroadcastSink`, and `SHMBytesSource`,
`SHMBytesSink` for a `std::string`. `shm::SHMBus` finds
channels by name.
