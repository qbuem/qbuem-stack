# Before you go live

## What the server does by itself

| | Default | Change it |
| :-- | :-- | :-- |
| Body of a request | 1 MiB, then 413. No limit for `App::stream()` | `set_max_body_size()` |
| Header | 8 KiB and 64 lines, then 431 | fixed |
| Time for a request, from its first byte | 10 s, then 408 | `set_timeouts()` |
| Connection without a request, also if it sends HTTP/2 Pings | 30 s | `set_timeouts()` |
| Files whose name begins with a dot, except `/.well-known/` | not found by `serve_static()` | `serve_file()` |
| Client that takes no byte of the response | 10 s | `set_timeouts()` |
| Streams of an HTTP/2 connection | 128 | fixed |
| Connections | **no limit** | `set_max_connections()`, then 503 |
| WebSocket: message, waiting output | 16 MiB, 8 MiB | `WsServerConfig` |
| WebSocket: Ping, answer to it | after 30 s of silence, within 10 s | `WsServerConfig` |
| gRPC message | 4 MiB | `grpc::Limits` |
| End, after SIGTERM or `stop()` | up to 5 s for running requests | `stop(ms)` |

## List

- [ ] A **proxy with TLS** is in front. The servers here have none.
- [ ] `set_max_connections()` is set, and `ulimit -n` is well above it.
- [ ] A handler for exceptions that nobody catches is set: `set_unhandled_exception_handler()`. Without one they go to stderr.
- [ ] `OffloadPool::set_most_waiting()` is set if requests end up in the pool. See [when things go wrong](guide/24-failures.md).
- [ ] `trusted_proxies` of `rate_limit()` and `quota()` is the number of your proxies. Left at 0, all clients share
      one limit.
- [ ] The timeout for idle connections is longer here than in the proxy. Otherwise a request can meet a connection
      that is just being closed.
- [ ] The orchestrator asks `readiness_endpoint()`, and waits longer than `stop()` before it kills.
- [ ] `metrics_endpoint()` and `health_check_detailed()` cannot be reached from outside.
- [ ] Nothing blocks a reactor: files, databases without an asynchronous driver, `password_hash()`. Use `OffloadPool`.
- [ ] If `set_busy_poll()` is used: every such thread has a CPU of its own, also within the limits of the container.
- [ ] WebSockets check `Origin` if they rely on cookies.
- [ ] `FetchClient` gets no address that a user has typed in, or the network keeps it away from what is inside. It connects to
      whatever it is told, also to `localhost` and to the address with the secrets of a cloud machine (169.254.169.254).
- [ ] If blobs go to other processes: the limits of the pools, `BlobPool::for_copies().set_limits()` included, fit the memory and `ulimit -n`.
- [ ] On Linux with systemd: servers that use shared memory run as a system user, or `RemoveIPC=no` is set in `logind.conf`, or lingering is on
      (`loginctl enable-linger`). Otherwise systemd deletes the names in `/dev/shm` when the user logs out. Who is connected notices nothing, but programs that start later find
      no `SHMChannel` any more. Doors (`shm:NAME`) put their name there again by themselves.
- [ ] `tcp:` links are only in a network of your own: there is no login and no encryption.
- [ ] `RudpConfig::max_connections` fits the memory: about 10 KB for each, and one client can take all of them.
- [ ] A folder given to `serve_static()` has no symbolic links to somewhere else: they are followed.
- [ ] Tokens: issuer, audience and expiry are demanded. Secrets are not in the code.
- [ ] The build type is `Release`, the version of the library is fixed.
- [ ] Your own tests have run with ASan, UBSan and TSan (`-fsanitize=address,undefined`, `-fsanitize=thread`),
      and with the load that you expect, for hours.

## Things to know

- **One slow handler delays all connections of its thread.** Watch the latency, not only the load.
- Limits, quotas, caches and WebSocket rooms live in one process, the last even in one thread. Several servers know
  nothing of each other.
- macOS holds at most 128 connections that are not accepted yet, and resets the others. Linux: `net.core.somaxconn`.
- io_uring is often forbidden in containers. The library then uses epoll; the log at the start does not tell, but
  `Reactor::name()` does.
- What has been tested: every change runs the tests with GCC 13 and 14, Clang 18 and Apple clang, on x86-64 and
  arm64, with ASan, UBSan, leak detection and TSan, h2spec, `curl` and `h2load`, and a short round of fuzzing. By hand,
  not with every change: every allocation of the tests was made to fail once; all test programs but the one for want of memory ran while their threads were stopped at any
  place, some 400 000 times in all (`tool/stop_anywhere.sh`); files, shared memory and disks were made to run out, links and HTTP went over a network that breaks off, falls silent and changes bits, and the clock was set back and ahead. An earlier state of 4.2.0 worked for 9 hours while
  clients and helpers were killed, and for 9 more without that, on one Mac. What has **not**: days or months without a pause, use in production, a security audit from outside, machines with more than one socket, BSD.
