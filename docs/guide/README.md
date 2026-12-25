# Guide

Every C++ example in these pages is compiled by CI (`tool/check_docs.py`). Complete programs are in
[`examples/`](https://github.com/qbuem/qbuem-stack/tree/main/examples); CI builds them too. Details of
each function are in the comments of its header.

1. [Getting started](01-getting-started.md): build it, link to it, a first server
2. [Tasks and threads](02-core-and-async.md): coroutines, reactors, timers, blocking work, giving up
3. [Pipelines](03-pipeline.md): channels, stages, graphs, retries, windows
4. [HTTP, WebSocket, gRPC](04-http-and-server.md): the server, middlewares, the client
5. [Cryptography and access](05-crypto-and-security.md): passwords, encryption, tokens
6. [Network, files, shared memory](06-net-io-shm.md)
7. [Memory, containers, codecs](07-buffers-codecs-middleware.md)
8. [Settings, databases, tracing](08-db-tracing-config.md)
9. [Neural networks on CPU, GPU and NPU](09-accelerators.md)
10. [Pictures and video](10-video.md): cameras, files, filters, control and streams

And: [Performance](../performance.md), measured and with the cases where it is not good.
[Before production](../production-checklist.md).
