# With qbuem-json, qbuem-db and qbuem-auth

This library depends on nothing, so three things are missing on purpose: JSON for your types, drivers for databases, and logins. There is a library for each. They are made for each other, but none of them needs all the others:

```mermaid
%% title: An arrow means "uses". qbuem-json stands alone
flowchart LR
  you([Your program]) --> j[qbuem-json]
  you --> a[qbuem-auth]
  you --> d[qbuem-db]
  you --> s
  a --> s[qbuem-stack]
  d --> s
  a --> o[(OpenSSL)]
  d --> o
  d --> q[(SQLite)]
```

| Library | gives you | needs | Where it fits in here |
| :-- | :-- | :-- | :-- |
| [qbuem-json](https://github.com/qbuem/qbuem-json) | structs from JSON and back | nothing | in handlers, and as the format of an `EntityRouter` |
| [qbuem-db](https://github.com/qbuem/qbuem-db) | PostgreSQL, MySQL, SQLite, Redis | OpenSSL for TLS, SQLite only for its driver | behind `IConnectionPool`, in handlers and in stages of a pipeline |
| [qbuem-auth](https://github.com/qbuem/qbuem-auth) | logins with Google and others, sessions, tokens | OpenSSL for the logins | a middleware, and two routes for each provider |

The code of this chapter is from one program with all four, tried on macOS. This repository cannot compile it in its own tests, because it must not need the others.

## In your project

```cmake
include(FetchContent)
FetchContent_Declare(qbuem_stack GIT_REPOSITORY https://github.com/qbuem/qbuem-stack.git GIT_TAG v4.0.0)
FetchContent_Declare(qbuem_json  GIT_REPOSITORY https://github.com/qbuem/qbuem-json.git  GIT_TAG v2.0.1)
FetchContent_Declare(qbuem_db    GIT_REPOSITORY https://github.com/qbuem/qbuem-db.git    GIT_TAG v3.0.0)
FetchContent_Declare(qbuem_auth  GIT_REPOSITORY https://github.com/qbuem/qbuem-auth.git  GIT_TAG v2.0.0)
FetchContent_MakeAvailable(qbuem_stack qbuem_json qbuem_db qbuem_auth) # the stack first: the others take that one

target_link_libraries(notes PRIVATE
  qbuem-stack::qbuem qbuem_json::qbuem_json qbuem-db::sqlite3_driver qbuem-auth::auth)
```

These versions belong together. qbuem-json 2.0.0 works as well, but builds its tests and benchmarks inside your project unless you set `QBUEM_JSON_BUILD_TESTS` and `QBUEM_JSON_BUILD_BENCHMARKS` to `OFF`.

## The way of a request

```mermaid
%% title: POST /notes. While the database works, the thread serves others
sequenceDiagram
  participant B as Browser
  participant A as App
  participant S as session_auth
  participant H as Handler
  participant D as Pool, driver
  B->>A: POST /notes, cookie, JSON
  A->>S: before the handler
  alt no valid session
    S-->>B: 401
  else it is Ada
    S->>H: X-Auth-Sub: ada
    H->>H: read(body): JSON to Note
    H->>D: co_await store(pool, note)
    D-->>H: the note with its number
    H-->>B: 201, write(note)
  end
```

## JSON

A struct is enough; there is nothing to register:

<!-- cpp: skip, needs qbuem-json -->
```cpp
#include <qbuem_json/qbuem_json.hpp>

struct Note {
  int64_t id = 0;
  std::string owner;
  std::string text;
};

app.post("/notes", [pool](const Request &req, Response &res) -> Task<void> {
  Note n;
  try {
    n = qbuem::read<Note>(req.body());
  } catch (const qbuem::json::parse_error &e) {
    res.status(400).body(e.what()); // with line and column
    co_return;
  }
  n.owner = req.attribute("X-Auth-Sub"); // who it is says the session, not the client
  const auto stored = co_await store(*pool, std::move(n));
  if (!stored) {
    res.status(503).body("Please try again.");
    co_return;
  }
  res.status(201).header("Content-Type", "application/json").body(qbuem::write(*stored));
});
```

`read()` leaves members that are not in the JSON at their defaults, and `read_strict()` refuses if one is missing. `co_await` is not allowed in a `catch`, so the handler answers there and ends.

**In shared memory do not use JSON.** Both sides are programs of yours: a struct is copied as it is, without being written and read. If messages of several types go through one stream, there is the `EntityRouter`, and this is how it speaks JSON:

<!-- cpp: skip, needs qbuem-json -->
```cpp
struct Json {
  template <typename T> static void write(std::string &out, const T &v) { out += qbuem::write(v); }
  template <typename T> static bool read(std::string_view bytes, T &v) {
    try {
      v = qbuem::read<T>(bytes);
      return true;
    } catch (const std::exception &) {
      return false; // damaged: dispatch() says so
    }
  }
};

entity::EntityRouter<Json> router;
router.on<Note>("note", [](const Note &n) { show(n); });
router.dispatch(router.encode(Note{.text = "hello"}));
```

## Databases

All drivers have the interfaces of [chapter 8](08-db-tracing-config.md#databases). The pool is made before the server starts, in a coroutine, because connecting has to wait:

<!-- cpp: skip, needs qbuem-db -->
```cpp
#include <qbuem/db/sqlite3_driver.hpp> // or postgresql_driver.hpp, mysql_driver.hpp

std::unique_ptr<db::IConnectionPool> open_database(const std::string &dsn) {
  std::unique_ptr<db::IConnectionPool> pool;
  Dispatcher starting(1);
  starting.spawn([](Dispatcher &d, const std::string &where, std::unique_ptr<db::IConnectionPool> &out) -> Task<void> {
    auto made = co_await db::make_sqlite_driver()->pool(where, {.max_size = 8});
    if (made) out = std::move(*made);
    d.stop();
  }(starting, dsn, pool));
  starting.run(); // until stop()
  return pool;
}
```

One pool serves all threads of the `App`. A function that stores something is a coroutine:

<!-- cpp: skip, needs qbuem-db -->
```cpp
Task<Result<Note>> store(db::IConnectionPool &pool, Note n) {
  auto conn = co_await pool.acquire(); // waits while all are in use, and goes back by itself
  if (!conn) co_return unexpected(conn.error());
  const db::Value values[] = {n.owner, n.text};
  auto rows = co_await (*conn)->query("INSERT INTO notes (owner, text) VALUES ($1, $2) RETURNING id", values);
  if (!rows) co_return unexpected(rows.error());
  const db::IRow *row = co_await (*rows)->next();
  if (row == nullptr) co_return unexpected(std::make_error_code(std::errc::io_error));
  n.id = row->get("id").get<int64_t>();
  co_return n;
}
```

**The same function is a stage of a pipeline**, because it is `Task<Result<Out>>(In)`:

<!-- cpp: skip, needs qbuem-db -->
```cpp
auto notes = PipelineBuilder<Note>{}
                 .add<Note>(checked)
                 .add<Note>([pool](Note n) { return store(*pool, std::move(n)); }, {.min_workers = 8})
                 .with_sink(Published{})
                 .build();
```

Take as many workers as the pool has connections: more would only wait for one. If the database gets slow, the channel before this stage fills, `push()` waits, and nothing is lost: [Back-pressure](14-concepts.md#channels-and-back-pressure).

In [the service of chapter 13](13-web-to-worker.md) this is the place of `store`: only the core knows the database, and the web process has no password for it.

## Logins

<!-- cpp: skip, needs qbuem-auth -->
```cpp
#include <qbuem/auth/oauth.hpp>
#include <qbuem/auth/session.hpp>

const std::string secret = std::getenv("AUTH_SECRET"); // openssl rand -hex 32, the same for all servers
auto tokens = std::make_shared<auth::Tokens>(auth::Tokens::create(secret, {.access_lifetime = std::chrono::hours(12)}).value());
auto google = auth::oauth::Login::create(auth::oauth::google(), auth::oauth::Client::from_env("google"), secret).value();

google.mount(app, "/auth/google", [tokens](Result<auth::oauth::LoggedIn> who, const Request &, Response &res) -> Task<void> {
  if (!who) {
    res.status(401).body("That did not work. Please try again.");
    co_return;
  }
  auth::begin_session(res, *tokens, {.sub = who->user.provider + ':' + who->user.provider_id});
  res.status(303).header("Location", "/");
});
app.use("/notes", auth::session_auth(tokens)); // others get 401, and requests of other sites 403
```

```mermaid
%% title: A login. The password stays with the provider, the session is a cookie that scripts cannot read
sequenceDiagram
  participant B as Browser
  participant A as Your server
  participant G as Provider
  B->>A: /auth/google/login
  A-->>B: go to the provider, with a cookie
  B->>G: name, password
  G-->>B: back to /callback, with a code
  B->>A: /auth/google/callback
  A->>G: code and secret, over TLS
  G-->>A: who it is
  A-->>B: session cookie
```

Sessions are tokens: nobody has to look them up, and they are good until they expire. So the web process can check them without the database, and without asking the core.

The logins of qbuem-auth have been tested against a provider made for the tests, not against the real ones: try each that you use.

## https for clients

This library has no TLS. Both qbuem-auth and qbuem-db bring one with OpenSSL, for themselves and for you:

<!-- cpp: skip, needs qbuem-auth -->
```cpp
#include <qbuem/auth/tls.hpp> // link to qbuem-auth::tls. In qbuem-db: qbuem/db/tls.hpp and qbuem-db::tls

const auto tls = auth::TlsContext::client(); // reads the certificates of the system: once for the program
FetchClient client;
client.set_tls(auth::tls_connector(*tls));
auto r = co_await client.request("https://example.com/").send();
```

For your own server put a proxy in front that ends TLS.

## Which thread does what

| | Thread | Why |
| :-- | :-- | :-- |
| JSON | that of the handler | microseconds: the way to another one takes longer |
| PostgreSQL, MySQL, Redis | that of the handler | the driver speaks through the reactor and never blocks |
| SQLite | short reads here, the rest in threads of the driver | SQLite itself blocks |
| tokens, sessions | that of the handler | about 1 µs |
| logins | that of the handler | waits for the provider through the reactor |

So none of them needs an `OffloadPool`. Only a JSON document of many megabytes does.

## Begin

1. Take [`order_service`](13-web-to-worker.md) and replace its small `json.hpp` by qbuem-json.
2. Put `store()` with SQLite into its pipeline. It is a file and needs no server; the change to PostgreSQL later is the driver and the address.
3. Add `session_auth()` before the routes, and a login.
4. Read [Before production](../production-checklist.md).
