# Several CPUs, several chips

What to do when one CPU is not enough, from the loop that takes too long to the second board.

| What is too much | Use | It runs |
| :-- | :-- | :-- |
| many things that wait: connections, timers, other services | [`Dispatcher`](02-core-and-async.md) with several threads | on each thread, others while one waits |
| the same for many items, and each waits for somebody | [`for_all()`](02-core-and-async.md#the-same-for-many-items-so-many-at-once) | in one thread, others while one waits |
| one thing after the other, each on every item | a [pipeline](03-pipeline.md) | the stages at the same time |
| one stage is slower than the others | more workers, with `keep_order` if the order matters | several items at the same time |
| one item takes too long | [`Team`](#one-computation-on-several-cpus) | parts of the item at the same time |
| there are GPU or NPU for it | [accelerators](09-accelerators.md) | there |
| the whole chip is not enough, or there are several | [`Spread`](#several-chips) over [links](22-links.md) | on all of them |

They go together: a stage with three workers, of which each sends its picture to another chip, where a `Team` works on it.

```mermaid
%% title: Two chips do the same work, and a third one gives it to them
flowchart LR
  cam[camera] --> st[stage<br/>4 workers, keep_order]
  subgraph main[chip 0]
    cam
    st --> sp[Spread]
    out[fusion]
  end
  subgraph a[chip 1]
    ia[Inbox] --> ta[Team]
  end
  subgraph b[chip 2]
    ib[Inbox] --> tb[Team]
  end
  sp -->|Link| ia
  sp -->|Link| ib
  st --> out
```

## Fast and slow CPUs

Many processors have two or three kinds of CPUs. `cpu_groups()` says which there are, the fastest first, and which of them share a cache:

```cpp
#include <qbuem/core/cpus.hpp>

for (const CpuGroup &g : cpu_groups())
  std::cout << g.count << (g.kind == CpuKind::Fast ? " fast" : " slow") << " CPUs share " << g.cache << " bytes\n";

Thread log([] {
  (void)prefer_cpus(CpuKind::Slow); // it has time
  // ...
});
```

| | Linux | macOS |
| :-- | :-- | :-- |
| where it is from | `/sys/devices`: capacity (ARM), `cpu_atom` (x86), caches, packages, NUMA nodes | `sysctl hw.perflevel…` |
| only what the process may use | yes, also in containers | |
| the numbers of the CPUs | yes, for `pin_reactor_to_cpu()` | no: a thread cannot choose a CPU |
| `prefer_cpus()` | the thread runs on no others | a wish. If fast ones are idle, slow work runs there too |

On Linux two threads that exchange much belong to CPUs of one group, and on machines with several memories to one `node`.

## One computation on several CPUs

<!-- cpp-top: void blur_row(size_t row); -->
<!-- cpp: std::vector<float> v(1000); size_t rows = 10; -->
```cpp
#include <qbuem/core/team.hpp>

Team team;                      // as many threads as there are fast CPUs
team.for_each(rows, blur_row);  // blur_row(0), blur_row(1), ... Returns when all is done
const double sum = team.reduce(v.size(), 0.0, [&](size_t from, size_t to) {
  double s = 0;
  for (size_t i = from; i < to; ++i) s += v[i];
  return s;
}, std::plus<>{});
```

- Whoever is ready takes the next part, so it does no harm if a CPU is slower, or busy with something else.
- `reduce()` gives the same result with any number of threads, to the last bit, also with floating point numbers.
- `for_ranges()` gives you whole ranges, which the compiler can turn into vector instructions. `grain` is the smallest part.
- An exception comes out where you have called it. Calls from inside of others, and from several threads at once, are fine.
- What it writes must not overlap. A lock in the loop makes it slower than one thread alone.

**In a coroutine** these functions would hold up the thread, and with it all others there. `run()` does it elsewhere:

```cpp
Task<double> length(Team &team, std::vector<double> v) {
  co_return co_await team.run([&] {
    return std::sqrt(team.reduce(v.size(), 0.0, [&](size_t from, size_t to) {
      double s = 0;
      for (size_t i = from; i < to; ++i) s += v[i] * v[i];
      return s;
    }, std::plus<>{}));
  });
}
```

**When it is worth it**, on an M1 Pro with 8 fast CPUs, p50 (`bench_parallel`):

| work | one thread | `Team`, threads awake | `Team`, once in a ms | `dispatch_apply` of macOS, awake |
| :-- | --: | --: | --: | --: |
| none | 0 | 0.4 µs | 7 µs | 0.4 µs |
| 6 µs | 6.2 µs | 3.0 µs | 13 µs | 2.4 µs |
| 64 µs | 64 µs | 12 µs | 36 µs | 56 µs |
| 0.64 ms | 641 µs | 90 µs | 117 µs | 136 µs |
| 6.4 ms | 6430 µs | 887 µs | 894 µs | 932 µs |

So below some 10 µs do it alone. This was a loop that needs no memory: one that reads much gains less, because all CPUs share the memory.

The threads look for work for 50 µs before they sleep (`busy_poll`). For work that comes every 100 µs give them longer, and if it comes once a second `0ns`.

## A stage with several workers

With more than one worker the results of a stage come as they get ready. `keep_order` gives them the order of the items again:

<!-- cpp-top: struct Picture {}; struct Boxes {}; Task<Result<Boxes>> detect(Picture); -->
```cpp
auto line = PipelineBuilder<Picture>()
                .add<Boxes>(detect, {.min_workers = 4, .keep_order = true})
                .build();
```

A result that is ready early is kept until those before it are, and its worker goes on with the next item. There are at most twice as many items under way as there can be workers, so nothing grows
without limit if one item takes very long.
`on_error` keeps the order as well. With 20 µs of work for each item (M1 Pro, 8 threads):

| | without order | `keep_order` |
| :-- | --: | --: |
| 1 worker | 22.3 µs per item | |
| 4 workers | 5.3 µs | 6.3 µs |
| 8 workers | 2.6 µs | 3.6 µs |

It is there for `Action` and static pipelines, not for dynamic ones and graphs.

## Several chips

First give each chip modules of its own: one has the camera, another one the decision. [Links](22-links.md) are for that. If one kind of work is too much for a chip, put
the same module on several and a `Spread` before them. It has an address like any other, so nobody else has to know:

<!-- cpp-top: struct Boxes { int n; }; struct Detect { using Answer = Boxes; int picture; }; using Vision = Protocol<Detect>; extern Link &front, &rear; -->
<!-- cpp: uint64_t camera = 1; -->
```cpp
#include <qbuem/msg.hpp>

Spread<Vision> all;
all.add("front", front.address<Vision>("vision"));
all.add("rear", rear.address<Vision>("vision"));

const Address<Vision> vision = all.address();
const auto boxes = co_await vision.ask(Detect{.picture = 7}, 50ms);

const auto same = co_await all.at(camera).ask(Detect{.picture = 8}, 50ms); // always the same chip for this camera
```

| | |
| :-- | :-- |
| **who gets a question** | whoever will probably be ready first: the time that it took lately, times what it has to do already. One that answers with errors gets less, and one that mostly does so only a question in a second until that goes well again |
| **who gets an event** | one after the other |
| **`at(key)`** | the one with this key, for modules that remember something about it. All programs find the same one if the names are the same. A new member takes over its share of the keys and no others move. If that one is gone, so is the answer: nobody else knows what it knew |
| **a chip is gone** | the next one gets the message. When the link is there again it is used again |
| **a chip goes while it works** | `connection_reset`, because nobody knows what it has done. If the message has `static constexpr bool repeatable = true;` another one is asked instead, three times at most and within the same time limit |
| **all are busy** | `no_buffer_space`, as with one |

What to look at: `all.members()` says how many questions each has, how many it has answered and lost, and how long it usually takes. A question through a `Spread` with three members takes 0.41 µs in one thread instead of 0.26 µs.

### Whose time is it?

Each chip has a clock that begins at another moment and runs a little faster or slower. To put a picture of one together with a distance that another one has measured, for example
with [`stream_align()`](12-signals.md), the times have to be of one clock:

<!-- cpp-top: extern Link &front; -->
<!-- cpp: Dispatcher threads; std::stop_token stop; int64_t taken = 0; -->
```cpp
RemoteClock clock;
threads.spawn(clock.run(front.address<ClockApi>("clock"), stop)); // there: a ClockModule behind the door
// ...
if (const auto t = clock.here(taken)) {
  // The picture was taken at t->time of our clock, and that is wrong by no more than t->within.
}
```

It asks again and again. The other clock was read after the question was sent and before the answer was here, and all these bounds together are narrower than each one. So `within` is a
limit and no guess, as long as the clocks run apart by no more than `drift`, 200 millionths unless you say otherwise. If the other system starts again it notices: `jumps()`.

If all chips are synchronized in hardware or by PTP, use that. It is more exact.

### What this does not do

- **It finds no chips.** `main()` says where they are.
- **It moves no state.** What a module remembers is gone with its chip unless you store it elsewhere.
- **It cannot make a network faster.** A picture of 8 MB needs 64 ms on a line with 1 Gbit/s, before anybody computes.
- **It does not encrypt**, see [links](22-links.md).

The example [several_chips](https://github.com/qbuem/qbuem-stack/blob/main/examples/06-ipc-messaging/several_chips/several_chips_example.cpp) has all this in one program, and kills one of its chips.

**Tested** on one Mac and in Linux containers on it: chips are processes there, connected over TCP and shared memory, and descriptions of processors with three kinds of CPUs
and with two packages are files made for the test. It has not run on real boards with several chips, nor on x86 with two kinds of CPUs.
