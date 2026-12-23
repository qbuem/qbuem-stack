# udp_unix_socket

Datagrams with `UdpSocket`, and streams between processes of one machine with `UnixSocket`.
Both ends run in the same program, in one thread.

```bash
cmake -B build -DCMAKE_BUILD_TYPE=Release -DQBUEM_BUILD_EXAMPLES=ON
cmake --build build --target udp_unix_socket_example
```

| Call | What it does |
|------|--------------|
| `UdpSocket::bind(address)` | Open a socket. Port 0: any free one, see `local_address()` |
| `co_await s.send_to(bytes, address)` | Send one datagram |
| `co_await s.recv_from(buffer)` | Its size, who sent it, and whether the buffer was too small |
| `UnixSocket::bind(path)` | Listen. Replaces a socket file that nobody listens to, never anything else |
| `co_await UnixSocket::connect(path)`, `accept()` | Both ends of a connection |
| `co_await s.read(buffer)`, `write(bytes)` | Like TCP: any part of the bytes, no messages |
| `co_await s.send_fds(fds, bytes)`, `recv_fds(fds, buffer)` | Pass open files to the other process |
| `s.peer()` | User, group and process at the other end, from the kernel |

UDP loses, repeats and reorders datagrams. If that matters see `RudpSocket` in
[udp_advanced](../udp_advanced/). For the shortest way between two processes see
[shm_channel](../../06-ipc-messaging/shm_channel/).
