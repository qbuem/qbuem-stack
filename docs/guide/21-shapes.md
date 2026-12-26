# One shop, three shapes

[Monolith or services](16-architecture.md) is about how to choose. This chapter shows both, with a program that you can start: [`shop`](../../examples/11-advanced-apps/shop/shop_example.cpp) takes orders, keeps the stock and sends mails. The same three modules run as one process, as three processes that share memory, or as three services on several machines.

```sh
cmake -B build && cmake --build build --target shop_example
build/examples/shop_example          # starts all three shapes, asks each the same, and kills parts of it
```

## What stays and what changes

```mermaid
%% title: Orders has two addresses. What is behind them is decided when the program starts
flowchart LR
  o[Orders] --> a1([Address of stock])
  o --> a2([Address of mail])
  a1 -.->|one process| i[(inbox)]
  a1 -.->|one machine| s[Link, shm]
  a1 -.->|several| t[Link, tcp]
```

| File | What is in it | Changes with the shape? |
| :-- | :-- | :-- |
| [`domain.hpp`](../../examples/11-advanced-apps/shop/domain.hpp) | messages, stock, mail, the pipeline of an order | no |
| [`web.hpp`](../../examples/11-advanced-apps/shop/web.hpp) | the way in for customers, with JSON | no |
| [`shop_example.cpp`](../../examples/11-advanced-apps/shop/shop_example.cpp) | who starts what | here you choose |

An order goes the same way in all of them:

```mermaid
%% title: An order in the pipeline: reserve, charge and store are its stages
flowchart LR
  h[Handler] -->|asks| r[reserve<br/>16 workers]
  r --> c[charge]
  c --> s[store]
  r <-->|asks| k[Stock]
  s --> box[(outbox)]
  box -->|tells| m[Mail]
  s -.->|receipt| w([Response])
```

- **Stock is asked**, because the customer waits for the answer. **Mail hears of it later**, because they do not.
- If the payment is refused, `charge` gives the stock back.
- The pipeline is inside of *one* module. Between modules there are messages, not stages: a stage cannot be on another machine.

## Shape 1: one process

```mermaid
%% title: Monolith
flowchart LR
  b([Browser]) --> h
  subgraph p [Process]
    h[HTTP<br/>2 threads] --> o[Orders<br/>2 threads]
    o <-->|inbox| s[Stock]
    o -->|inbox| m[Mail]
  end
```

```sh
shop_example all 8080
```

<!-- cpp: skip, an excerpt of shop_example.cpp, which is compiled and run -->
```cpp
Inbox<stock::Api> stock(256);
Inbox<mail::Api> mail(256);
Dispatcher threads(2);
threads.spawn(stock.serve(warehouse));
threads.spawn(mail.serve(mailer));
return run_orders(port, stock.address(), mail.address(), threads, …);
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
  o <-->|shm| s
  subgraph c [Process: stock]
    s[Stock]
  end
  o <-->|shm| m
  subgraph d [Process: mail]
    m[Mail]
  end
```

```sh
shop_example stock shm:tea.stock              # in any order
shop_example mail shm:tea.mail
shop_example orders 8080 shm:tea.stock shm:tea.mail
```

<!-- cpp: skip, an excerpt of shop_example.cpp, which is compiled and run -->
```cpp
// The process of the stock
auto door = Door::listen(where);
door->open("stock", inbox.address());
threads.spawn(door->serve());

// The process of the orders
auto to_stock = Link::to(stock_at);
threads.spawn(to_stock->run());
return run_orders(port, to_stock->address<stock::Api>("stock"), to_mail->address<mail::Api>("mail"), threads, …);
```

**Take it if** a part may crash or be exchanged without the others, or needs its CPUs for itself. This is the shape for a machine with sensors or cameras. There, put the web into a process of its own as well, as in [From the web to the core](13-web-to-worker.md): then the core goes on, whatever happens to the web.

While the mail process is away the events wait in the outbox of the orders. launchd or systemd starts it again: [Programs](20-orchestration.md#on-a-mac-launchd).

## Shape 3: services

```mermaid
%% title: Each one may be on a machine of its own
flowchart LR
  b([Browser]) --> h
  subgraph a [Service: orders]
    h[HTTP] --> o[Orders]
  end
  o <-->|tcp| s
  subgraph c [Service: stock]
    s[Stock]
  end
  o <-->|tcp| m
  subgraph d [Service: mail]
    m[Mail]
  end
```

```sh
shop_example stock tcp:0.0.0.0:9001
shop_example mail tcp:0.0.0.0:9002
shop_example orders 8080 tcp:localhost:9001 tcp:localhost:9002
```

Or as three containers, with [`compose.yml`](../../examples/11-advanced-apps/shop/compose.yml):

```sh
docker compose -f examples/11-advanced-apps/shop/compose.yml up --build
curl -d '{"id":1,"item":1,"quantity":2}' http://localhost:8080/orders
docker compose -f examples/11-advanced-apps/shop/compose.yml kill stock     # and ask again
```

The code is that of shape 2: only the text of the address is another one.

**Take it if** one machine is not enough, or teams have to deliver independently. An old and a new version [understand each other](22-links.md#two-versions-at-the-same-time). There is no encryption between them, so keep them in [a network of your own](22-links.md#who-may-connect).

Here the orders send each event to the mail themselves. With more listeners take a `Group`, or a [broker](16-architecture.md#the-message-bus) if events have to wait for those who are away.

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
| one process | 53 µs | 160 µs |
| shared memory | 76 µs | 133 µs |
| services | 92 µs | 166 µs |

Most of this is HTTP and waking threads that sleep, not the shop.

## What makes it possible

Without these the three shapes could not behave alike. They are worth having in the monolith already:

1. **Modules know messages and addresses**, and nothing else of each other.
2. **Every order has a number from the customer.** So whoever does not know how a call went can ask again, and nothing happens twice.
3. **Every question can fail and has a time limit**, also where today it is a module next door.
4. **Only one layer tries again**: `insist()` in the orders. The links do not.
5. **"No" and "nobody knows" are different.** Sold out is an answer. A timeout is not, and only that is tried again.
6. **Events wait in an outbox**, and not in the customer's request. They are questions with `using Answer = void;`, so that the orders know when the mail has heard one.
7. **The end has a limit for everything together**, not for each event. The first version of this example had one for each: with 500 events and no mail service it needed minutes to end.

## What it leaves out

- **The data is in memory.** A killed process forgets its stock, its orders and its outbox. In a real program each module has a database, and the order and its event are stored in one transaction: [the outbox](16-architecture.md#stored-but-not-told).
- Between services: encryption, and a check of who is asking. In `compose.yml` only the orders can be reached from outside.
- Several copies of the orders: they work only when the data is in a database.

## From this to your program

1. Write down your modules, and for each pair: is it asked or told?
2. Write the messages as plain structs, and a `Protocol` for each module.
3. Build shape 1. Measure.
4. Need a border? Open a door in one process, and make a link in the other. If you have to touch the domain, something still knows too much.
