# Requests that take long

A request that is ready in a millisecond is simple. One that takes ten seconds has a life of its own: the client goes away, asks twice, or changes its mind; the work fails, hangs, or comes faster than it can be done. This chapter goes through all of that.

The library has `Jobs` for it. [`jobs_example.cpp`](https://github.com/qbuem/qbuem-stack/blob/main/examples/07-resilience/jobs/jobs_example.cpp) puts it behind HTTP: a web service that is its own client and tries every case below. `Jobs` is a [module](17-modules.md), so it can also be [in another process](22-links.md).

<!-- cpp-all:
struct Scene { std::string text; };
struct Image { std::string file; };
using Renders = Jobs<Scene, Image>;
void render_part(const Scene &, int);
Result<Scene> scene_from(std::string_view);
std::string to_json(const Renders::Status &);
Task<void> run_renders(Renders &, OffloadPool &);
-->

```cpp
Task<void> run_renders(Renders &jobs, OffloadPool &pool) {
  return jobs.run([&pool](Renders::Run job) -> Task<Result<Image>> {
    for (int i = 0; i < 100 && !job.stop().stop_requested(); ++i) {
      co_await pool.run([&] { render_part(job.question(), i); });  // blocks a thread of the pool, not this one
      job.progress(i + 1);
    }
    co_return Image{"17.png"};
  });
}
```

<!-- cpp: Dispatcher dispatcher; OffloadPool pool; Scene scene; -->
```cpp
Renders jobs({.workers = 2, .waiting = 4});
dispatcher.spawn(run_renders(jobs, pool));

const Renders::Client client = jobs.client();                              // for any thread
auto s = co_await client.start(scene, {.key = "order-17", .limit = 10min});  // a number, at once
if (!s) co_return;                                                         // no_buffer_space: too much to do
s = co_await client.look(s->id, s->version, 10s);                          // as soon as something has changed
s = co_await client.wait(s->id, 10min);                                    // the end
(void)co_await client.cancel(s->id);
```

## The way of a request

```mermaid
%% title: Accept, work, look. Three separate things, so that none waits for another
sequenceDiagram
  participant B as Browser
  participant J as Jobs
  participant W as Your function
  B->>J: POST /jobs, with a key
  J->>W: when one of 2 workers is free
  J-->>B: 202, number 17
  B->>J: GET /jobs/17/events
  W->>J: progress(40)
  J-->>B: running
  W->>J: returns a result or an error
  J-->>B: done, 49
```

| Part | Does |
| :-- | :-- |
| the handler | makes a struct of the request, asks `Jobs`, makes JSON of the answer |
| `Jobs` | numbers, keys, the queue, states, time limits, further attempts, who looks on |
| your function | the work, and looks now and then whether anybody still wants it |
| `OffloadPool` | what blocks |

All of `Jobs`, also your function, is on the thread of `run()`. So cancelling, the end of the time and the result cannot come at the same moment: one of them is first, and the others find a job that has ended.

```mermaid
%% title: The states. From the three on the right nothing leads away
stateDiagram-v2
  direction LR
  [*] --> Queued: accepted
  Queued --> Running: a worker has it
  Running --> Running: tries again
  Running --> Done
  Running --> Failed: error, or too late
  Running --> Cancelled
  Queued --> Failed: too late
  Queued --> Cancelled
  Done --> [*]
  Failed --> [*]
  Cancelled --> [*]
```

## Too much to do

If more comes in than can be done, a queue only hides it for a while: it grows, all wait longer, and in the end the memory is full. So **every** queue has an end, and for each one it is decided what happens there:

| Where | Room | If it is full |
| :-- | :-- | :-- |
| jobs that wait | `waiting`, 64 | **refuse**: `no_buffer_space`, at once. For a browser 503 with `Retry-After`: it can still do something else |
| questions to `Jobs` | 1024 for each priority | refuse: `no_buffer_space` |
| `progress()` | 1024 | **leave out**: the next one says more |
| who looks on | 64 for each job | the oldest is sent away with `connection_reset`, and may ask again |
| jobs that have ended | `keep`, 1000 | the oldest is forgotten |

How large should the first one be? As long as somebody is willing to wait. With 2 workers and 10 s for each job, 4 places mean up to 20 s. 1000 places would mean that everybody waits for more than an hour, and most have gone by then.

### Slow browsers

Progress is a **state**, not a list of events. The browser gets the newest one, and only when it has taken the last:

<!-- cpp: skip, an excerpt of jobs_example.cpp, which is compiled and run -->
```cpp
while (sse.is_open()) {
  co_await sse.send_async(to_json(*s), "status");              // sleeps until the browser has taken it
  if (s->ended()) break;
  s = co_await jobs.look(id, s->version, 10s);                 // answered when there is something newer
}
```

`Jobs` keeps the reply until the version is above the one that the browser knows. So nobody asks every 100 ms, nothing piles up for a slow one, and one that comes back after a break needs only one message to know all.

## What can go wrong

| What happens | What is done | The client sees |
| :-- | :-- | :-- |
| no room | nothing has been stored | 503, `Retry-After`: may try again |
| **the answer 202 gets lost** | the client sends it again with the same key, and gets the same job | 202, the same number |
| the key was used for something else | refused | 422 |
| an error that may pass: a connection was refused | up to `attempts` tries, with a longer pause each time | `running`, then `done`, 3 attempts |
| an error that stays: wrong input | no second try | `failed`, 1 attempt |
| an exception, so a bug | caught. The other jobs go on | `failed` |
| too late, also in the queue or in a function that does not come back | `Jobs` ends it, on time, and asks the function to stop. The next job begins | `failed`, timed out |
| given up by the client | waiting: ended at once, and its place is free. Running: when the function has seen it and comes back | `cancelled` |
| the browser goes away | the job goes on. The result can be asked for later | |
| the program ends | see below | 503 for new ones |
| the program crashes | the jobs in memory are gone: see below | 404 |

### Time limits

Each job has **one** time for everything: queue, all tries, all pauses. Otherwise three tries with 10 s each become 30, and the client has gone after 15.

`Jobs` looks at the clock itself: the client hears of the end on time, even if the function hangs.

But **nobody can interrupt a function**. `job.stop()` only asks. So divide long calculations into small steps, and look between them. One that does not come back goes on beside the next job, its result is ignored, and `run()` cannot end before it does. A function of another library that may hang for ever belongs into [a process of its own](13-web-to-worker.md), which can be killed.

### Trying again

- **Only what may pass.** A wrong input stays wrong. `may_pass()` knows the usual errors, and `try_again` takes a function of yours.
- **Longer pauses each time, and a bit of chance**, or all come back at the same moment.
- **In one place only.** If browser, handler and worker each try three times, one request becomes 27.
- **Only what may be done twice.** A `timed_out` does not say that nothing has happened. "Set to 5" can be repeated, "add 5" cannot, unless the receiver knows the number of the job and does it once.

### A key against doing it twice

The client makes up a key, once for each thing that it wants, and sends it along: `Idempotency-Key: 7f3a…`. After an error it repeats the request **with the same key**. Then it does not matter whether the first one had arrived. Without a key it can only guess.

### Giving up

`DELETE` is a wish. A job in the queue has ended at once. One that is running ends when its function has seen it, and may be done before that. Then it is `done`, and this is what the client hears. What it had already changed elsewhere has to be undone: see [no transaction over all](16-architecture.md#no-transaction-over-all).

## The end of the program

```mermaid
%% title: Ending in order
flowchart LR
  a["close()<br/>nothing new"] --> b[Work on what<br/>is there]
  b --> c{Ready<br/>in time?}
  c -->|yes| e[Functions<br/>come back]
  c -->|no| d["give_up()<br/>stop all"] --> e
  e --> f["run() ends"]
```

Who asks after that hears `not_connected`. The time for this must be shorter than that of whoever starts and kills the program.

## Where your database and your log come in

All of this is in memory, on purpose: this library does not know your database. `Jobs` calls a function of yours for each new state, in the right order:

<!-- cpp-top: namespace storage { struct Changed { Renders::Status status; Scene scene; std::string key; }; using Api = Protocol<Changed>; } -->
<!-- cpp: Address<storage::Api> storage; -->
```cpp
Renders jobs({.on_change = [storage](const Renders::Status &s, const Scene &scene, const std::string &key) {
  (void)storage.tell(storage::Changed{s, scene, key});   // a module of yours, which writes. Never write here: it would block
}});
```

So the web part, the states and the limits stay as they are, whatever you store and wherever. The example counts these calls and checks that each job begins once, ends once, and leaves out no state.

After a crash the memory is empty. What was stored and has not ended can be submitted again when the program starts, with its old key. Such a job may be done **twice**, so its work has to bear that. And count the tries: a job that kills the program each time must not come back for ever.

There is a gap: a client may have its 202 before your database has the row. If not even one may get lost, write the row first, in the handler, and submit the job afterwards.

## Before you use it

- [ ] What is the longest that anybody waits? The size of the queue follows from that.
- [ ] What happens at each queue when it is full? "Cannot happen" is no answer.
- [ ] Which errors may pass, and which stay?
- [ ] Can the work be done twice?
- [ ] Between two looks at the clock: how long does a step take at most?
- [ ] Does it have to survive a crash?
- [ ] Do you see it coming? Watch the length of the queue, the age of the oldest job, refusals, and tries per job.
