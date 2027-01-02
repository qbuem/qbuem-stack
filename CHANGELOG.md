# Changelog

All notable changes to **qbuem-stack** are documented here. Only released,
git-tagged versions are listed. The format follows
[Keep a Changelog](https://keepachangelog.com/), and the project adheres to
[Semantic Versioning](https://semver.org/) (`MAJOR.MINOR.PATCH`).

The 1.0.0 release is the first public stable baseline; everything before it was
pre-release internal iteration and is not tracked here.

---

## [4.4.0] — Many things, so many at once, and pictures that do not stop

Nothing has to be changed in programs, but compile them again, also with the shared library: much of this is in the headers.
One thing behaves differently: a full `video::SharedOutput` drops the oldest picture that waits, and no longer the new one.

- **New: `for_all()` and `try_all()`**, the same for many items, one after the other or so many at once: `co_await for_all(ids, load, {.at_once = 4})`. The results have the order of the items.
  `for_all()` ends with the first error, `try_all()` gives a `Result` for each. See [the guide](docs/guide/02-core-and-async.md#the-same-for-many-items-so-many-at-once).
- **New: `video::modes()`** lists the sizes, pixels and rates of a camera without switching it on, on macOS and Linux. `Mode::options()` opens one of them, and `Source::fps()` says what a source is set to.
- **New: `video::open_always()`** for programs that run for a long time: it opens a camera again when it fails, and gives black pictures, or the last one, until then. They are marked with `Frame::standby`.
  `with_standby()` and `reconnecting()` are its parts. Files can be played so many times, or for ever. See [the guide](docs/guide/10-video.md).
- **Fixed: a `Task` that you keep yourself may be destroyed after its `Dispatcher`**, whatever it waits for. 4.3.0 said so, but it was true only for coroutines that were spawned, or awaited by one that was.
  If you had begun it with `start()` or `resume()`, and it slept, waited for a socket, or had a time limit, its end was a use of freed memory.
  A task that is begun so and has to wait takes 3.3 ns more (M1 Pro: 48.2 instead of 44.9 ns with the wait). For all others nothing changes: the median of 27 measured values is the same.
- **Fixed: a `Task` that was begun with `start()` and then detached was never freed**, and an exception in it was lost without a word.
- **Fixed**: a program that links `qbuem-stack::task` alone and calls `Task::detach()` could not be linked. Since 4.3.0.
- **Fixed**: on macOS a rate that the camera does not have was ignored. Now it takes the nearest, as `Options` say.

## [4.3.0] — Who lives how long

Nothing has to be changed in programs, but compile them again, also with the shared library: much of this is in the headers.

- **Fixed: a dispatcher may be destroyed before what runs on it.** It was a use of freed memory, mostly a crash at the end of a program, if a pipeline, an inbox, a link, a channel, a server, a connection or
  a pool was declared before its `Dispatcher` and so destroyed after it. Now the dispatcher stops the pipelines, graphs and actions that were started on it, and their workers end. Whatever else
  still waits does not go on, and waking, closing or destroying it does no harm. This holds for `App` as well.
- [A chapter of the guide](docs/guide/25-lifetimes.md) says for all parts who owns what, in which order to declare and to end, and what may not be kept.
- `Dispatcher::stop_at_end()` does the same for coroutines of your own, and `Reactor::end()` is what a reactor does when there will be no loop any more.
- `TaskGroup` takes 2 to 5 ns more per task (M1), as detached coroutines are counted now. The median of 126 values that are measured did not change.

## [4.2.1] — Unix sockets, and faster questions between processes

Nothing has to be changed in programs, but compile them again, also with the shared library: much of this is in the headers.

- **Fixed**: on macOS a peer that sent 254 files at once over a Unix socket left one of them open in the receiving process, each time: `UnixSocket::recv_fds()` reported
  `too_many_files_open`, but the system had already opened one that did not fit. There is room for all that a system can send now, as `Blob` had before.
- **Fixed**: on Linux a read from a Unix socket could wait although there was something, if the other side had sent file descriptors in between: the system ends a read there, and that was taken for
  the end of what there is. `TcpStream` and `UnixSocket`, since 3.0.0. The links of this library send none after their greeting, so they are as fast as before (`TcpStream::expect_no_files()`).
- **`ask()` takes no memory from the system once it is warm**, neither in the process nor through a link: it were two allocations for each question, or four through a link. What a text or a list has inside
  still needs its own. A `Blob` goes through shared memory with 3 instead of 9, and through a socket with 5 instead of 10. Connections over sockets keep their buffer between messages.
- Memory for coroutines and other small things that one thread takes and another gives back is used again, too. Before, the system was asked each time.
- **On macOS a link through shared memory wakes the other process almost twice as fast**: a question to another process takes 5.5 µs there and back instead of 9.8, and with a `Blob` of 100 kB 7.9 instead of 12.6
  (medians on an M1). Its two sides wake each other through pipes instead of files with a name. Both work with version 4.2.0 at the other end, as before.
- **Fixed**: it did not compile on Linux with libc++.
- Inside: what several parts did for themselves is there once, with its own tests: owning a file, sending files over a socket, opening and checking shared memory, "open it or make it", growing pauses, byte order,
  hexadecimal digits, dates of HTTP, and whom a rate limit counts. Nothing changes in how they are used.

## [4.2.0] — Modules, several CPUs, and errors

It contains what was to be 4.1.0, which was never released: see "Modules that talk to each other" at the end of this section.

What behaves differently from 4.0.0 is marked with **Changed** and **Security** below. Most likely to be noticed: `App::listen()` refuses a port that is in use, see `set_port_sharing()`,
and shared memory of 4.0.0 is not understood. About several CPUs see [the guide](docs/guide/23-several-cpus.md).

- `<qbuem/core/cpus.hpp>`: **which CPUs there are**. `cpu_groups()` tells fast from slow ones, and which share a cache, a chip or a memory. `prefer_cpus()` keeps a
  thread to one kind (Linux), or asks for it (macOS).
- `Team`: **one computation on several CPUs**: `for_each()`, `for_ranges()`, `reduce()` with the same result for any number of threads, `invoke()`, and `run()` for coroutines.
- `ActionConfig::keep_order`: **several workers, and the results in the order of the items**. For `Action` and static pipelines.
- `Spread`: **the same module on several chips or machines behind one address**. Questions go to whoever will probably be ready first, `at(key)` always to the same one, and if one is gone
  another one is asked. A question that was under way is repeated only if its type says that it may be.
- `RemoteClock`, `ClockModule`: the time of another machine in that of this one, with a limit for the error.
- The example `several_chips`, and `bench_parallel`.
- Channels are in `<qbuem/channel/...>`: they are used by much more than pipelines. The names in `<qbuem/pipeline/...>` stay as long as the version is 4.
- `tool/check_co_await.py` instead of `check_coro_loops.py`: it finds all conditions such as `co_return a && co_await b`, **where GCC 13 and 14 run `b` even if `a` is false**. See [the guide](docs/guide/02-core-and-async.md#what-gcc-does-wrong).
- In the repository: tests and examples are ordered by module, `tool/soak.py` lets a server and clients work for hours while some of them are killed.

### When things go wrong

Every allocation of every part was made to fail once, and what hung, crashed or got lost in silence was mended. See [the guide](docs/guide/24-failures.md).

- `App::listen()` and `listen_unix()` leave no socket, port or file behind if there is no memory to begin.
- **`BlobPool` and files**: a pool has a second limit, the number of its pieces (half of `ulimit -n`, at most 1024, if you say nothing). Without it a pool of small
  blobs could take all files of the process, also when nobody used them any more. `trim()` gives back what nobody uses, `set_limits()` changes both limits, and
  `BlobPool::for_copies()` is the pool for blobs that are in none.
- What a pool gives back to the system the other processes let go of within a second. Before, one that received nothing more kept it as long as it was connected.
- Who receives a blob needs no file for it any more, and receives it also if the process has as many files open as it may. Before, the connection ended.
- A `tcp:` or `unix:` link gives back the memory for a large message soon after it. Before, it was kept until the end of the connection.
- `unregister_timer()` with the number of a timer that is over does nothing, as it says. After 131072 other timers there could be one with the same number.
- Fixed: **`rate_limit()` and `quota()` could let one request too many through**, if the first requests of a client came at the same moment in several threads: what one
  had counted was set to 0 by the other. And a client that had come just now could lose its place to another one although there was a free place. A new client takes about 3 ns
  more now (M1 Pro, 20 before and 22 ns now), a known one the same as before.
- Fixed: **a full disk made `RotatingFile` mix up lines**, and what it could not write counted as if it were in the file. Now only what is in the file counts, half a line is ended
  before the next one, and stderr says once that lines are lost.
- **When somebody sets the clock of the machine**: `Recorder` measures the time between pictures so that a jump is not in the film. Before, a clock set back by an hour made an hour of
  film as short as nothing. With `most_bytes` it deletes by what it has recorded first and not by the time in the name: a board that begins in 1970 deleted its newest films.
  `WindowedAction` ends its windows when the clock goes back, and begins anew. Before, each session ended again and again until the clock was as late as before.
- **A `unix:` or `shm:` door whose files are deleted while it is open** puts them there again within two seconds. macOS deletes old files from `/tmp` after three days, and systemd those in
  `/dev/shm` of a user who logs out. Before, nobody new could come in, or a second server could take the place of the one that worked. A door that ends removes its `.lock` file now.
- **One wrong bit cannot stop a `tcp:` or `unix:` link any more.** What goes through a socket has a check of its header. Before, a wrong length made a connection wait for bytes that nobody sent,
  while its own signs of life made it look well (in a test it had not recovered after 20 s); and a wrong number of a question could have given the answer to another one. Now the link connects again.
- A camera ended with `timed_out` when the computer had slept, or the process had been stopped, for longer than `Options::stall` (3 s): the time limit was over before the camera
  could begin again. Such a time does not count any more, also with V4L2 and with pictures from another process.
- `TickConfig::forget_after`: after a long sleep of the machine a `TickLoop` leaves out the ticks that are too late, if you want that. By default it still runs each of them.
- A `BlobPool` finds the memory of a killed process again also if it has a free piece that is much larger. Before, each kill could cost some file descriptors for ever.
- `retry()`: ask a module or a service again when that is safe, with pauses that grow, one time limit for all tries, and a `CircuitBreaker`.
- `OffloadPool::set_most_waiting()`: refuses what is too much instead of letting it wait longer and longer.
- **Changed**: an exception of a coroutine that nobody awaits (`spawn()`, `detach()`) without a handler is a line on stderr, and the program goes on. It used to end it. For that behaviour set a handler that calls
  `std::abort()`. What the handler itself throws is ignored.
- **Changed**: `with_timeout()` without memory for its timer is the error `not_enough_memory`. It used to wait without a limit.
- `Jobs::start()` without memory is `no_buffer_space`, and nothing of the job is left. `close()` and `give_up()` need no memory.
- What an event handler of an `Inbox` or a stage of a stream throws is reported, and the next message is taken.
- `SagaOrchestrator`: what could not be undone because memory was short is in `compensation_failures()`.
- `WindowedActionConfig::on_error`, `IdempotencyFilter` forgets a key whose item has failed, `TaskGroup::wait()` waits for all without throwing.
- Fixed: `TaskGroup::spawn()` destroyed a task that had already begun if there was no memory to wait for it, and tasks of that one could then use what was gone. A link could crash that way. Now it
  takes all memory before the task begins. That costs about 15 ns for each task (M1 Pro, 32 before and 47 ns now).
- Fixed, of the kind "waited for ever": accept loops, waiters of shared memory, of accelerators and of reliable datagrams, connections of the web server whose 408 could not be written, responses of `FetchClient` that did not fit
  into memory, viewers of live pictures, coroutines that another thread was to wake.
- `TaskGroup::join()` and `join_all()` need no memory to wait. They used to throw without waiting, while the tasks still used what the caller had. They return an awaiter now, and no `Step`.
- Fixed: `Link::ready()` said yes for a moment after the connection had ended, and what was sent then was `not_connected`.
- Fixed: without memory the names of shared memory were not removed, and it stayed until the machine started again. `unlink()` of all of them needs none now.
- Fixed: **an HTTP/2 connection could be closed at once when the server had much to do**: if nothing had been sent by the first look at it, after a second at most,
  it counted as a client that does not read.
- Fixed: **the program ended when memory ran out** in `CachingTokenVerifier::verify()`, in `SHMPublisher::publish()` when it woke a subscriber for the first time, in
  `Rs256JwtVerifier::verify()`, `HistogramMetrics::bucket_counts()`, `BackpressureMonitor`, `DynamicRouter()`, `Thread()` and `TiledBitset`, whose functions that make a tile
  can throw `std::bad_alloc` now. `tool/check_noexcept.py` finds such places in the code that clang makes, and the CI runs it.
- Fixed: a WebSocket connection kept the memory of the largest burst that it had ever sent, to its end.
- Fixed: a process that damaged the memory of an `SHMChannel` or an `SHMPublisher` could make the others look for a message for ever. They stop now. And a receiver that damaged the memory of a
  `video::SharedOutput` could make the sender write outside of it. New fuzzers write into all of that memory.
- Fixed: **a name of shared memory could be lost for ever** if a process was killed at the wrong moment: between the two steps in which it takes its place as sender or receiver, while it made
  the memory, or while it removed an `SHMChannel`. The next one takes over now, after 0.2 s at most if the memory was only half made. The first word of all of this memory has changed: programs of
  this version and of older ones do not see each other's, and memory that an older one has left must be removed with `unlink()`.
- Fixed: **WebSocket messages that came together with the request could wait** until the client sent something else, if the first of them took longer than 100 us.
- Fixed: whoever sent two files at once over the socket of a link with shared memory could use up the files of the other side.
- Changed: a `;` in the name or the value of `Response::set_cookie()` becomes a space. Text of a client could add attributes such as `Domain` before.
- Changed: a request with HTTP/1.1 and without a `Host`, or with one that cannot be a host, is answered with 400, as RFC 9112 demands. The same with HTTP/2 ends the stream.
- Fixed: an HTTP/2 request with two `host` fields was taken if the last one was the same as `:authority`, and `Request::header("Host")` gave the first one.
- Fixed: `AcceptLoop::run()` did not return after `stop()` as long as a client did not take what was sent to it. It has `Config::stop_timeout_ms` now.
- Fixed (Linux): a `TcpStream::connect()` to a port of the same machine where nobody listens could be connected to itself, and the server could not have its port then. That is `connection_refused`.
- Fixed (macOS): a client whose upload had stopped, and who did not take the answer either, kept its connection beyond the time limits.
- Fixed: `with_timeout()` and `with_stop()` of a task that gives a `std::string` did not compile with GCC 14, which ended with an internal error.
- Security: an HTTP/2 connection could stay open for ever without a request, with a Ping now and then, or with a header that never ended. `HttpTimeouts::idle` and `read` count for these too now.
- Security: `serve_static()` gave files such as `.env` and `.git/config` to everybody. Names that begin with a dot are not found any more, except in `/.well-known/`. If you want to serve one, use `serve_file()`.
- Security: with 20 WebSocket clients that send tiny messages without a pause, everything else in the thread waited 35 ms each time (now 2 ms, M1 Pro). Work that gives way to others was continued
  up to 16 times before the loop looked at sockets and timers again. This went for all that is done in turns of 100 us, not only for WebSockets.
- Security: `client_address()`, and with it `rate_limit()` and `quota()` with `trusted_proxies`, believed the first `X-Forwarded-For` line, which the client can write, behind proxies that add a line of their own
  (HAProxy) instead of adding to the last one. Now all lines count as one list, from its end. `Request::header_from_last()` is new.
- Security: `client_address()`, and with it `rate_limit()` and `quota()`, took `1.2.3.4:5678` and `[2001:db8::1]:5678`, as some proxies write them, for another client with each port, so there was no limit. The
  port is left out now, and `::ffff:1.2.3.4` counts as 1.2.3.4.
- Changed: `connect_tcp()`, and with it `fetch()`, waited up to 2 s for an address that does not answer before it tried the next one. Now that is 250 ms, the first one goes on meanwhile, and IPv6 and IPv4
  come in turn (RFC 8305).
- Changed: `App::listen()` returns `address_in_use` if another server is at the port. Before, both ran without an error, and the old one could get all the requests. Who wants that, to replace a server
  without a gap for example, calls `set_port_sharing(true)` in both.
- Fixed: two processes could open a `Door` at the same `tcp:` address, and each got some of the connections. Large blobs then often broke a link off, because its second connection came to
  the other process. The second door gets `address_in_use` now, as with `unix:` and `shm:`. New: `TcpListener::bind(address, false)`.
- Fixed: a `Link` to `tcp:NAME:PORT` tried only the first address of the name. If the door was at another one, such as `[::1]` for `localhost`, it never connected.
- Fixed: the second connection of such a link, for large blobs, asked for the name again, and could come to another server if the name stands for several.
- Security: `rate_limit()` and `quota()` count an IPv6 network of 64 bits as one client. Everybody has one, and with another address of it for each request there was no limit.
- Security: `Link` and `Door` with `unix:` and `shm:` look at which user is at the other end, and only talk to the same one or to root. The names are in a folder for all (`/dev/shm`, `/tmp`), and another user
  could wait there for a client in place of a door that had not been opened yet. The socket is closed for others before the first one can connect, whatever the `umask` is.
- Security: shared memory that belongs to another user is not opened: `permission_denied`. The same name, made before by somebody else, was taken for ours.
- Security (macOS): `ParsedUrl` and `FetchClient` took anything after a `%` in an IPv6 address, also line ends: `http://[::1%\r\nX-Admin: 1]/` put a field into the request. Such an address is no URL now, as it always was on Linux.
- Security: `RudpListener` has a limit for its connections, `RudpConfig::max_connections` (10,000). One client could open tens of thousands a second. And segments larger than
  the own `max_payload` have a limit in bytes: 256 of 64 KB could wait in each connection.
- Security: `FetchClient` does not follow a redirect from https to http, and returns it. With 307 and 308 the body would have been sent again, in the clear.
- Fixed: warnings with `-Wall -Wextra` in programs that use the library: for configurations such as `{.workers = 4}`, for a log message without arguments (both GCC), and for `Align` (Clang).
- Fixed (macOS): `AsyncFile::read_at()` could keep a reactor waiting for some milliseconds while the same file was written to and synced. Another thread reads then.
- Fixed: a `SHMServer` ended with the first call that there was no memory for. Now only that call fails.
- Fixed: `App::stop()` without memory did not close the WebSockets and waited for them until its time was over.
- Fixed, of the kind "ended the program": logger, access log, DNS cache, tracing, video encoders, `ServiceRegistry`, connection pool, large data in a message through shared memory, destructors of recorder and streamer.

### Modules that talk to each other, wherever they are

- `<qbuem/msg.hpp>`: **modules with an inbox each**. `Protocol` says what a module understands, `Inbox` keeps its messages and calls `on()` for one
  after the other, `Address` is all that others know of it: `tell()`, `send()`, `ask()` with a time limit, `ask_blocking()` for threads without a
  reactor. `Group` does that with many at once, `Reply` answers later. `surely_not_done(error)` says whether something may be sent again. See
  [the guide](docs/guide/17-modules.md).
- `Door` and `Link`: **the same modules in other processes and on other machines**, through shared memory, Unix sockets or TCP. The code of the modules stays the same,
  only `main()` knows where they are. Lost connections come back, a slow module cannot be flooded, and programs with different versions of a struct
  understand each other or say when connecting why not. No encryption: only for networks of your own. See [the guide](docs/guide/22-links.md).
- `Blob` and `BlobPool`: large data in a message. Other processes see the same memory, and small messages do not wait for it.
- `Jobs`: work that takes long, with states, progress, keys against doing it twice, attempts, time limits and cancelling. It was the code of an example.
  See [the guide](docs/guide/19-long-work.md).
- `expose()`: a message as a route with JSON, with the JSON library of your choice.
- A [binary format](docs/message-format.md) for structs, without macros, schema files or generated code.
- `PriorityChannel::try_send_from()`: like `try_send()`, but if there is no room you still have the value.
- The examples `shop`, `modules` and `jobs` use all that. The three hundred lines with which they did it before are gone.
- Fixed: **a coroutine that reads a channel which is never empty kept its thread for ever**: no timer, no socket and no other coroutine there had its turn.
  The same for one that sends into a channel which is never full. That was so for all channels, streams and pipelines. Now it lets the others go first after
  about 100 µs. That costs about half a nanosecond for each item sent or received with `co_await` (M1 Pro), and nothing with `try_send()` and `try_recv()`.
- Fixed: **the same for sockets, files, shared memory and the web server**, where only the number of calls was limited, or nothing. A client that sent many
  requests or WebSocket messages at once, or read a stream as fast as it was made, kept a thread of the server for itself. `sleep(0)` lets others go first
  as well.
- Fixed: **a callback that throws ended the program**: those of a WebSocket, of `Acceptor`, access logs, `on_error` of pipelines, observers, `CircuitBreaker`,
  `CanaryRouter`, `MessageBus::subscribe_accumulate()` and the output of a `Logger`. Now it is reported, and only what it belongs to ends, see
  [the guide](docs/guide/02-core-and-async.md#when-your-code-throws).
- Fixed: `DeadLetterQueue::reprocess()` lost the letters it had not come to yet if the function threw or the task was given up.
- Fixed: a time limit of "for ever", such as `milliseconds::max()`, was over at once in `CircuitBreaker`, `CanaryRouter`, `SmartCache`, `ConnectionPool`,
  `InMemoryIdempotencyStore`, `CheckpointedPipeline`, `BatchAction`, `DebounceAction`, `TickLoop`, `TimerWheel` and `Dispatcher::drain()`. In `Logger` and
  `OtlpHttpExporter` it kept a CPU busy.
- Fixed: a publisher that waited for room in `MessageBus::subscribe_stream()` waited for ever if the receiver had gone.
- Fixed: `ServiceRegistry::get_or_create()` crashed if the factory gave nothing.
- `MessageBus::forget_topic()`, for names that come and go.

---

## [4.0.0] — No other library, networks and video

- A website, made by `tool/site.py` from the guide, with a search, diagrams, and the reference of all classes behind their names. New chapters: how it is
  built, [concepts](docs/guide/14-concepts.md), [with qbuem-json, qbuem-db and qbuem-auth](docs/guide/15-together.md), [monolith or services](docs/guide/16-architecture.md), [modules that send each other events](docs/guide/17-modules.md), [requests that take long](docs/guide/19-long-work.md), [orchestration](docs/guide/20-orchestration.md), [is it enough for your project?](docs/guide/18-fit.md), and [a whole service](docs/guide/13-web-to-worker.md) from the router through shared memory into a pipeline
  and back, with the program `order_service`.
- **Nothing depends on another library any more, not even optionally**, and nothing is downloaded, also not for tests and examples.
  - io_uring is used by system calls, without liburing. The reactor is there whenever the headers of the system know it.
  - **Breaking:** `qbuem-stack::tls`, TLS for clients with OpenSSL, is gone. `FetchClient::set_tls()` and `ITransport` stay, for a TLS library of
    your choice. The code is in [3.0.0](https://github.com/qbuem/qbuem-stack/tree/v3.0.0/tls).
  - **Breaking:** `EntityRouter<Format>` has a format of your choice, where it had the CBOR of qbuem-json.
  - The tests have a small header of their own instead of GoogleTest, `tests/test.hpp`.
- `qbuem-stack::accel`: neural networks on CPU, GPU (Metal) and NPU (Core ML), with an interface for other devices.
  `accel::Engine` adds contexts made in advance, deadlines, models that are replaced or compared while everything runs, and
  a limit for memory. See [the guide](docs/guide/09-accelerators.md).
- Real models from files: Core ML with pictures as input, classifiers with names, outputs of any size, a cache for what is compiled, and the
  reason if one is refused. `accel::add_loader()` is for other files.
- `qbuem-stack::video-detect`: `video::Detector`, from a picture to boxes with names, for the usual detectors and classifiers.
  `accel/results.hpp` has the parts of it. `ToTensor` can keep the shape of the picture and write bytes.
- `qbuem-stack::video`: pictures from cameras (V4L2, macOS), files, pipes and other processes as the source of a pipeline;
  filters, motion, input for networks, JPEG and live streams; everything can be controlled by text while it runs, and tested
  without a camera. `qbuem-stack::video-web` has the HTTP side. Not tried with a real camera on Linux yet. See
  [the guide](docs/guide/10-video.md).
- `video::Live`: the pictures in several profiles, each with its codec, size and bitrate. Viewers get what their connection can
  take, with limits for viewers and bandwidth, a player for browsers, and viewers in other processes (`SharedLive`).
- `video::Recorder`: MP4 files of a profile, all the time or around an event, with the seconds before it. They can be played even if the
  program dies. `video::Mp4File`, `draw_text()`, `fill_rect()`.
- `pipeline/join.hpp`: `Gather` makes one item of what several branches have made of it, `Beside` runs something slow that no item waits
  for. A stage in any pipeline can return `no_result()` when it has nothing to pass on.
- `pipeline/signals.hpp`, for signals with rates of their own: `stream_align()` and `Align` find the values that belong to the same moment,
  `SignalWatch` tells when a signal falls silent and when it is back, `Replay` gives a recording to a pipeline at its pace or faster.
- `set_realtime()` of `Dispatcher` and `App`, and `Thread::set_current_realtime()`: threads that run at once although others keep all CPUs busy.
- `core/time_source.hpp`: `TimeSource` and `ManualClock`, which were part of `video`. Also for `DebounceAction`, `ThrottleAction`, `BatchAction` and
  `WindowedAction`: their `time` lets a test pass an hour at once.
- `FileCheckpointStore`: checkpoints that are still there after a crash or a power failure.
- `SerialPort`: devices at a serial line. Not tried with a real one yet.
- Examples: `record_replay`, `async_sensors`, `fusion_station`, `vision`, `perception`, `video_station`, `media_server`,
  `watch_station` and `detector`.
- Fixed: the reactor could still refer to the socket of a WebSocket connection that had ended, while another thread closed it.
- Fixed: on macOS one thread of an `App` got all connections. They are handed out in turn now.
- Fixed: an HTTP/2 connection for which memory ran out while something was sent did not send anything any more, and stayed. It ends now. And without memory at the end of a
  stream the whole program ended.
- Fixed: with GCC the choice between two `co_await` by `?:` could run the wrong one. A check in `tool/` finds that as well.
- Every public class, function and value has a description. `doxygen` makes pages of them, and CI finds what has none.
- Fixed: a signal that came right after `App` had said that it listens ended the program at once, without letting requests finish.
- `tool/coverage.py` says which lines the tests run, on several systems together, and names those that they do not. CI does it as well. The new
  tests let system calls and memory allocations fail on purpose.
- Fixed, found that way, all of it in the parts that are new here: `SharedLiveOutput` silenced the one that had taken its place;
  a picture sent twice through shared memory could be taken back too early; an exception of `on_file` ended a recording; without
  memory a movie on macOS released a picture that it did not own; outputs of Core ML models with sizes that vary were refused.
- **Breaking:** removed, since nothing used them: `rudp::Link::unconfirmed()`, `rudp::Endpoint::reactor()`,
  `Http2Session::wants_to_send()` and `is_receiving()`, and the `StringMap` of `http/request.hpp`.

## [3.0.0] — Correct first, then fast

Nearly every module was checked against what its documentation promised, and much of it was wrong: data races, lost
wake-ups, wrong results, and features that were not connected to anything. They were repaired or written anew, which
was not possible without changing interfaces. Numbers: [docs/performance.md](docs/performance.md).

### Latency between threads, processes and stages

- `set_busy_poll(limit)` of `App`, `Dispatcher` and `Reactor`: look for work for so long before the thread sleeps. Off
  by default, because it occupies a CPU. `SHMChannel`, there and back after 2 ms without a message, Linux epoll:
  p50 28 → 0.5 µs, p99 213 → 5 µs.
- `post()` to another thread makes a system call only if that thread is asleep.
- `Reactor::forget(fd)`, for an fd that goes to another thread, `leave_reactor()` of `TcpStream` and `ITransport`, and `IConnection::rest()`, which `ConnectionPool` calls
  for that purpose when a connection comes back.
- A receiver of an `SHMChannel` is woken through the FIFO only if its reactor sleeps. While that is awake it looks at the
  ring itself.
- The function of a stage may be a plain one, `Out(In)` or `Result<Out>(In)`: nothing is allocated for it.
- `chain(f, g, h)` makes one stage of several functions, without channels in between. Four steps on one thread: 32 ns per
  item instead of 163 as four stages of coroutines (macOS).
- Stages with one worker, sources and sinks take up to 16 items at once if they are waiting, and hand them on at once. Four
  stages (Linux, per item in a stream): on one thread 100 → 74 ns, on four threads that poll 97–209 → 48–51 ns. From one
  `SHMChannel` through a stage into another: on one thread 119 → 81 ns, on three that poll 81 → 57 ns, medians. An item that
  is alone takes as long as before, and no result waits for an item that waits itself.
- `BufferPool` and `GenerationPool` keep the free places apart for each thread: with 4 threads 850 → 15 and 780 → 17 ns for taking
  and giving back, and with one as before.
- Four threads that use the same object at the same time wait less for each other, ns for each: `StageMetrics` 297 → 4,
  `CanaryRouter::push()` 425 → 45, `ServiceRegistry::get_or_create()` 697 → 38, `HugeBufferPool` 283 → 17,
  `ErrorBudgetTracker` 327 → 220. One thread is as fast as before or faster. `StageMetrics::queue_depth_` is now the function
  `queue_depth()`, and the counters of `StageMetrics` and `CanaryMetrics` can only be read.
- What several threads write is 128 bytes apart on all platforms, and not only on macOS.
- `PipelineBuilder::add(f)` finds out the type of the results by itself.
- `Reactor` has new pure virtual functions: `set_busy_poll()`, `add_poller()` and `remove_poller()`. Own reactors should
  derive from `ReactorBase`.
- `IPipelineInput::push()` returns a `StageStep<void>`. Own implementations can return a `Task<Result<void>>` of a lambda
  in it.
- What seldom has to wait does without a coroutine, and so without an allocation, unless it does wait: `push()` of
  pipelines, `MessageBus::publish()`, `IdempotencyFilter::process()`, `CheckpointedPipeline::push_counted()`. They return
  a `StageStep`, which can be awaited, and becomes a `Task` where one is needed. They begin with the call, not with the
  `co_await`.
- `stream_map()`, the steps of a `SagaOrchestrator` and the handlers of a `MessageBus` can be plain functions as well.
- `ScatterGatherAction` starts another worker only when a part waits: 122 ns instead of 398 for an item with four parts
  that only compute.
- RUDP puts the confirmation into the answer instead of sending it alone: one datagram each way instead of two. There
  and back 5.7 → 3.9 µs (Linux, loopback), 10 → 6 allocations.
- `OffloadPool::set_busy_poll()`: there and back 0.7 µs instead of 3 if the dispatcher does the same (macOS).
- Header fields of responses, `request_id()`, erasure coding and `TickScheduler` cost less.
- `bench/bench_latency`, `bench_stages`, `bench_parts`, `bench_network` and `bench_request` measure all of this.
- `Step<T>`: a value that is there already, or a `Task` (`StageStep<T>` is a `Step<Result<T>>`). `Response::flush()`,
  `Request::read()`, `SseStream::send_async()` and the streams of gRPC return it. Own `ResponseStream` and
  `RequestStream` classes have to as well.
- Coroutine handlers that do not wait need no other coroutine around them. Allocations for a request, with the client's
  where it is one of ours: HTTP/2 with a plain function 1 → 0, with a coroutine 5 → 1; gRPC, unary 18 → 9;
  `FetchClient` 11 → 5; ten events of an `SseStream`, read with `FetchClient`, 66 → 13. Numbers from macOS.
- Asynchronous middlewares cost one allocation each, that of their own coroutine: an HTTP/2 request through two of them
  has 2 instead of 10, and takes 3.4 µs instead of 3.6 (Linux, client and server on one CPU).
- Handlers can return `Step<void>` too.
- Parts of a response with HTTP/2 wait for their turn only if they are larger than a frame or the client takes no more.
  gRPC, ten messages from the server: 37 → 4 allocations.
- `with_timeout()` and `with_stop()` begin the task before they set a timer, and need no memory of their own: around a
  task that does not wait 50 → 15 ns (macOS), `with_stop()` 2 → 0 allocations, one in the other 3 → 0.
- The same for whatever wraps something: a coroutine, and with it an allocation, only if something has to wait. Medians of
  five runs, Linux arm64 in a container, one thread:

  | | before | now |
  |---|---|---|
  | `RetryAction`, the first try succeeds | 47.5 ns | 8.7 ns |
  | `CircuitBreakerAction` | 28.3 ns | 6.8 ns |
  | `DlqAction`, the first try succeeds | 45.7 ns | 8.5 ns |
  | `SHMBus`, publish and receive | 76.9 ns | 14.3 ns |
  | `BufferedReader::read_line()`, 32 bytes | 30.9 ns | 10.6 ns |
  | `PipelineGraph::push()`, three nodes | 113 ns | 92 ns |
  | `DynamicRouter::route()`, two routes | 34.6 ns | 30.7 ns |
  | `ConnectionPool`, acquire and give back | 156 ns | 123 ns, 2 → 0 allocations |

  Also `chain()` of coroutines, `TcpStream::write_all()`
  and `read_exact()`, `DnsResolver` for numeric addresses, `accept()` and `zero_copy`.
- **Changed interfaces**: `ITransport`, `ISubscription::recv()`, `IConnectionHandler`, `ICheckpointStore`,
  `IIdempotencyStore`, `ISessionStore` and the interfaces of `db/driver.hpp` return a `Step`, e.g. for each row of a result. In classes of yours, write `Step` where `Task` was in the return type: a coroutine can return one, and
  a plain function can too, which then allocates nothing. `RetryAction`, `CircuitBreakerAction` and `DlqAction` take the
  `ActionEnv` by reference, so it has to stay until they are done.
- **Timers are exact to 1 µs instead of 1 ms.** They were rounded up to the next millisecond, so `sleep(1)` took 2 ms,
  also with `set_busy_poll()`. `co_await sleep(250us)`, `register_timer(250us, f)`, `with_timeout(t, 250us)` and
  `TickLoop::next_sleep()` take any duration. How late `sleep(1)` is, p50, on macOS: 1000 → 27 to 39 µs, and 1.5 µs with
  `set_busy_poll()`; on Linux with `set_busy_poll()` 1000 → 1.3 µs. Without it that
  depends on the system: in our virtual machine `clock_nanosleep()` itself is 1 to 2 ms late.
- macOS puts off the timeouts of `kevent()` by a quarter of their length and `sleep_for()` by up to a half. The reactor and
  `MicroTicker` use timers that it may not put off (`ExactSleep` for threads of your own): 5 ms were late by 1.3 ms, now by
  0.05. On Linux the threads of a `Dispatcher` have a timer slack of 1 ns.
- `make_trace_middleware()` allocates nothing if the request is not recorded (3 before), and once instead of 6 times if it is (Linux).
  `SpanData::attributes` keeps all names and values in one piece of memory; `key` and `value` of an attribute are views.
  `compress()` and other asynchronous middlewares can be plain functions: `AsyncMiddleware` returns a `Step<bool>`.
- `AcceptLoop`: a frame costs no allocation if its handler does not wait.
- `SagaOrchestrator::run(input, env)` with an `ActionEnv` of yours allocates nothing (2 before) if no step waits, and makes
  a saga usable as a stage. `run(input)` allocates once. `TaskGroup` needs no coroutine of its own for a task that ends
  at once, and `InMemoryCheckpointStore` none at all.
- TLS: a `TlsContext` continues sessions of earlier connections to the same host and port (`Options::resume`), reads whole
  records at once, and keeps its buffers (`Options::release_buffers` for the old way). Connect, handshake, 64 bytes there
  and back, close, client and server on one CPU of Linux: 627 → 410 µs, 1613 → 684 allocations, nearly all of them of
  OpenSSL. `TlsTransport::is_resumed()`.
- Connecting: `TcpStream::connect()` and `connect_tcp()` return a `Step` and do not wait for the reactor if the connection is
  there at once, as on the same machine. "localhost" and names below it are answered without asking the system (RFC 6761).
  `DnsResolver::keep_for(time)` remembers other names; it is off at first. If no address of a host answers, the error is
  that of the first one, not the last. Medians of three runs, Linux, client and server on one CPU: a new connection with
  `FetchClient` 19.1 → 16.8 µs, 21 → 18 allocations; looking up "localhost" 12.4 → 0.17 µs.
- `OtlpHttpExporter` keeps the memory of its queue. Handing over a span, macOS, medians of three runs: p99 1.7 → 0.17 µs,
  p99.9 18 → 4.6 µs.
- `RudpSocket` allocates nothing for a message there and one back (6 before), if you use `recv(message)`, which receives
  into a message of yours and uses its memory again. Its calls return an awaiter that converts to a `Task`.
- `TaskGroup`: 8 tasks with values and `join_all()` 104 → 83 ns per task, 2.1 → 1.5 allocations. The first token is made when
  you ask for it. `backoff::async_sleep()` returns an awaiter and allocates nothing.
- Handlers that read the body themselves, `App::stream()` and gRPC, start when everything that has arrived was read, not
  right after the header: with HTTP/2 the body is often there by then, and nobody waits for it. `AsyncHandler` returns a
  `Step<void>`; coroutines that return `Task<void>` work as before. gRPC methods may return a `Step` or just the result.
  A unary call, Linux, client and server on one CPU, medians of three runs: 4.4 → 4.0 µs, 9 → 4 allocations, 2 with a
  method that is no coroutine.
- Tokens are decoded on the stack: `verify_jwt_hs256()` 365 → 185 ns, 2 → 1 allocations; `bearer_auth()` with HS256
  880 → 700 ns, 3 → 1; RS256 3 → 1 (Linux).
- Paths with a part ".." are refused in all spellings. "/files/..%2fsecret" was let through: a handler that decoded a
  parameter and used it as the name of a file could be led out of its directory.
- `serve_static()` decodes names, so files with spaces or letters beyond ASCII are found.
- `IIdempotencyStore::try_set_if_absent()` is gone: `set_if_absent()` can answer at once itself.
- Fixed: with io_uring, a socket whose callback had been registered again from within a callback could stay open after
  `close()`: the other side never learned of the end. The kernel refuses to end a poll while something happens to its file,
  and that answer was ignored.
- URLs, JSON strings, logs, HS256 tokens and OTLP batches are written in runs and without strings in between. macOS:
  `url_encode` 266 → 75 ns, `encode_jwt_hs256` 295 → 217 ns and 5 → 1 allocations, an OTLP batch of 512 spans 179 → 89 µs
  and 513 → 1 allocations.
- Fixed: what a function throws did not get into the dead letter queue; `RetryAction` did not try again after it.
- Fixed: a `ConnectionPool` that was destroyed while a connection was being made used memory that was gone.
- `AsyncFile::read_at()` does not need another thread for what the system has in memory, on any file system: 4 KB in
  0.54 µs instead of 19 in a container (overlayfs), 1.1 instead of 4 to 5 on macOS. Reads of more than 256 KB always go
  to a thread.
- `TcpListener::local_address()`: which port the system has chosen.
- Fixed: a task that ended in a new thread, with the address of an ended one, did not synchronise with that. Found by
  TSan; no wrong result is known.
- Fixed: a reactor could be destroyed while the thread whose `post()` had led to its end was still in `post()`.
- Fixed: the server crashed if an HTTP/2 client took a request back while its handler called `flush()` in another
  thread. `ParsedUrl` accepted an IPv6 address with a zero byte and anything after it.

- `Dispatcher::spawn()` puts no coroutine around what it is given. One, begun by the thread it runs on: 52 → 31 ns and 2 → 1
  allocations (macOS), 78 → 55 ns (Linux); of a `Task<Result<void>>` 74 → 32 and 104 → 55 ns, 3 → 1 allocations.
- Fixed: `Dispatcher::in_flight()` and `drain()` counted a task for ever if it had thrown.
- `IOUringReactor`: `poll()` returns after the callback of a transfer, `recv_buffered()` for one; without a limit it went on
  waiting. A buffer given back twice is not handed out twice, and one that is lent stays so if another thread takes over
  the loop. Receiving 64 bytes that are there with `recv_buffered()`: 0.57 µs, with `AsyncRead` 0.77.
- `StackController::run()` returns the error if one of its servers cannot listen, and ends the others; it went on without
  that one. It can be run again.
- `SocketAddr` knows the scope of link-local addresses, `from_ipv6("fe80::1%en0")`, which cannot be reached without.
- Rates of errors, of `PipelineMetrics` and `BackpressureMonitor`, are errors / (errors + processed), so never above 1.
- Fixed: `drain()` of a pipeline with a source could lose the item that had just been taken from the source.
- `with_source(source, cap, on_error)` reports what `next()` of the source throws.

### Middleware for a part of the paths

- `app.use("/account", mw)` and `use_async()` likewise: for the path and all below it, however it is written
  (`/%61ccount`, `//account`).

### Upgrading from 2.x

**HTTP and server**
- `Http1Handler`, `Http2Handler` and `GrpcHandler` are gone. `App` serves HTTP/2 on the same port and routes;
  gRPC services are made with `grpc::Service`.
- `App::get()` and the others take any function that returns `void`, `Task<void>` or `Step<void>`; `Handler(...)` and
  `AsyncHandler(...)` around it still work.
- `NextFn` returns a `Step<void>` and can be moved, but not copied. The rest of the chain begins with the call of
  `next()`; `co_await` it as before.
- `RadixTree::search()` is gone; the router uses `find()`.
- Middlewares also run before WebSockets are opened and for paths without a route (404, 405).
- `compress()` is an asynchronous middleware: `app.use_async(compress(...))`.
- Claims of a token are attributes of the request, `req.attribute("X-Auth-Sub")`, and no longer headers.
- `rate_limit()` and `quota()` count the address of the connection. Behind proxies set `trusted_proxies`.
- `fetch_client.hpp` is part of `http/fetch.hpp`. `FetchClient::request(url)...send()` returns a `Result`.
- Templates report errors when they are compiled, and escape quotes too.

- `fetch()` can do https with `qbuem-stack::tls`, a new, optional target that needs OpenSSL 3.

**Databases**
- `Value("text")` is a text. It was `true`. `get<T>()` of another type is 0 or empty; it was undefined.
- `IResultSet::error()` tells why there are no more rows, `IConnection::error_message()` what the server said.
- A connection of a pool goes back when it is destroyed, with or without `PooledConnection`.
- `BoundParams::bind()` returns false if there is no room, instead of leaving the value out.

**Tasks and threads**
- A `Task` starts when it is awaited or spawned. `detach()` does not start it.
- epoll is the default on Linux; io_uring is chosen with `ReactorKind::IoUring`. Both are in one build.
- Waiting can be given up: `with_timeout()`, `with_stop()`.

**Pipelines**
- Stages, graphs, retry, circuit breaker, dead letters and windows are written anew on one kind of stage. All take the
  same functions: `f(item)`, `f(item, stop_token)` or `f(item, ActionEnv)`.
- Sinks may have `finish()`, called after the last item.
- `JwtAuthAction` and `SIMDJwtParser` are gone: `require_token<T>()`.

**Network, files, shared memory**
- `UdpMmsgSocket` and `MulticastSocket` are part of `UdpSocket`, `uds_advanced.hpp` of `UnixSocket`.
- `RudpSocket` speaks another protocol: both ends have to be upgraded.
- `DirectFile` is `AsyncFile::open_direct()`.
- Shared memory has another layout: all processes have to be upgraded together. `futex_sync.hpp` is gone.

**Cryptography**
- `hkdf_*` and `seal()` return a `Result` that must be looked at.
- `Sha256Wrapper`, `Sha512Wrapper`, `hw_random_*` and `kMaxPbkdf2Iterations` are gone.
- Base64 decoding refuses what is not canonical.

**Data structures**
- `LockFreeHashMap` is `ConcurrentHashMap`; `KqueueBufferPool` is gone.
- `ErasureCoder` uses another matrix: **parity made by 2.x cannot be read**.
- `ConfigManager::get<T>()` returns a `Result`. Values that are not numbers are errors, not 0.
- Codecs start again by themselves after a message; `LengthPrefixedCodec` takes the largest message.

**Build**
- Tests, examples, benchmarks and install rules are only switched on if the library is built by itself.
- The components `epoll`, `iouring` and `kqueue` are part of `reactor`.

### Security
- **Request smuggling:** a lowercase `content-length` was ignored, so a body was executed as the next request.
  Repeated lengths, a space before `:`, bare LF and unknown transfer codings are refused.
- **Remote crash:** an exception in an asynchronous handler ended the process.
- **Use after free** in the server when a client left while its handler ran, and when requests followed each other
  without waiting for the answers.
- SHA-256 with the instructions of x86 gave **wrong digests**.
- JSON of tokens was searched for text. It is parsed now: a claim inside another one could be taken for the real one.
- WebSocket, HTTP/2 and gRPC limit what a client can make the server keep.

### Added
- HTTP/2 without TLS, HPACK with dynamic table and Huffman codes; gRPC with all four kinds of methods.
- `App::stream()`: request bodies of any size, read as they arrive. Responses in parts wait for slow clients.
- `UnixSocket`, `UdpSocket` with many datagrams per call, `AcceptLoop` with timeouts and limits.
- AES-GCM on ARM. SHA-2 and AES instructions are found at run time.
- `LengthPrefixedViewCodec`, `CachingTokenVerifier`, `require_token()`, `PrometheusTextExporter`.
- `seal_easy()` for text.

### Fixed
- Installed shared libraries find each other. The version is in one place. Without a build type the library is
  optimized.
- `ErasureCoder` could not restore some of the losses it promised to: 146 of 10,626 patterns with 20 + 4 pieces.
- macOS: the server stopped accepting connections under load.
- `App::listen_unix()` took the socket file away from a server that was still running.
- Lost wake-ups in channels, pools and shared memory.
- Many smaller ones; see the history of each file.

### Performance
Before and after on the same machine (Apple M1 Pro, Linux in a virtual machine, one server thread):
- HTTP/1.1 with 64 connections 134,000 → 384,000 requests/s, one connection p50 7.8 → 3.2 µs, 17 → 0 allocations
- Shared memory, waking a receiver: 3022 → 40 µs
- AES-128-GCM on Apple silicon: 14 MB/s → 7.3 GB/s
- One item through a pipeline of 4 stages: p50 5.7 → 1.0 µs, 30 → 5 allocations
- Requests with 13 headers are parsed in 324 instead of 819 ns, a route with a parameter is found in 32 instead of 150
- `FetchClient`: 4 allocations for a request, https 9; `splice()` keeps its pipe: 1.7 → 1.0 µs for 1 KB
- `ConcurrentHashMap`: numbers as keys with plain values are read without a lock. 30 → 10 ns, with a million entries
  183 → 38, and four threads that read no longer hold each other up: 50–72 → 10. `visit()` looks at a value without a copy.
- `ErasureCoder`: a quarter faster.
- `SHMServer` and `SHMClient`: ask another process over shared memory and get its answer, text, bytes or values.
- A thread without a reactor that waits for shared memory notices `stop()` after 0.1 s instead of 1.
- `OffloadPool::run()` and `AsyncFile` gave memory back on the wrong thread now and then, so that new memory was taken.
- `co_await yield()`: a long computation lets the others of its thread have a turn.
- `Logger`: messages like `std::format`, 8 ns for the thread that logs. `RotatingFile`.
- Restarting a server with io_uring lost the connections of the first milliseconds: the system went on accepting them for the
  one that had ended.
- Threads with `set_busy_poll()` that have to share a CPU sleep instead, for a tenth of a second at a time. Their timers
  were late by milliseconds.
- epoll: timers are late by 4 µs instead of 54 where the system can do that, and a server sleeps with one timer in the
  kernel for all: 0.1 µs less for each request. `epoll_pwait2()` is not needed any more.
- WebSocket: 16 KB there and back 5.7 → 4.9 µs, 64 bytes 2.96 → 2.73 µs.
- `SHMPublisher` and `SHMSubscriber`: one process tells many, 49 ns from one to the other. `SHMBroadcastSource` and
  `SHMBroadcastSink` for pipelines.
- `SHMSender` and `SHMReceiver`: messages of any length between two processes, written and read in place, 49 to 55 ns
  from one to the other. `SHMBytesSource` and `SHMBytesSink` for pipelines.
- `SHMChannel` goes on when a process was killed while it sent or read a message. It stopped for ever before. It also has
  `send_batch()` and `try_recv_batch()`, and `create()` fails if there is not enough shared memory, instead of a signal
  later. The layout has changed: all processes need this version.
- From stage to stage: a coroutine that is woken by its own thread no longer goes through `post()`, one that waits alone
  is in no list, and a reactor with `set_busy_poll()` looks at a channel itself. One item through 4 stages: one thread
  334 → 167 ns, `chain()` 167 → 83 ns, four threads that poll 2.2 → 0.55 µs, p99 8 → 0.6–2.5 µs. In exchange a stream
  through threads that poll it takes 48–51 ns per item, and before 57–110.
- New in `Reactor`, with defaults for own reactors: `run_soon()`, `run_soon_from_any()`, `cancel_soon()`, `prefers_to_look()`.
- Coroutines use the memory of those that have ended, in each thread: `TaskGroup` 59 → 33 ns per task, `SagaOrchestrator`
  66 → 38 ns; HTTP/2 and gRPC with coroutines, `TcpStream`, `UnixSocket` and stages that are coroutines allocate nothing
  for them. Not in builds with a sanitizer. `QBUEM_NO_RECYCLER` turns it off.
- `AsyncChannel` on ARM: filled with 1000 values and emptied 13 → 7.4 ns per value, streams through pipelines 6 to 13 %
  faster (Apple M). On x86-64 nothing changes.
- `SpscChannel`: 14 → 4.2 ns in one thread, 17–24 → 6.3 ns per value between two. New: `SpscQueue`, for threads that never
  sleep, and `send_batch()` and `try_recv_batch()` that cost little more than for one value, also in `AsyncChannel`.
- io_uring: no read that must fail before each wait, and WebSocket connections stop reading when the socket is empty, as
  with epoll. `Reactor::last_look()` is new, with a default for own reactors.
- `with_timeout()` and `with_stop()` take what `recv()` and `send()` of channels return. `SagaStep::undo` gets the result
  of its step. `ITransport::try_read()` reads without waiting; own transports have a default that says it is not supported.
- `App::stopping()`: a `std::stop_token` for handlers that wait for long, such as streams of events. They held up the end of
  the server for 5 seconds before, and were then abandoned.
- `TickHistogram` and `StageMetrics` have 8 buckets for each doubling: a percentile is at most an eighth too high. With 8
  buckets in all, 200 µs were reported as 500. Their constants `kBounds`, `kBuckets` and `kBucketBounds` are gone.
- Fixed: on Linux about one connection in a million was refused, although the server listened. `TCP_DEFER_ACCEPT` is the
  reason, a server of plain sockets does the same with it. `App` no longer sets it; new connections take as long as before.
- Fixed: `App::listen()` after a `stop()` could end by itself, at once or after the time limit of that `stop()`: if a request
  or a WebSocket had not come to its end in time, if a handler was still waiting, or after a second `stop()`. A `stop()`
  between two calls of `listen()` is for the next one, and `stopping()` says so. An `Acceptor` could take one `stop()` for two.
- Fixed: a handler of a `MessageBus` could be called once more after `Subscription::cancel()`.
- The programs in `examples/` are run by CI, with requests and with sanitizers. Before, they were only compiled: some
  crashed at the end, leaked, or printed something other than what they claimed, and the events of `game_server` and
  `trading_platform` never reached a browser.
- `ConcurrentHashMap::put()` and `try_put()` copy a key only when it is new. To change the value of a text key 59 → 29 ns.
- `App` takes 0.1 µs less for a request over one connection (3.13 → 3.02 µs there and back, Linux, loopback). Fields that are
  not there are not searched for, the parser does not build itself anew for each request, and `recv()`, `send()` and
  `epoll_wait()` are no cancellation points, for which glibc takes 14 ns each in a program with threads.
- `HttpParser` looks at each byte of a header once: 703 bytes 361 → 140 ns, 28 bytes 39 → 29 ns. A version that is not
  `HTTP/` and two digits is answered with 400, no longer with 505.
- `SmartCache::get()` with a time limit 61 → 44 ns. `TimerWheel::next_expiry_ms()` keeps its answer.
- `tests/allocation_test.cpp` fixes how often each feature allocates.
- Compressing a response and serving a file no longer allocate (2 and 1 before); `ScatterGatherAction` allocates 2 times per item, not 3
- Bitmaps look at eight cells at a time: a box of 16×16 is counted in 23 instead of 57 ns
- Slower than before: `try_send()` with `try_recv()` on one thread (3.7 → 6.6 ns), channels between two threads
  that never pause (11–13 → 23–27 ns), `SmartCache` with one thread (17–22 → 24 ns), numbers from `ConfigManager`
  (5.6 → 9.3 ns). The old versions were quicker because they lacked a check or had a race.

### Documentation
- Written anew and much shorter. The examples are compiled by CI; before, 233 of 306 did not compile. Pages that
  described features which do not exist, and numbers that could not be reproduced, are gone.

---

## [2.1.0] — Extensible Entity framework (additive)

Backwards-compatible (additive). A thin, reusable **entity** layer that both
games and web/SaaS servers want, built entirely on top of **qbuem-json** — the
zero-dependency core is untouched.

### Added
- `entity/entity_router.hpp` — `qbuem::entity::EntityRouter`. An entity is just a
  plain struct registered with `QBUEM_JSON_FIELDS(T, ...)` (so it already has JSON
  + CBOR); there is **no base class and no vtable**. The router adds the
  cross-project reuse layer:
  - `on<T>(name, handler)` — extensible registry: register your own entity types
    by name; adding a type never edits a central enum/variant.
  - `encode<T>(e)` — a self-describing envelope (`[u16 name_len][name][CBOR]`)
    you can put on a socket, an `SHMChannel` (as bytes), a save file, or a DB
    blob.
  - `dispatch(bytes)` — reads the type tag and routes to the typed handler;
    `noexcept`, contains qbuem-json's parse exceptions at the untrusted-bytes
    trust boundary (unknown type / malformed bytes → `false`, never throws).
  - `EntityId` (opaque `uint64_t`), `type_name<T>()`, `registered_count()`.
- `examples/12-saas/entity/entity_example.cpp` — one pattern covering game
  entities (`Weapon`/`Monster`/`Character`) and web entities (`User`/`Order`):
  JSON I/O, a heterogeneous tagged stream encode→dispatch, and boundary-safety
  checks. Doubles as a self-test (8/8 PASS).

### Notes
- **Opt-in:** the whole header is guarded by `#if __has_include(<qbuem_json/…>)`,
  so a build without qbuem-json compiles it away — the zero-dependency contract
  for the core is preserved. For single-type / human-readable I/O use qbuem-json
  directly (`qbuem::write` / `qbuem::read<T>`); this layer is for tagged,
  polymorphic entity *streams*.
- Verified: macOS Release build + the example (8/8 PASS), gcc 13 `-Werror`,
  clang-tidy-18.

---

## [2.0.0] — Remove redundant pipeline surface (breaking)

**BREAKING.** Deletes the over-engineered / redundant pipeline APIs outright
(rather than deprecating them). No additions; consumers pinned to 1.x are
unaffected (this is a major bump).

### Removed
- `pipeline/pipeline_factory.hpp` (`PipelineFactory`) — use `StaticPipeline` or
  `PipelineGraph` built in code.
- `pipeline/migration.hpp` (`MigrationAction`, `DlqReprocessor`) — use a plain
  `Action<Old,New>` transform stage; `DeadLetterQueue` for re-drive.
- `pipeline/stream_ops.hpp` (`stream_throttle`/`stream_debounce`/
  `stream_tumbling_window`) — use `ThrottleAction`/`DebounceAction`
  (`event_actions.hpp`) and `WindowedAction`.
- `pipeline/stateful_window.hpp` (`StatefulWindow`, `make_tumbling_window`,
  `make_counting_window`) — use `WindowedAction` + `TumblingWindow`.
- `pipeline/subpipeline_action.hpp` (standalone) — duplicate of the
  `SubpipelineAction` in `message_bus.hpp`; that one remains. Resolves a latent
  ODR hazard.
- `SloObserver` / `LoggingSloObserver` from `pipeline/slo.hpp` (zero consumers) —
  use `PipelineObserver` (`observability.hpp`). The rest of `slo.hpp`
  (`SloConfig`, `LatencyHistogram`, `ErrorBudgetTracker`) is unchanged.
- The four corresponding `examples/05-pipeline/` demos (factory, stream_ops,
  stateful_window, subpipeline_migration). Canonical examples remain (`fanout`,
  `windowed_action`, `07-resilience/resilience`).

The umbrella `qbuem_stack.hpp` no longer pulls `stateful_window.hpp`. See
`docs/consolidation.md`. Verified: macOS Release/ASan/UBSan/TSan, gcc 13.3
`-Werror`, clang-tidy-18.

---

## [1.9.0] — SaaS readiness + v1 finalization

Backwards-compatible (additive). This release wraps up the **v1** line: it is
SaaS-ready behind an edge TLS terminator, and subsequent changes are hotfix-only.
All new surface is zero-dependency.

### Added
- **External-IdP auth (RS256 / JWKS).** `middleware/rs256_verifier.hpp`:
  `parse_jwks()` + `Rs256JwtVerifier : ITokenVerifier` — `alg`-pinned (rejects
  `none`/`HS256` downgrade), `kid` selection, `exp`/`nbf`, and optional
  `expect_issuer()`/`expect_audience()` (RFC 8725). Drops into `bearer_auth()`.
- **Native RSA verify.** `crypto/rsa.hpp`: zero-dependency
  `rsa_pkcs1_v15_sha256_verify` (RFC 8017), verify-only.
- **Per-tenant quota.** `middleware/quota.hpp`: fixed-window request budget keyed
  by tenant (`X-Auth-Sub`/`X-Tenant-Id`), plan-tier overrides, `X-Quota-*` headers.
- **OTLP/JSON span export.** `tracing/otlp_exporter.hpp`: `encode_otlp_traces_json`
  + `OtlpHttpExporter` (background flush thread, injected transport) behind the
  `SpanExporter` port.
- **HTTP/2 SETTINGS negotiation + flow control** (RFC 7540 §6.5/§6.9) in
  `Http2Handler`; `send_data` enforces the send window. (Still Experimental /
  not socket-wired.)
- `Hs256JwtVerifier` alias; `examples/12-saas/` (RS256 auth, quota, OTLP).

### Changed
- The umbrella `qbuem_stack.hpp` now exposes the SaaS surface (middleware: auth,
  quota, rate-limit, CORS, security, request-id; `crypto/rsa`; OTLP exporter) —
  previously no `middleware/*` was reachable from the umbrella.
- README maturity matrix updated (RS256/JWKS, quota, OTLP, h2 flow control).

### Deprecated
- `SloObserver` / `LoggingSloObserver` (zero consumers) — use `PipelineObserver`.
  See `docs/consolidation.md` for the full canonical-vs-redundant map and the v2
  removal plan (`PipelineFactory`, `migration`, duplicate windowing/stream ops).

### Fixed
- `base64.hpp` `-Werror` unused-variable/parameter in the AVX2 stub + non-NEON
  `encode_impl` path (surfaced once the umbrella pulled it into the gcc library TU).

---

## [1.8.2] — Correctness + CI hardening

No API change.

### Fixed
- **`App::ws()` upgrade handoff use-after-free (kqueue/epoll).** When a WebSocket
  upgrade was handed off to the per-reactor `WsServer`, the App cancelled its own
  read registration (`unregister_event`) before calling `serve_connection`. On
  kqueue/epoll that destroys the currently-executing read-callback closure
  **synchronously**, releasing its captured `ConnCtx` `shared_ptr`; when that was
  the last reference, `ctx->buf` — the backing store for the request's header
  `string_view`s — was freed before the `WsServer` read `Sec-WebSocket-Key` /
  `Sec-WebSocket-Version`, producing a spurious **`400 Bad Request`** (observed
  on macOS; latent on Linux). Fixed by pinning `ConnCtx` with a local strong
  reference across the handoff and **deferring `ctx->buf.erase()`** until after
  the upgrade path is ruled out (so the header views stay valid through
  `serve_connection`). Verified end-to-end (HTTP + WS on one port) on macOS
  (kqueue, Release/ASan/UBSan/TSan) and Linux (io_uring, GCC 13).

### Changed (CI / tooling — no library impact)
- **clang-tidy** is green again: the six `modernize-avoid-c-arrays` findings in
  `ws_server.hpp`, `websocket_handler.hpp`, and `shm_bus.hpp` are converted from
  C-style arrays to `std::array`.
- **Fuzz smoke** links again: the `http_parser` target no longer pulls in
  `src/http/response.cpp` (which transitively referenced `Reactor::current()`
  from the SSE write awaiter); the parser fuzzer only needs `parser.cpp` +
  `request.cpp`.
- **Benchmark job** no longer fails the run when a single benchmark exceeds the
  shared-runner time budget: each benchmark gets a 240 s timeout that emits a CI
  warning instead of a hard failure (a crash still fails the job).

---

## [1.8.1] — CI publishes benchmark numbers (x86_64 + aarch64)

No API change.

### Changed
- The CI benchmark job is now a **matrix** (`linux-x86_64` + `linux-aarch64`) that
  **publishes the measured numbers**: full per-benchmark output is written to the
  run's **Job Summary**, printed in the log, and uploaded as `benchmarks-<arch>`
  **artifacts** — so current per-architecture **server** baselines are always
  visible on the Actions run page (alongside the local M1 baseline in
  `bench/RESULTS.md`). Still a build+run health gate; hardware-dependent
  thresholds are not asserted.

### Verification
Final production-readiness sweep on the Stable surface: `-Werror` (Debug +
Release), `ctest` green, full **ASan + UBSan** and **ThreadSanitizer** suites
green. See [`docs/production-checklist.md`](docs/production-checklist.md).

[1.8.1]: https://github.com/qbuem/qbuem-stack/releases/tag/v1.8.1

## [1.8.0] — Proof: committed benchmarks + CI smoke + production checklist

No API change — turns performance *targets* into *measured, tracked* numbers and
adds operational docs.

### Added
- **`bench/RESULTS.md`** — real, reproducible benchmark numbers with the exact
  measurement environment (Apple M1 Pro baseline) and a how-to-reproduce; the
  README perf table now shows these measured numbers (not unsourced targets).
- **CI `bench-smoke` job** — builds every benchmark `Release` and runs it, so a
  crash/hang/build-break surfaces (hardware-dependent thresholds are not asserted).
- **`docs/production-checklist.md`** — real resource limits, timeouts,
  back-pressure behavior, and shutdown semantics for the Stable modules
  (completes the v1.7 milestone), plus a pre-deploy checklist.
- README documents `qbuem-game` as the flagship real-world consumer.

[1.8.0]: https://github.com/qbuem/qbuem-stack/releases/tag/v1.8.0

## [1.7.1] — MessageBus zero-copy publish fast path

### Changed
- **`MessageBus`** holds its per-topic subscriber list as an immutable RCU
  snapshot (`shared_ptr<const vector<Sub>>`). `publish` / `try_publish` now take
  an **O(1) snapshot** (one refcount bump) and iterate it without holding the
  lock across `co_await` — eliminating the previous per-message copy of every
  subscriber's `std::function` into two freshly-allocated vectors. Writers
  (`subscribe`/`unsubscribe`) copy-on-write. No API change; verified race-free
  under ThreadSanitizer (concurrent publish + subscribe/unsubscribe).

[1.7.1]: https://github.com/qbuem/qbuem-stack/releases/tag/v1.7.1

## [1.7.0] — `App::ws()` — WebSocket on the same App/port

### Added
- **`App::ws(path, handlers)`**: register a high-level WebSocket endpoint that is
  served on the **same port** as the App's HTTP routes — no hand-wiring of the
  upgrade handshake. A matching `Upgrade: websocket` request is upgraded and
  driven by a non-blocking `WsServer` (`on_open`/`on_message`/`on_close`/
  `on_error`, back-pressured send, heartbeat, fragmentation reassembly).
  - Threading: each connection is served on the reactor thread that accepted it,
    via a per-reactor `WsServer` for the route (shared-nothing → callbacks are
    race-free). Rooms/broadcast are therefore **per-reactor**; for whole-server
    broadcast run the App single-reactor (`App{1}`) or use a standalone
    `WsServer`. Verified end-to-end (HTTP + WS on one port) under ASan/UBSan.

[1.7.0]: https://github.com/qbuem/qbuem-stack/releases/tag/v1.7.0

## [1.6.0] — Documentation truth pass

No API or behavior change — a documentation-only release that makes the docs
match the actual implementation.

### Changed
- Rewrote `README.md` and `docs/roadmap.md` to describe only what exists at this
  version; added a **feature-maturity matrix** (Stable / Experimental /
  Codec-only) so consumers know what to build on.
- Cleaned `version.hpp` history to list only real, tagged releases.
- Added this `CHANGELOG.md`.

### Removed
- Docs describing features that are **not implemented** (TLS, PCIe/VFIO, RDMA,
  NVMe passthrough, eBPF, AF_XDP, Windows/RIO) or that were future proposals /
  historical strategy notes. These are out of scope for the zero-dependency core.

---

## [1.5.0] — Precise fixed-timestep ticking

### Added
- **`TickLoop`** (`core/tick_loop.hpp`): drift-free, absolute-deadline tick
  scheduler with deterministic catch-up of missed ticks (bounded by
  `max_catchup`; a `f(seed, tick)` simulation never silently skips), and
  zero-allocation jitter + work latency histograms (p50/p99/p99.9) readable from
  a monitoring thread. Two drive modes: `advance(now)` (reactor coroutine /
  manual / synthetic-clock testable) and `run_pinned()` (dedicated thread,
  nanosleep + busy-spin for sub-millisecond loops).
- **`TickScheduler`** (`core/tick_scheduler.hpp`): high-level multi-rate systems
  (`every`/`phase`/`order`), deterministic `(seed, tick)` splitmix64 RNG,
  pause / time-scale / single-step + render-interpolation `alpha()`, and
  per-system work metrics + an overrun watchdog.

### Fixed
- Data race in the cross-thread tick `stats()` path (now atomic-only). Verified
  under ThreadSanitizer + ASan + UBSan.

---

## [1.4.1] — HTTP server-push streaming

### Added
- HTTP SSE / chunked **flush-on-suspend**: a handler can flush bytes
  mid-coroutine (before it returns) for true server-push / streaming responses.

---

## [1.4.0] — Object spatial index

### Added
- **`SpatialGrid<T>`** (`buf/spatial_grid.hpp`): a uniform-grid object spatial
  index for Area-of-Interest / broad-phase neighbor queries — `insert` / `move`
  / `remove` and query-in-radius.

---

## [1.3.0] — Generation pool

### Added
- **`GenerationPool`** (`buf/generation_pool.hpp`): ABA-safe, generation-tagged
  object pool with `emplace` / `destroy` / `for_each_live` for stable-handle
  entity storage.

---

## [1.2.0] — Misuse-resistant crypto + ergonomics

### Added
- **`crypto/secretbox.hpp`**: `seal_easy` / `open_easy` (AEAD with an
  auto-generated random nonce — removes the nonce-reuse footgun) and
  `password_hash` / `verify_password` (PBKDF2 with a self-describing PHC string).
- **`crypto/jwt.hpp`**: zero-dependency HS256 `encode_jwt_hs256` /
  `verify_jwt_hs256` with a strict `alg` check (rejects `alg=none` and
  asymmetric downgrade) + constant-time signature compare.
- **`middleware/jwt_verifier.hpp`**: `HmacJwtVerifier` — drop-in JWT auth (no
  OpenSSL needed).
- **`io/buffered_reader.hpp`**: `BufferedReader` with `read_until` / `read_line`.
- **`TcpStream::write_all` / `read_exact`** — short-I/O-safe helpers.

### Fixed
- App write paths (`write_all` / `writev_response` / `send_file_body`) no longer
  truncate responses on `EAGAIN` (accepted sockets are non-blocking); macOS
  `sendfile` no longer busy-spins.
- `CircuitBreaker` Closed-state record path is now lock-free.
- Bounded the DNS resolver's concurrent thread count.

---

## [1.1.0] — High-level WebSocket server + high-concurrency hardening

### Added
- **`WsServer` / `WsConnection`** (`server/ws_server.hpp`): a non-blocking,
  reactor-driven, high-concurrency WebSocket server — connection registry, named
  rooms + broadcast, per-connection context, bounded back-pressure send queue,
  heartbeat ping/pong dead-peer detection, fragmentation reassembly, strict
  RFC 6455 framing, UTF-8 validation, close handshake, and a pre-upgrade
  slowloris timeout. Built atop the existing `WebSocketHandler` codec.

### Fixed / Hardened (high-concurrency audit)
- gRPC length-prefix 64-bit overflow guard.
- HTTP/2 DoS limits: Rapid Reset (stream-erase + RST rate-limit),
  `MAX_CONCURRENT_STREAMS`, DATA/CONTINUATION caps, HPACK varint overflow.
- RUDP reorder-window bound; PBKDF2 iteration cap; `SHMBus` topic-name
  use-after-free fix; `Arena` size-overflow guard.
- `TimerWheel::next_expiry_ms()` is now O(1) (was O(active timers) per poll).
- Idempotency store capacity bound; pipeline stream-op busy-spin removal.

---

## [1.0.0] — First public stable release

The consolidated, first tagged/published baseline (SemVer 1.x).

### Highlights
- **Async core**: C++23 coroutine `Task<T>`, per-core reactor
  (`io_uring`/`epoll`/`kqueue`), multi-core `Dispatcher` with graceful drain,
  `OffloadPool` for blocking work, zero-allocation `Arena` /
  `FixedPoolResource`, `TimerWheel`, `MicroTicker`.
- **HTTP/1.1 `App` server**: SIMD parser, radix-tree router, middleware,
  keep-alive, `serve_static`, `sendfile`, health/metrics endpoints; curl-free
  `fetch` client.
- **Pipelines**: Static / Dynamic (hot-swap) / Graph (DAG), channels, batching,
  windows, resilience (retry / circuit breaker / DLQ / saga / canary).
- **IPC**: `SHMChannel`, `SHMBus`, futex sync — zero-copy cross-process.
- **Crypto**: SHA/HMAC/HKDF/PBKDF2/ChaCha20-Poly1305/AES-GCM/Base64/CSPRNG,
  SIMD JWT parser; opt-in `QBUEM_ENABLE_NATIVE_CRYPTO` hardware SHA-2/AES.
- **Net / IO / buffers / middleware / tracing / config**: TCP/UDP/Unix sockets,
  scatter-gather I/O, spatial bitsets, HTTP middleware, W3C tracing, config +
  `Secret<T>`.

### Hardened (2026-06 audit)
- Full TSan / ASan / UBSan CI across Linux x86_64, Linux ARM64, macOS aarch64.
- Pipeline / action worker-coroutine lifetime use-after-free fixes.
- SHM attacker-trust validation; misuse-resistant AEAD.

[1.6.0]: https://github.com/qbuem/qbuem-stack/releases/tag/v1.6.0
[1.5.0]: https://github.com/qbuem/qbuem-stack/releases/tag/v1.5.0
[1.4.1]: https://github.com/qbuem/qbuem-stack/releases/tag/v1.4.1
[1.4.0]: https://github.com/qbuem/qbuem-stack/releases/tag/v1.4.0
[1.3.0]: https://github.com/qbuem/qbuem-stack/releases/tag/v1.3.0
[1.2.0]: https://github.com/qbuem/qbuem-stack/releases/tag/v1.2.0
[1.1.0]: https://github.com/qbuem/qbuem-stack/releases/tag/v1.1.0
[1.0.0]: https://github.com/qbuem/qbuem-stack/releases/tag/v1.0.0
