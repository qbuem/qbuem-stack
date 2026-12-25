<!-- cpp-all:
using namespace qbuem::middleware;
using namespace qbuem::http;
inline Task<std::string> load(std::string_view) { co_return ""; }
inline std::string next_price() { return "1"; }
struct HelloRequest { std::string name; };
struct HelloReply { std::string text; };
template <> struct grpc::Codec<HelloRequest> {
  static bool encode(const HelloRequest &m, std::string &out) { out = m.name; return true; }
  static bool decode(std::string_view in, HelloRequest &m) { m.name = in; return true; }
};
template <> struct grpc::Codec<HelloReply> {
  static bool encode(const HelloReply &m, std::string &out) { out = m.text; return true; }
  static bool decode(std::string_view in, HelloReply &m) { m.text = in; return true; }
};
-->
# HTTP, WebSocket, gRPC

`App` serves HTTP/1.1, HTTP/2 without TLS, WebSocket and gRPC on one port.

**The server has no TLS and no HTTP/3.** Put nginx, Envoy or a load balancer in front, which also protects from
much of what the Internet sends.

## Routes

<!-- cpp: App app; -->
```cpp
app.get("/users/:id", [](const Request &req, Response &res) {
  res.header("Content-Type", "text/plain").body("user " + std::string(req.param("id")));
});

app.post("/users", [](const Request &req, Response &res) -> Task<void> {
  const std::string id = co_await load(req.body());
  res.status(201).header("Location", "/users/" + id);
});

app.serve_static("/static", "./public"); // Last-Modified, ETag, ranges, sendfile()
```

Literal text wins over a parameter. A path that exists for other methods only gets 405. `HEAD` uses the
handler of `GET`. `Request` has `header()`, `query()`, `cookie()`, `form()`, `param()`; they give
views of what the client has sent, valid until the response is sent. Query and form values are **not**
percent-decoded.

An exception in a handler becomes a 500, or what `app.on_error()` makes of it.

## Large bodies, in and out

A body is collected before the handler starts, up to 1 MiB (`set_max_body_size()`, then 413).
`app.stream()` starts the handler with the header, for bodies of any size:

<!-- cpp: App app; -->
```cpp
app.stream(Method::Post, "/upload", [](const Request &req, Response &res) -> Task<void> {
  size_t size = 0;
  for (auto part = co_await req.read(); !part.empty(); part = co_await req.read()) size += part.size();
  if (!req.is_complete()) co_return; // the client has gone
  res.body(std::to_string(size));
});

app.get("/export", [](const Request &, Response &res) -> Task<void> {
  for (int i = 0; i < 1000 && res.is_stream_open(); ++i) {
    res.chunk("line " + std::to_string(i) + "\n");
    co_await res.flush(); // waits while the client is slow
  }
});
```

With HTTP/1 a client that has gone is only noticed when something is sent to it or read from it.

## Middlewares

They run for every request, or for a path and all below it, in the order in which they were added, before WebSockets
are opened too. Name the path in `use()` and do not compare `req.path()` yourself: `/%61dmin` is the same file as `/admin`.
Return `false` to stop: the response is what the middleware has written. Those of the library are in
`qbuem::middleware`.

<!-- cpp: App app; -->
```cpp
app.use(request_id());
app.use(cors({.allow_origins = {"https://app.example.com"}, .allow_credentials = true}));
app.use(rate_limit({.rate_per_sec = 50, .burst = 100, .trusted_proxies = 1}));
app.use(secure_headers());

app.use("/admin", [](const Request &req, Response &res) { // and everything below it
  if (req.attribute("X-Auth-Sub") == "root") return true;
  res.status(403);
  return false;
});

app.use_async([](const Request &req, Response &res, NextFn next) -> Task<bool> {
  const auto start = std::chrono::steady_clock::now();
  co_await next(); // the rest, and the handler
  res.header("Server-Timing", std::format("app;dur={}", (std::chrono::steady_clock::now() - start) / 1us));
  co_return true;
});
```

| | |
| :-- | :-- |
| `bearer_auth(verifier)` | tokens, see [chapter 5](05-crypto-and-security.md#tokens) |
| `rate_limit()`, `quota()` | per second, or per hour or day. Counted in this process: several servers count separately |
| `cors()`, `secure_headers()`, `csp()`, `hsts()` | |
| `require_json()`, `require_content_type()` | 415 for others |
| `compress(encoder)` | you bring the encoder, for example with zlib |
| `http::make_trace_middleware()` | [tracing](08-db-tracing-config.md#tracing) |

`trusted_proxies` says how many proxies of your own stand in front. Left at 0 behind a proxy, all clients
share one limit; too high, a client can invent its address.

## WebSocket

<!-- cpp: App app; -->
```cpp
app.ws("/chat", {
    .on_open = [](auto conn) { conn->send_text("welcome"); },
    .on_message = [](auto conn, WsMessage m) { conn->send_text(m.text()); },
    .on_close = [](auto conn, uint16_t code) {},
    .on_request = [](const Request &req, std::string &) { return req.header("Origin") == "https://app.example.com"; },
});
```

Browsers send cookies with WebSocket requests from **any** site: if you rely on cookies, check `Origin`.

Each thread of an `App` has its own server for the route, so rooms and `broadcast()` reach the connections of
that thread only. For all of them use `App app(1)`, or a `WsServer` of its own, which also has a type for
the data of each connection.

A client that does not read fills its queue; at the limit (`WsServerConfig`) it is disconnected.

Server-sent events are often enough, and simpler:

<!-- cpp: App app; -->
```cpp
app.get("/prices", [&app](const Request &, Response &res) -> Task<void> {
  SseStream sse(res);
  while (sse.is_open()) {
    co_await sse.send_async(next_price(), "price");
    if (!co_await with_stop(sleep(1000), app.stopping())) break; // the server ends
  }
});
```

`app.stop()`, SIGINT and SIGTERM let requests finish, for up to 5 seconds. A handler that waits for longer than that should
ask `app.stopping()`, as here: otherwise it holds up the end, and is then abandoned without its destructors.

## HTTP/2 and gRPC

Connections that begin with the HTTP/2 preface get HTTP/2, with the same routes. The client has to
know (`curl --http2-prior-knowledge`), or the proxy in front does. Server push and priorities are not
implemented. CI runs h2spec: 145 of 146 cases pass; an invalid preface is answered with an HTTP/1 error, on
purpose.

<!-- cpp: App app; -->
```cpp
grpc::Service greeter(app, "helloworld.Greeter");
greeter.unary<HelloRequest, HelloReply>("SayHello",
    [](const HelloRequest &req, grpc::Call &) -> Task<grpc::Outcome<HelloReply>> {
      co_return HelloReply{"Hello " + req.name};
    });
```

A method that never waits needs no coroutine: return the `grpc::Outcome` itself, which saves memory for each call.
Also `server_stream`, `client_stream` and `bidi`. Classes made by `protoc` work as they are; for other types
write a `grpc::Codec`. There is no gRPC client, no reflection, and no compression of messages.

## Client

```cpp
Task<void> order(FetchClient &client) {
  auto r = co_await client.request("http://10.0.0.7:8080/orders")
               .post()
               .header("Content-Type", "application/json")
               .body(R"({"id":1})")
               .timeout(500ms)
               .send();
  if (!r) std::cout << r.error().message();       // no answer
  else if (!r->ok()) std::cout << r->status();    // one that is not 2xx
}
```

It speaks HTTP/1.1. `FetchClient` keeps connections open; make one per thread. `fetch(url)` opens a connection
each time.

There is no https in this library, because it depends on no other. `set_tls()` takes a function that connects with the TLS library of your
choice, and all the rest works over it:

<!-- cpp-top: Task<Result<std::unique_ptr<ITransport>>> connect_with_tls(std::string host, uint16_t port); -->
<!-- cpp: FetchClient client; -->
```cpp
// Task<Result<std::unique_ptr<ITransport>>> connect_with_tls(std::string host, uint16_t port);
client.set_tls(connect_with_tls);   // it does the handshake, and checks the certificate and the name of the server
auto r = co_await client.request("https://api.example.com/orders").send();
```

## Limits and the end

<!-- cpp: App app; -->
```cpp
app.set_timeouts({.idle = 30'000, .read = 10'000, .write = 10'000}); // milliseconds
app.set_max_connections(10'000); // more get 503
app.health_check();              // /health
app.readiness_endpoint();        // /ready: 503 as soon as the server is stopping
app.metrics_endpoint();          // /metrics, for Prometheus
```

SIGINT or SIGTERM stop accepting, let requests finish for up to 5 seconds, and then `listen()` returns.

## Templates

::: v-pre
```cpp
void page() {
  TemplateEngine engine;
  const CompiledTemplate hello = engine.compile("<p>{{#if admin}}Hello {{name}}{{/if}}</p>");
  TemplateContext values;
  values.set("name", "<Ada>");
  values.set("admin", "yes"); // text that is not empty
  std::string out;
  hello.render(values, out); // <p>Hello &lt;Ada&gt;</p>
}
```
:::

Values are escaped for HTML text and quoted attributes; <code v-pre>{{{raw}}}</code> is not. There is no escaping
for scripts, styles or URLs.
