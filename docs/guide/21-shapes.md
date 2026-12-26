# One shop, three shapes

[Monolith or services](16-architecture.md) is about how to choose. This chapter shows both, with a program that you can start: [`shop`](../../examples/11-advanced-apps/shop/shop_example.cpp) takes orders, keeps the stock and sends mails. The same three modules run as one process, as three processes that share memory, or as three services that talk HTTP.

```sh
cmake -B build && cmake --build build --target shop_example
build/examples/shop_example          # starts all three shapes, asks each the same, and kills parts of it
```

## What stays and what changes

```mermaid
%% title: Orders knows two interfaces. What is behind them is decided when the program starts
classDiagram
  class Orders {
    place(order)
    pipeline
  }
  class Stock {
    reserve(), release()
    left()
  }
  class Mail {
    tell(event)
  }
  Orders --> Stock : asks
  Orders --> Mail : tells
  Stock <|-- Warehouse
  Stock <|-- StockShm
  Stock <|-- StockHttp
  Mail <|-- MailHere
  Mail <|-- MailShm
  Mail <|-- MailHttp
```

| File | What is in it | Changes with the shape? |
| :-- | :-- | :-- |
| [`domain.hpp`](../../examples/11-advanced-apps/shop/domain.hpp) | messages, stock, mail, the pipeline of an order | no |
| [`links.hpp`](../../examples/11-advanced-apps/shop/links.hpp) | how one module reaches another: directly, `SHMClient` and `SHMChannel`, `FetchClient` | one class more for each way |
| [`shop_example.cpp`](../../examples/11-advanced-apps/shop/shop_example.cpp) | who starts what | here you choose |

An order goes the same way in all of them:

```mermaid
%% title: An order in the pipeline: reserve, charge and store are its stages
flowchart LR
  h[Handler] -->|try_push| r[reserve<br/>16 workers]
  r --> c[charge]
  c --> s[store]
  r <-->|asks| k[Stock]
  s --> box[(outbox)]
  box -->|tells| m[Mail]
  s -.->|receipt| w([Response])
```

- **Stock is asked**, because the customer waits for the answer. **Mail is told**, because they do not.
- If the payment is refused, `charge` gives the stock back.
- The pipeline is inside of *one* module. Between modules there are messages, not stages: a stage cannot be on another machine.

## Shape 1: one process

```mermaid
%% title: Monolith
flowchart LR
  b([Browser]) --> h
  subgraph p [Process]
    h[HTTP<br/>2 threads] --> o[Orders<br/>2 threads]
    o -->|function| s[Stock]
    o -->|AsyncChannel| m[Mail]
  end
```

```sh
shop_example all 8080
```

<!-- cpp: skip, an excerpt of shop_example.cpp, which is compiled and run -->
```cpp
Warehouse stock;             // the module itself is the interface
Mailer mailer;
MailHere mail(mailer);       // a queue, so that nobody waits for the mail
Dispatcher threads(2);
threads.spawn(mail.run());
return run_orders(port, stock, mail, threads);
```

**Begin here.** One program to start, one log, one debugger. If it crashes, all of it is gone.

## Shape 2: processes on one machine

```mermaid
%% title: Shared memory between the processes
flowchart LR
  b([Browser]) --> h
  subgraph a [Process: orders]
    h[HTTP] --> o[Orders]
  end
  o <-->|SHMClient| s
  subgraph c [Process: stock]
    s[Stock]
  end
  o -->|SHMChannel| m
  subgraph d [Process: mail]
    m[Mail]
  end
```

```sh
shop_example stock shm:tea                    # in any order; "tea" is the name of this shop
shop_example mail shm:tea
shop_example orders 8080 shm:tea shm:tea      # port, where stock is, where mail is
```

<!-- cpp: skip, an excerpt of links.hpp, which is compiled and run -->
```cpp
class StockShm : public Stock {
  Task<Result<int32_t>> reserve(Order o) override {
    return call({StockCall::Kind::Reserve, o});
  }
  // ...
  Task<Result<int32_t>> call(StockCall c) {
    thread_local shm::SHMClient::Ptr client; // one for each thread
    // ... opened when it is needed first
    // a border: always with a limit
    co_return co_await with_timeout(client->call<int32_t>(c), 300ms);
  }
};
```

**Take it if** a part may crash or be exchanged without the others, or needs its CPUs for itself. This is the shape for a machine with sensors or cameras. There, put the web into a process of its own as well, as in [From the web to the core](13-web-to-worker.md): then the core goes on, whatever happens to the web.

While the mail process is away its messages wait in shared memory. launchd or systemd starts it again: [Programs](20-orchestration.md#on-a-mac-launchd).

## Shape 3: services

```mermaid
%% title: Each one may be on a machine of its own
flowchart LR
  b([Browser]) --> h
  subgraph a [Service: orders]
    h[HTTP] --> o[Orders]
  end
  o <-->|HTTP, JSON| s
  subgraph c [Service: stock]
    s[Stock]
  end
  o -->|HTTP, JSON| m
  subgraph d [Service: mail]
    m[Mail]
  end
```

```sh
shop_example stock 9001
shop_example mail 9002
shop_example orders 8080 http://localhost:9001 http://localhost:9002
```

Or as three containers, with [`compose.yml`](../../examples/11-advanced-apps/shop/compose.yml):

```sh
docker compose -f examples/11-advanced-apps/shop/compose.yml up --build
curl -d '{"id":1,"item":1,"quantity":2}' http://localhost:8080/orders
docker compose -f examples/11-advanced-apps/shop/compose.yml kill stock     # and ask again
```

<!-- cpp: skip, an excerpt of links.hpp, which is compiled and run -->
```cpp
class StockHttp : public Stock {
  Task<Result<int32_t>> reserve(Order o) override {
    return number(url_ + "/reserve", to_json(o));
  }
  // ...
};
```

**Take it if** one machine is not enough, or teams have to deliver independently. JSON costs more than plain bytes, but an old and a new version can understand each other.

Here the orders send each event to the mail themselves. With more listeners put a [broker](16-architecture.md#the-message-bus) in between: one more class behind `Mail`.

## What the example tries, in each shape

| It does | One process | Shared memory | Services |
| :-- | :-- | :-- | :-- |
| the same order twice | counts once | counts once | counts once |
| 150 customers want the last 100 | 100 sold, 50 times 409 | the same | the same |
| the payment is refused | 402, the stock is back | the same | the same |
| kills the stock | everything would be gone | 503 or 504 for orders. After it is back, the same order goes through | the same |
| kills the mail | everything would be gone | orders go on, the mail gets the events later | the same |
| no mail service at all | | | orders go on, and at the end it says how many events nobody has heard of |

CI runs all of this with every change.

One order after the other, from the request to the response, on an M1 Pro without other work. Middle of five runs with 500 orders each, everything on one machine, so **without a network between the services**:

| | Half of them within | 99 of 100 within |
| :-- | --: | --: |
| one process | 47 µs | 109 µs |
| shared memory | 66 µs | 110 µs |
| services | 91 µs | 160 µs |

Most of this is HTTP and waking threads that sleep, not the shop.

## What makes it possible

Without these the three shapes could not behave alike. They are worth having in the monolith already:

1. **Every order has a number from the customer.** So whoever does not know how a call went can ask again, and nothing happens twice.
2. **Every call can fail and has a time limit**: `Task<Result<T>>`, also where today it is a function next door.
3. **Only one layer tries again**: `insist()` in the orders. The links below do not.
4. **"No" and "nobody knows" are different.** Sold out is an answer. A timeout is not, and only that is tried again.
5. **Events wait in an outbox**, and not in the customer's request.
6. **The end has a limit for everything together**, not for each event. The first version of this example had one for each: with 500 events and no mail service it needed minutes to end.

## What it leaves out

- **The data is in memory.** A killed process forgets its stock, its orders and its outbox. In a real program each module has a database, and the order and its event are stored in one transaction: [the outbox](16-architecture.md#stored-but-not-told).
- Between services: TLS, and a check of who is asking. In `compose.yml` only the orders can be reached from outside.
- Several copies of the orders: they work only when the data is in a database.

## From this to your program

1. Write down your modules, and for each pair: is it asked or told?
2. Make the messages plain structs, and an interface for each module.
3. Build shape 1. Measure.
4. Need a border? Write one class for it. If you have to touch the domain, the interface was not right yet.
