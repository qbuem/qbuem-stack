<!-- cpp-all:
struct Order { int id; double price; };
inline Task<void> serve(TcpStream) { co_return; }
inline void use(double) {}
-->
# Network, files, serial lines

All of these are used in coroutines on a reactor. Sockets belong to one thread.

| Partner | Take | Because |
| :-- | :-- | :-- |
| a program of yours on this machine | [shared memory](11-shared-memory.md) | no system call while there is work |
| another program on this machine | `UnixSocket` | you know who it is, and can hand over files |
| another machine | `TcpStream` | everybody speaks it |
| many receivers, and a loss does not matter | `UdpSocket` | one datagram can reach all |
| a device at a serial line | `SerialPort` | |
| a web service | [`FetchClient`](04-http-and-server.md#client) | |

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

```mermaid
%% title: One coroutine accepts, and one serves each connection
sequenceDiagram
  participant L as server()
  participant K as Kernel
  participant E as echo()
  L->>K: co_await accept()
  K-->>L: a client
  L->>E: spawn_on(0, echo(client))
  L->>K: co_await accept(): the next one
  loop until the end
    E->>K: co_await read()
    K-->>E: bytes
    E->>K: co_await write_all()
  end
  Note over E: the socket is closed with the coroutine
```

`read()` gives what is there, `write()` may take less than asked: use `write_all()`. `BufferedReader` reads
lines and pieces of known size. For a protocol of your own see
[`AcceptLoop`](07-buffers-codecs-middleware.md#codecs), which has timeouts and limits.

Host names are resolved in threads of their own, because the system function blocks.

## IPv6

It works everywhere, and next to IPv4. What to know:

| | |
| :-- | :-- |
| a web server | `app.listen(8080, true)` takes IPv6 and IPv4. `app.listen(8080)` takes only IPv4. If the machine has no IPv6 at all, the first gives an error |
| `TcpListener`, `UdpSocket`, `RudpListener` | `SocketAddr::from_ipv6("::", 8080)` |
| links between processes | `Door::listen("tcp:[::1]:7000")`, and `Link::to("tcp:[::1]:7000")` or a name |
| a URL | `http://[2001:db8::1]:8080/` |
| the address of a client | `request.remote_addr()` is `2001:db8::1`, and an IPv4 client of an IPv6 server is `1.2.3.4` |
| the network of one cable | `SocketAddr::from_ipv6("fe80::1%en0", 80)`: with the name of the interface |
| limits for each client | a network of 64 bits counts as one, see [chapter 4](04-http-and-server.md) |

A name often has addresses of both kinds. `connect_tcp()`, and with it `fetch()` and `Link`, takes them in turn. If one refuses, the next is tried at once.
If one does not answer for 250 ms the next is tried as well, and the first connection counts. So a network that says it has IPv6, but
does not get anywhere with it, costs 250 ms.

## UDP

`UdpSocket` sends and receives datagrams, on Linux up to 64 with one system call, and multicast.

`RudpSocket` sends messages over UDP that arrive once each, in order or not as you choose, with congestion
control. It is a protocol of this library: both ends need it. **Nothing is encrypted**, and it does not
find a way through NAT. A listener has at most `RudpConfig::max_connections` at a time. For anything else use TCP, or a QUIC library.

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

```mermaid
%% title: AsyncFile reads at once what is in memory, and lets another thread wait for the disk
flowchart LR
  r([read_at]) --> q{In memory, up to 256 KB?}
  q -->|"yes, about 1 µs"| d([data])
  q -->|no| t[thread that waits for the disk]
  t -->|"5 to 25 µs more"| d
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

Has [a chapter of its own](11-shared-memory.md).
