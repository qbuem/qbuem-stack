# Orchestration

The word stands for two things, and both come up as soon as a program has several parts:

1. **Of steps**: who decides that the payment comes after the reservation, and what happens if it fails?
2. **Of programs**: who starts them, in which order, looks after them, and replaces them?

The first is your code. The second is better left to what your system has for it.

# Steps

## A conductor, or everybody by themselves

```mermaid
%% title: A conductor (orchestration): one module knows the whole way
flowchart LR
  o[Order flow] -->|1 ask| s[Stock]
  o -->|2 ask| p[Payment]
  o -->|3 ask| d[Delivery]
```

```mermaid
%% title: Everybody by themselves (choreography): each hears an event and does its part
flowchart LR
  o[Order] -->|placed| s[Stock]
  s -->|reserved| p[Payment]
  p -->|paid| d[Delivery]
```

| | Conductor | By themselves |
| :-- | :-- | :-- |
| Where is the way written down? | in one place | nowhere: it follows from all of them |
| "Where is order 17?" | ask the conductor | look through all logs |
| If step 3 fails | it undoes 2 and 1 | each needs an event for that, too |
| A new listener, such as statistics | a change in the conductor | nobody has to know |
| Take it for | steps in an order, with money or goods | what follows from something and may come later |

**Rule:** a way of more than two steps, or one that has to be undone, gets a conductor. All others hear of the result by [`Group::tell`](17-modules.md#ways-to-send).

## A conductor is a coroutine

It can be read from the top to the bottom, although each line may wait:

<!-- cpp-top: struct Basket { int64_t id = 0; }; struct Receipt { int64_t id = 0; }; Task<Result<int64_t>> reserve(Basket); Task<Result<int64_t>> pay(Basket); Task<Result<Receipt>> send_off(Basket); Task<Result<void>> release(int64_t); Task<Result<void>> refund(int64_t); void tell_a_human(std::string_view); -->
```cpp
Task<Result<Receipt>> order(Basket b) {
  const auto place = co_await reserve(b);                    // each is an ask with a time limit
  if (!place) co_return unexpected(place.error());           // nothing to undo

  const auto payment = co_await pay(b);
  if (!payment) {
    if (!co_await release(*place)) tell_a_human("release");  // undoing can fail as well
    co_return unexpected(payment.error());
  }

  const auto receipt = co_await send_off(b);
  if (!receipt) {
    if (!co_await refund(*payment)) tell_a_human("refund");
    if (!co_await release(*place)) tell_a_human("release");
  }
  co_return receipt;
}
```

[`SagaOrchestrator`](03-pipeline.md#when-something-fails) does the same with a list of steps. What to think of:

- **`timed_out` is not "no".** The payment may have been made. So give each step the number of the order, ask for its state, and only then undo it.
- **Undoing must be possible twice**, for the same reason.
- **What cannot be undone comes last**: sending the parcel, the mail.
- **Steps that do not need each other** run at the same time: [`TaskGroup`](02-core-and-async.md#several-things-at-once).
- **The same step for many things**, such as all items of an order: [`for_all()`](02-core-and-async.md#the-same-for-many-items-so-many-at-once), with so many at once as the others can bear.
- **Limit how many run at once.** Each is a job: [Requests that take long](19-long-work.md) has the queue, the states and the time limits for it.
- **After a crash nobody knows where it was**, unless your program writes down each step before it begins. That belongs into your database, not into this library.

# Programs

## Who looks after what

| | Looks after |
| :-- | :-- |
| your program | starting its modules in order, ending in order, saying whether it is ready |
| launchd (macOS), systemd (Linux) | starting it with the machine, and again after a crash |
| Docker Compose | several containers on one machine |
| Kubernetes and others | many machines, several copies, updates without a pause |

Take the smallest one that is enough. For one machine, that is systemd or launchd. Do not write one yourself: the `main()` of [the order service](13-web-to-worker.md) starts its processes only to be an example in one file.

## Four things that each program needs

**1. Start in any order.** After a power failure all start at the same time. So who does not find the other one tries again, instead of ending. `SHMClient` says `connection_refused` as long as nobody is there.

**2. Say when it is ready.** "Running" and "ready" are not the same:

| Question | Path | If the answer is no |
| :-- | :-- | :-- |
| Are you alive? | `liveness_endpoint()`, `/live` | it is killed and started again |
| Shall I send you requests? | `readiness_endpoint()`, `/ready` | it gets none for now |

`/ready` says 503 while the server is ending. It does not know your database or your core. If yours cannot work without them, write a handler of your own that looks. But **never let `/live` depend on others**: if the database is down for a minute, all your programs would be killed, and that does not help it.

**3. End when it is asked to.** All of these send SIGTERM, wait, and then kill. `App::listen()` ends by itself, after up to 5 s for running requests. Give your modules time after that, and set the waiting time of the system above the sum.

**4. Bear being killed.** At any moment. Try it with `kill -9` under load.

## On a Mac: launchd

A program that needs the camera, the GPU or the neural engine has to run on macOS itself. Containers on a Mac run in a virtual machine with Linux, where there is no Metal and no Core ML.

`~/Library/LaunchAgents/com.example.core.plist`, started with `launchctl bootstrap gui/$(id -u) FILE`:

```xml
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
  <key>Label</key><string>com.example.core</string>
  <key>ProgramArguments</key><array><string>/usr/local/bin/core</string></array>
  <key>RunAtLoad</key><true/>
  <key>KeepAlive</key><true/>
  <key>ThrottleInterval</key><integer>5</integer>
  <key>ExitTimeOut</key><integer>20</integer>
  <key>ProcessType</key><string>Interactive</string>
  <key>StandardErrorPath</key><string>/usr/local/var/log/core.log</string>
</dict>
</plist>
```

`ProcessType` matters: without it macOS may give the program less CPU and put off its timers. Core and web get a file each. There is no order between them: see point 1.

## On Linux: systemd

```ini
# /etc/systemd/system/core.service
[Unit]
Description=Core
# Not more than 10 starts in a minute: then something is wrong that a start does not repair.
StartLimitIntervalSec=60
StartLimitBurst=10

[Service]
ExecStart=/usr/local/bin/core
Restart=always
RestartSec=1
TimeoutStopSec=20
User=core

[Install]
WantedBy=multi-user.target
```

Both programs of a pair that shares memory need the same `User=`: only the owner may open the memory.

## Containers

Three things are different there:

**The number of threads.** `App()` and `Dispatcher()` make one for each CPU of the *machine*. A limit such as `--cpus=1` does not change what the program sees: we tried it on 10 CPUs, and it saw 10. So say how many: `App app(2)`.

**Shared memory** is not shared by default, and to notice that somebody has died, programs have to see each other's process numbers. We tried it with Docker:

| Started with | Result |
| :-- | :-- |
| nothing | `open()` finds nothing |
| `--ipc=container:core` | messages arrive, but nobody can see whether the other one is still alive |
| the same and `--pid=container:core` | when `core` was killed, **the other container was killed with it** (exit code 137) |
| both of a third container that only sleeps | `core` was killed and started again, and the other one went on |

So let a third one own what is shared:

```bash
docker run -d --name shared --ipc=shareable --shm-size=256m debian:stable-slim sleep infinity
docker run -d --name core --restart=always --ipc=container:shared --pid=container:shared core:1.0
docker run -d --name web  --restart=always --ipc=container:shared --pid=container:shared -p 8080:8080 web:1.0
```

If two programs belong together so closely, one container for both is often simpler.

**SIGTERM has to arrive.** Write `CMD ["/app/web"]`. With `CMD /app/web`, a shell may be in between that does not pass it on.

## Kubernetes

For a web service without shared memory:

```yaml
apiVersion: apps/v1
kind: Deployment
metadata: {name: web}
spec:
  replicas: 3
  selector: {matchLabels: {app: web}}
  strategy: {rollingUpdate: {maxUnavailable: 0, maxSurge: 1}}
  template:
    metadata: {labels: {app: web}}
    spec:
      terminationGracePeriodSeconds: 30
      containers:
        - name: web
          image: registry.example.com/web:1.4.2
          ports: [{containerPort: 8080}]
          resources:
            requests: {cpu: "2", memory: 256Mi}
            limits: {memory: 512Mi}
          startupProbe: {httpGet: {path: /live, port: 8080}, periodSeconds: 1, failureThreshold: 60}
          livenessProbe: {httpGet: {path: /live, port: 8080}, periodSeconds: 10, failureThreshold: 3}
          readinessProbe: {httpGet: {path: /ready, port: 8080}, periodSeconds: 2}
          lifecycle:
            preStop: {exec: {command: ["sleep", "5"]}}
```

- **`preStop`**: for a moment after the end has been decided, requests still arrive. The program goes on for 5 s before it gets SIGTERM. The image needs a `sleep` for that.
- **`terminationGracePeriodSeconds`** is above 5 s for that, 5 s for requests, and the time of your modules.
- **No limit for the CPU**, only a request: a limit stops all threads for the rest of each tenth of a second once it is used up, and that is what makes a p99 bad.
- **Three copies know nothing of each other.** Limits, caches, sessions, WebSocket rooms and jobs in memory are in one of them. A `GET /jobs/17` may reach another copy than the `POST` did: then the jobs belong into a database, or each client always to the same copy.

This file and the one for launchd have been checked for their syntax. None of the three has been run in a real installation.

## An update without a pause

```mermaid
%% title: Replace one after the other. At any time somebody is there who answers
sequenceDiagram
  participant P as Proxy
  participant A as Old
  participant B as New
  B->>B: starts
  P->>B: /ready?
  B-->>P: 200
  P->>B: new requests
  Note over A: SIGTERM: finishes what it has
  A-->>P: last responses
  Note over A: ends
```

For some seconds both are there. So both must understand the same messages and the same database: [old and new at the same time](16-architecture.md#old-and-new-at-the-same-time). Add a column in one update, and use it in the next.

## Which one for you?

| You have | Take |
| :-- | :-- |
| one Mac with sensors, camera, networks | launchd, two or three programs, shared memory |
| one Linux machine | systemd. Containers if you want them for delivery |
| several machines, one of them may fail | Kubernetes, or the service of your cloud. The state is in a database |
| "maybe later" | the smallest one now. A program with the four things above can move |
