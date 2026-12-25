/**
 * @file order_service_example.cpp
 * @brief From a web request to a pipeline in another process and back, and live numbers for browsers.
 *
 *     web process: App, 2 threads                        core process: Dispatcher, 2 threads
 *     POST /orders ► Router ► handler ► SHMClient ══════► SHMServer ► StaticPipeline: check, price ► store ► answer
 *                               ◄──────────────────────────────────────────────────────────────────────────┘ │
 *     GET /live    ► Router ► SseStream ◄ SHMSubscriber ◄═══════════════════════════════ SHMPublisher ◄──────┘
 *     GET /price/:item ► Router ► answered at once
 *
 * - Each thread of the App has one reactor. While an order is in the core, its handler sleeps and the thread serves others.
 * - The core can be killed at any time (try `kill -9` with the "core" of an answer). The process that has started both starts it
 *   again, it goes on in the same shared memory, and the web process notices nothing but a short pause.
 * - An order that the core was working on when it died is answered with 503 and not repeated: it may have been stored.
 *
 *     curl -d '{"item":"tea","quantity":3}' http://localhost:8080/orders
 *     curl -N http://localhost:8080/live
 *
 * "Stored" means that a function has slept for 2 ms here. The guide goes through this program: docs/guide/13-web-to-worker.md
 */

#include "../../json.hpp"

#include <qbuem/compat/print.hpp>
#include <qbuem/middleware/request_id.hpp>
#include <qbuem/middleware/sse.hpp>
#include <qbuem/pipeline/static_pipeline.hpp>
#include <qbuem/qbuem_stack.hpp>
#include <qbuem/shm/shm_broadcast.hpp>
#include <qbuem/shm/shm_call.hpp>

#include <array>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <sys/wait.h>
#include <system_error>
#include <unistd.h>

using namespace qbuem;
using namespace std::chrono_literals;
using std::println;
using Clock = std::chrono::steady_clock; // the same for all processes of a machine

// ─── What the two processes tell each other: plain bytes, no pointers ─────────

constexpr std::string_view kCalls = "orders.call";
constexpr std::string_view kNews = "orders.news";

struct Order {
  std::array<char, 24> item; ///< Ends with 0.
  int32_t quantity;
};
struct Receipt {
  uint64_t number;
  int64_t cents;
  int64_t micros; ///< In the core.
  int32_t core;   ///< Its process number.
};
struct News {
  uint64_t orders;
  int64_t cents;
  int32_t core;
};

std::optional<int64_t> price_of(std::string_view item) {
  if (item == "tea") return 450;
  if (item == "coffee") return 700;
  return std::nullopt;
}

// ─── The core ─────────────────────────────────────────────────────────────────

using Answer = AsyncChannel<Result<Receipt>>;

/// One order on its way through the pipeline. If it is lost anywhere, the last thing it does is to say so to who waits.
struct Job {
  struct Reply {
    std::shared_ptr<Answer> to;
    explicit Reply(std::shared_ptr<Answer> a) : to(std::move(a)) {}
    Reply(const Reply &) = delete;
    Reply &operator=(const Reply &) = delete;
    ~Reply() { to->close(); }
  };
  Order order{};
  Receipt receipt{};
  Clock::time_point began;
  std::shared_ptr<Reply> reply;
};

Result<Job> check(Job job) {
  if (job.order.quantity > 0 && job.order.quantity <= 1000 && price_of(job.order.item.data())) return job;
  job.reply->to->try_send(unexpected(std::make_error_code(std::errc::invalid_argument)));
  return no_result(); // it ends here
}
Job price(Job job) {
  job.receipt.cents = *price_of(job.order.item.data()) * job.order.quantity;
  return job;
}
Task<Result<Job>> store(Job job) { // a database would be here
  static std::atomic<uint64_t> number{0};
  co_await sleep(2ms);
  job.receipt.number = ++number;
  co_return job;
}

/// The end of the pipeline: tells the one who waits, and everybody who watches. It has one worker, so it needs no lock.
struct Deliver {
  shm::SHMPublisher<News> &news;
  News &sum;
  Result<void> init() { return {}; }
  Step<Result<void>> sink(const Job &job) {
    Receipt receipt = job.receipt;
    receipt.core = sum.core;
    receipt.micros = (Clock::now() - job.began) / 1us;
    sum.orders += 1;
    sum.cents += receipt.cents;
    job.reply->to->try_send(receipt);
    news.publish(sum); // never waits for a browser
    return Result<void>{};
  }
};

int core() {
  std::signal(SIGINT, SIG_IGN); // Ctrl-C reaches all processes; the web process has to end first
  auto calls = shm::SHMServer::create(kCalls);
  auto news = shm::SHMPublisher<News>::create(kNews, 256);
  if (!calls || !news) {
    println(stderr, "no shared memory: {}", (calls ? news.error() : calls.error()).message());
    return 1;
  }

  Dispatcher threads(2);
  News sum{.orders = 0, .cents = 0, .core = static_cast<int32_t>(::getpid())};
  auto orders = PipelineBuilder<Job>{}
                    .add<Job>(chain(check, price))        // only compute: one stage, no channel in between
                    .add<Job>(store, {.min_workers = 16}) // waits: 16 at the same time
                    .with_sink(Deliver{.news = **news, .sum = sum})
                    .build();
  if (!orders.start(threads)) return 1;

  // For each call a coroutine, which sleeps until its order has come out of the pipeline.
  threads.spawn_on(0, (*calls)->serve<Order>([&orders](const Order &order) -> Task<Result<Receipt>> {
    auto answer = std::make_shared<Answer>(1);
    Job job{.order = order, .receipt = {}, .began = Clock::now(), .reply = std::make_shared<Job::Reply>(answer)};
    job.order.item.back() = 0; // another process has written it
    if (!co_await orders.push(std::move(job))) co_return unexpected(std::make_error_code(std::errc::operation_canceled));
    auto result = co_await answer->recv();
    if (!result) co_return unexpected(std::make_error_code(std::errc::io_error)); // a stage has failed
    co_return *result;
  }));
  (void)threads.get_worker_reactor(0)->register_signal(SIGTERM, [&](int) { (*calls)->stop(); threads.stop(); });
  threads.run();
  println("core: {} orders", sum.orders);
  return 0;
}

// ─── The web process ──────────────────────────────────────────────────────────

struct OrderJson {
  std::string item;
  int quantity = 0;
};
JSON_FIELDS(OrderJson, item, quantity)
struct ReceiptJson {
  uint64_t number;
  double price;
  int64_t micros;
  int core;
};
JSON_FIELDS(ReceiptJson, number, price, micros, core)
struct NewsJson {
  uint64_t orders;
  double revenue;
  int core;
};
JSON_FIELDS(NewsJson, orders, revenue, core)

/// Ask the core. A client belongs to one thread, so each thread of the App has its own.
Task<Result<Receipt>> ask_core(Order order) {
  thread_local shm::SHMClient::Ptr client;
  for (int attempt = 0;; ++attempt) {
    std::error_code why = std::make_error_code(std::errc::connection_refused);
    if (!client) {
      if (auto c = shm::SHMClient::open(kCalls)) client = std::move(*c);
      else why = c.error();
    }
    if (client) {
      const auto r = co_await client->call<Receipt>(order);
      // Only this error says that the order was not touched, so that it may be sent once more.
      if (r || r.error() != std::errc::connection_refused) co_return r;
    }
    if (attempt == 40) co_return unexpected(why);
    co_await sleep(50ms); // the core is being started
  }
}

int status_of(std::error_code e) {
  if (e == std::errc::invalid_argument) return 422;
  if (e == std::errc::timed_out) return 504;
  return 503;
}

int web() {
  App app(2);
  app.use(middleware::request_id());

  // Router ► handler ► other process ► pipeline, and all the way back.
  app.post("/orders", [](const Request &req, Response &res) -> Task<void> {
    Order order{};
    try {
      const auto in = from_json<OrderJson>(req.body());
      if (in.item.size() >= order.item.size()) throw std::invalid_argument("item");
      std::ranges::copy(in.item, order.item.begin());
      order.quantity = in.quantity;
    } catch (const std::invalid_argument &) {
      res.status(400).body("not an order");
      co_return;
    }
    const auto receipt = co_await with_timeout(ask_core(order), 3s);
    if (!receipt) {
      res.status(status_of(receipt.error())).body(receipt.error().message());
      co_return;
    }
    res.status(201).header("Content-Type", "application/json");
    res.body(to_json(ReceiptJson{.number = receipt->number, .price = static_cast<double>(receipt->cents) / 100, .micros = receipt->micros, .core = receipt->core}));
  });

  // What needs no other process is answered here, without a coroutine.
  app.get("/price/:item", [](const Request &req, Response &res) {
    if (const auto cents = price_of(req.param("item"))) res.body(std::format("{:.2f}", static_cast<double>(*cents) / 100));
    else res.status(404).body("no such item");
  });

  // Each browser reads the ring at its own pace. A slow one holds up nobody.
  app.get("/live", [&app](const Request &, Response &res) -> Task<void> {
    auto news = shm::SHMSubscriber<News>::open(kNews, shm::From::Oldest);
    if (!news) {
      res.status(503).body(news.error().message());
      co_return;
    }
    SseStream sse(res);
    while (sse.is_open()) {
      const auto n = co_await with_stop((*news)->recv(), app.stopping());
      if (!n || !*n) break; // the server ends
      co_await sse.send_async(to_json(NewsJson{.orders = (*n)->orders, .revenue = static_cast<double>((*n)->cents) / 100, .core = (*n)->core}), "sum");
    }
  });
  app.health_check();

  if (const auto r = app.listen(8080); !r) {
    println(stderr, "port 8080: {}", r.error().message());
    return 1;
  }
  return 0;
}

// ─── The process that starts both ─────────────────────────────────────────────

template <typename F>
pid_t start(F &&run) {
  std::fflush(nullptr);
  const pid_t p = ::fork();
  if (p != 0) return p;
  sigset_t all;
  sigfillset(&all);
  ::sigprocmask(SIG_UNBLOCK, &all, nullptr);
  const int status = run();
  std::fflush(nullptr);
  ::_exit(status);
}

int main() {
  (void)shm::SHMServer::unlink(kCalls); // of an earlier run
  (void)shm::SHMPublisher<News>::unlink(kNews);

  sigset_t wanted;
  sigemptyset(&wanted);
  for (const int s : {SIGINT, SIGTERM, SIGCHLD}) {
    sigaddset(&wanted, s);
    std::signal(s, [](int) {}); // what is ignored, by default or by the shell, would be dropped although it is blocked
  }
  ::sigprocmask(SIG_BLOCK, &wanted, nullptr);

  pid_t core_process = start(core);
  const pid_t web_process = start(web);
  int status = 0;
  int restarts = 0;
  for (bool runs = true; runs;) {
    int s = 0;
    ::sigwait(&wanted, &s);
    if (s != SIGCHLD) break;
    for (pid_t p = 0; (p = ::waitpid(-1, &status, WNOHANG)) > 0;) {
      if (p == core_process && ++restarts <= 10) {
        println("the core has ended, a new one begins");
        core_process = start(core);
      } else {
        runs = false; // the web process, or a core that does not stay
        if (p == core_process) core_process = 0;
      }
    }
  }
  // First the one that asks, then the one that answers.
  if (::kill(web_process, SIGTERM) == 0) ::waitpid(web_process, &status, 0);
  if (core_process > 0 && ::kill(core_process, SIGTERM) == 0) {
    int s = 0;
    ::waitpid(core_process, &s, 0);
    if (s != 0) status = s;
  }
  (void)shm::SHMServer::unlink(kCalls);
  (void)shm::SHMPublisher<News>::unlink(kNews);
  return status == 0 ? 0 : 1;
}
