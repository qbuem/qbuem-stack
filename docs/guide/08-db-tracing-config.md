<!-- cpp-all:
namespace cfg = qbuem::config;
inline void post(std::string_view) {}
inline Task<Result<std::unique_ptr<db::IConnection>>> connect() { co_return nullptr; }
-->
# Settings, databases, tracing

## Settings

```cpp
int main() {
  cfg::ConfigManager settings;
  settings.set_default("server.port", 8080);
  if (auto r = settings.load_file("app.conf"); !r)
    std::cerr << "app.conf:" << settings.error_line() << ": " << r.error().message() << '\n';
  settings.load_env("APP_"); // APP_SERVER_PORT=9090

  auto port = settings.get<uint16_t>("server.port");
  if (!port) return 1; // missing, not a number, or too large
  auto key = settings.get_secret("api.key");
  if (key) std::cout << std::format("{}\n", *key); // never the value: use key->reveal()
}
```

The file has lines like `server.port = 8080`. What the program sets wins over the environment, that over the
file, that over the defaults, in whatever order they are loaded. `Secret` is overwritten when it ends; copies
that you make of it are not.

## Databases

This library has interfaces, a connection pool and a cache, but **no driver**. Those for PostgreSQL, MySQL,
SQLite and Redis are in [qbuem-db](https://github.com/qbuem/qbuem-db).

```cpp
Task<Result<int64_t>> count(db::IConnectionPool &pool) {
  auto conn = co_await db::PooledConnection::acquire(pool);
  if (!conn) co_return unexpected(conn.error()); // none within acquire_timeout_ms
  auto rows = co_await conn->get().query("SELECT count(*) FROM users");
  if (!rows) co_return unexpected(rows.error());
  auto row = co_await (*rows)->next();
  if (!row) co_return unexpected((*rows)->error());
  co_return row->get(0).get<int64_t>();
} // the connection goes back here
```

`next()` gives a null pointer after the last row, and also if the query fails half-way: `error()` tells which.

`db::ConnectionPool` makes a pool from any function that connects. It may be used from any thread; what a
coroutine waits for comes back to the thread where it waits.

## Tracing

```cpp
void set_up(App &app) {
  using namespace tracing;
  auto exporter = std::make_shared<OtlpHttpExporter>(
      [](std::string_view json) { post(json); }, // to the collector; may wait, throws if it failed
      OtlpHttpExporter::Config{.service_name = "orders"});
  auto &tracer = PipelineTracer::global();
  tracer.set_exporter(exporter);
  tracer.set_sampler(std::make_shared<ParentBasedSampler>(std::make_shared<ProbabilitySampler>(0.1)));

  app.use_async(http::make_trace_middleware()); // a span per request, within the trace of the caller
  app.get("/orders", [&tracer](const Request &req, Response &) -> Task<void> {
    Span span = tracer.start_span("load", "orders", "db", http::trace_context(req));
    span.set_attribute("table", "orders");
    co_return; // the span ends with its scope
  });
}
```

Without an exporter a span costs some 35 ns, with one and two attributes some 115 ns.

`LifecycleTracer` sends spans of a fixed size through shared memory to a collector of yours.
`TraceLogger` writes log lines with the name of the trace.

## Metrics

`App::metrics_endpoint()` shows the numbers of the server. For your own there is `PrometheusTextExporter`:

```cpp
void metrics(App &app, tracing::PrometheusTextExporter &m) {
  m.counter("orders", 1, tracing::PrometheusTextExporter::label("shop", "north"));
  app.get("/my-metrics", [&m](const Request &, Response &res) {
    res.header("Content-Type", "text/plain; version=0.0.4").body(m.export_text());
  });
}
```
