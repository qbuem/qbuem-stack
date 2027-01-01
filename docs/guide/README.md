# Guide

Each chapter says what a part is for and when not to use it, shows in diagrams how it works, and has examples to copy. Every C++ example in these pages is compiled by CI (`tool/check_docs.py`). Complete programs are in
[`examples/`](https://github.com/qbuem/qbuem-stack/tree/main/examples); CI builds them too. Details of
each function are in the comments of its header, and in the reference that Doxygen makes of them.

**Begin here**

- [Getting started](01-getting-started.md): build it, link to it, a first server
- [How it is built](00-architecture.md): the parts, and which one for which task
- [Concepts](14-concepts.md): event loops, coroutines, back-pressure, rings without locks, shared memory, explained from the beginning
- [From the web to the core](13-web-to-worker.md): router, reactor, pipeline and shared memory in one service, step by step
- [With qbuem-json, qbuem-db and qbuem-auth](15-together.md): JSON, databases and logins in the same service
- [Designing a system](16-architecture.md): monolith or services, message buses, what to decide beforehand
- [One shop, three shapes](21-shapes.md): the same program as a monolith, as processes with shared memory, and as services in containers
- [Modules that send each other events](17-modules.md): tell, ask, groups; one way in; small messages and large data
- [Modules in other processes](22-links.md): doors and links, lost connections, two versions at the same time, blobs
- [Several CPUs, several chips](23-several-cpus.md): fast and slow CPUs, one computation on all of them, order, one address for modules on many chips, their clocks
- [Requests that take long](19-long-work.md): states, back-pressure, tries, time limits, cancelling, crashes
- [When things go wrong](24-failures.md): full queues, services that are gone, no memory, exceptions; `retry()` and what is lost when
- [Who lives how long](25-lifetimes.md): who owns what, in which order to declare and to end, references and views
- [Orchestration](20-orchestration.md): of steps, and of programs with launchd, systemd, containers, Kubernetes
- [Is it enough for your project?](18-fit.md) By kind of project, and what has not been shown

**Main features**

- [Tasks and threads](02-core-and-async.md): coroutines, reactors, timers, blocking work, giving up
- [Pipelines](03-pipeline.md): channels, stages, graphs, retries, windows
- [Signals](12-signals.md): values with rates of their own, silence, recordings
- [Shared memory](11-shared-memory.md): messages, broadcasts, questions and answers between processes

**Servers and network**

- [HTTP, WebSocket, gRPC](04-http-and-server.md): the server, middlewares, the client
- [Network, files, serial lines](06-net-io-shm.md)
- [Cryptography and access](05-crypto-and-security.md): passwords, encryption, tokens
- [Settings, databases, tracing](08-db-tracing-config.md)

**Pictures and networks**

- [Neural networks on CPU, GPU and NPU](09-accelerators.md)
- [Pictures and video](10-video.md): cameras, files, filters, control and streams

**Parts**

- [Memory, containers, codecs](07-buffers-codecs-middleware.md)

And: [Performance](../performance.md), measured and with the cases where it is not good.
[Before production](../production-checklist.md).
