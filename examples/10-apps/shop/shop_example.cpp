/**
 * @file shop_example.cpp
 * @brief The same shop as a monolith, as processes that share memory, and as services on several machines.
 *
 *     one process      shop_example all 8080
 *
 *     one machine      shop_example stock shm:tea.stock
 *                      shop_example mail shm:tea.mail
 *                      shop_example orders 8080 shm:tea.stock shm:tea.mail
 *
 *     services         shop_example stock tcp:0.0.0.0:9001
 *                      shop_example mail tcp:0.0.0.0:9002
 *                      shop_example orders 8080 tcp:localhost:9001 tcp:localhost:9002
 *
 *     curl -d '{"id":1,"item":1,"quantity":2}' http://localhost:8080/orders
 *     curl http://localhost:8080/stock/1
 *
 * They can be started in any order, and each one can be killed and started again. Without arguments the program starts all three
 * shapes one after the other, asks each the same, and kills parts of it.
 *
 * domain.hpp is what the shop does, web.hpp is the way in for customers, and here is who starts what: nothing else depends on the
 * shape. The data is in memory: what a killed process knew is gone. The guide: docs/guide/21-shapes.md
 */

#include "web.hpp"

#include <qbuem/pipeline/task_group.hpp>

#include <algorithm>
#include <arpa/inet.h>
#include <csignal>
#include <fcntl.h>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <initializer_list>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

extern char **environ;

namespace {

using namespace shop;

// ─── Who starts what ──────────────────────────────────────────────────────────

int say(std::string_view who, const std::error_code &e) {
  std::cout << who << ": " << e.message() << std::endl;
  return 1;
}

uint16_t port_of(const std::string &text) { return static_cast<uint16_t>(std::stoi(text)); }

/// The orders and their web server, wherever stock and mail are. `end()` is called when nobody needs them any more.
template <typename End>
int run_orders(uint16_t port, const Address<stock::Api> &stock, const Address<mail::Api> &mail, Dispatcher &threads, End end) {
  Orders orders(stock, mail);
  Inbox<orders::Api> inbox(256);
  if (const auto r = orders.start(threads); !r) return say("orders", r.error());
  threads.spawn(inbox.serve(orders));
  std::thread working([&] { threads.run(); });

  App app(2);
  routes(app, inbox.address(), stock);
  app.liveness_endpoint();
  app.readiness_endpoint();
  const auto served = app.listen(port); // until SIGTERM or SIGINT; what has been asked is still answered

  inbox.close();
  threads.spawn([](Orders &o, End e) -> Task<void> {
    co_await o.end();
    e();
  }(orders, end));
  (void)threads.drain(10s); // until all coroutines have ended, and then the threads
  working.join();
  return served ? 0 : say("orders", served.error());
}

int monolith(uint16_t port) {
  Warehouse warehouse;
  Mailer mailer;
  Inbox<stock::Api> stock(256);
  Inbox<mail::Api> mail(256);
  Dispatcher threads(2);
  threads.spawn(stock.serve(warehouse));
  threads.spawn(mail.serve(mailer));
  return run_orders(port, stock.address(), mail.address(), threads, [&] {
    stock.close();
    mail.close();
  });
}

/// What the two sides of a connection have to say about it.
LinkOptions with_log(std::string who) {
  return {.on_change = [who = std::move(who)](LinkChange change, std::string_view text) {
    if (change == LinkChange::Different || change == LinkChange::Refused) std::cout << who << ": " << text << std::endl;
  }};
}

int orders_alone(uint16_t port, const std::string &stock_at, const std::string &mail_at) {
  auto to_stock = Link::to(stock_at, with_log("stock"));
  if (!to_stock) return say(stock_at, to_stock.error());
  auto to_mail = Link::to(mail_at, with_log("mail"));
  if (!to_mail) return say(mail_at, to_mail.error());
  Dispatcher threads(2);
  threads.spawn(to_stock->run());
  threads.spawn(to_mail->run());
  return run_orders(port, to_stock->address<stock::Api>("stock"), to_mail->address<mail::Api>("mail"), threads, [&] {
    to_stock->close();
    to_mail->close();
  });
}

/// One module in a process of its own, until SIGTERM or SIGINT.
template <typename Api, typename Module>
int alone(const std::string &name, const std::string &where) {
  auto door = Door::listen(where, with_log(name));
  if (!door) return say(where, door.error());
  Module module;
  Inbox<Api> inbox(256);
  door->open(name, inbox.address());
  Dispatcher threads(1);
  for (const int s : {SIGTERM, SIGINT}) (void)threads.get_worker_reactor(0)->register_signal(s, [&](int) { inbox.close(); });
  threads.spawn(door->serve());
  threads.spawn([](Inbox<Api> &i, Module &m, Door &d, Dispatcher &t) -> Task<void> {
    co_await i.serve(m); // until it is closed, and all that was in it is done
    d.close();
    while (d.connections() > 0) co_await sleep(1ms); // the last answers are on their way
    t.stop();
  }(inbox, module, *door, threads));
  threads.run();
  return 0;
}

// ─── The trial: the same questions to each shape ──────────────────────────────

int failed = 0;
void check(const std::string &what, bool ok) {
  failed += ok ? 0 : 1;
  std::cout << (ok ? "ok   " : "FAIL ") << what << std::endl;
}

std::string program;

/// A process of this program with other arguments. What it prints goes into a file.
class Process {
public:
  Process(std::vector<std::string> args, std::string log) : args_(std::move(args)), log_(std::move(log)) { start(); }
  Process(const Process &) = delete;
  Process &operator=(const Process &) = delete;
  ~Process() { kill(); }

  void start() {
    std::vector<char *> argv{program.data()};
    for (auto &a : args_) argv.push_back(a.data());
    argv.push_back(nullptr);
    posix_spawn_file_actions_t files;
    ::posix_spawn_file_actions_init(&files);
    ::posix_spawn_file_actions_addopen(&files, 1, log_.c_str(), O_WRONLY | O_CREAT | O_APPEND, 0600);
    if (::posix_spawnp(&pid_, program.c_str(), &files, nullptr, argv.data(), environ) != 0) pid_ = 0;
    ::posix_spawn_file_actions_destroy(&files);
  }
  void kill() {
    if (pid_ > 0) {
      ::kill(pid_, SIGKILL);
      ::waitpid(pid_, nullptr, 0);
    }
    pid_ = 0;
  }
  /// Asks it to end. True if it did so with 0.
  bool end() {
    int status = 1;
    if (pid_ > 0) {
      ::kill(pid_, SIGTERM);
      ::waitpid(pid_, &status, 0);
    }
    pid_ = 0;
    return status == 0;
  }

private:
  std::vector<std::string> args_;
  std::string log_;
  pid_t pid_ = 0;
};

/// Not one of those that the system gives to connections, or it could be taken before the server has it.
std::string free_port() {
  static int next = 20'000 + ::getpid() % 2'000 * 5;
  for (;; ++next) {
    const int s = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(static_cast<uint16_t>(next));
    const bool is_free = ::bind(s, reinterpret_cast<sockaddr *>(&a), sizeof a) == 0;
    ::close(s);
    if (is_free) return std::to_string(next++);
  }
}

struct Customer {
  std::string url;
  FetchClient client{};

  /// The status, or 0 if there was no response, and the receipt.
  Task<std::pair<int, Receipt>> order(Order o) {
    const auto r = co_await client.request(url + "/orders").post().body(to_json(o)).timeout(5s).send();
    if (!r) {
      std::cout << "     no response: " << r.error().message() << std::endl;
      co_return std::pair{0, Receipt{}};
    }
    co_return std::pair{r->status(), r->status() == 201 ? from_json<Receipt>(r->body()) : Receipt{}};
  }
  Task<int> left(int item) {
    const auto r = co_await client.request(url + "/stock/" + std::to_string(item)).timeout(5s).send();
    co_return r && r->ok() ? std::stoi(std::string(r->body())) : -1;
  }
  Task<bool> ready() {
    for (int i = 0; i < 400; ++i) {
      if (co_await left(1) >= 0) co_return true;
      co_await sleep(25ms);
    }
    co_return false;
  }
};

/// Which orders the mail has heard of. It may say one twice only after it was killed.
std::set<int64_t> mails(const std::string &log) {
  std::set<int64_t> ids;
  std::ifstream in(log);
  for (std::string line; std::getline(in, line);)
    if (line.starts_with("mail: order ")) ids.insert(std::stoll(line.substr(12)));
  return ids;
}

Task<void> ask(std::string shape, std::string port, std::string log, Process &shop, Process *stock, Process *mail) {
  Customer c{.url = "http://127.0.0.1:" + port};
  check(shape + ": it is there", co_await c.ready());
  std::set<int64_t> sold;

  const auto [status, receipt] = co_await c.order({.id = 1, .item = 1, .quantity = 3});
  check(shape + ": an order", status == 201 && receipt.cents == 1350 && receipt.left == 997);
  const auto [again, same] = co_await c.order({.id = 1, .item = 1, .quantity = 3});
  const int64_t left = co_await c.left(1); // no co_await behind a &&: docs/guide/02-core-and-async.md, "What GCC does wrong"
  check(shape + ": the same once more changes nothing", again == 201 && same.left == 997 && left == 997);
  sold.insert(1);
  check(shape + ": no such item, 422", (co_await c.order({.id = 2, .item = 9, .quantity = 1})).first == 422);
  const auto refused = co_await c.order({.id = 3, .item = 3, .quantity = 900});
  const int64_t given_back = co_await c.left(3);
  check(shape + ": not paid, 402, and the stock is given back", refused.first == 402 && given_back == 1000);

  // 150 want one of the last 100, at the same time.
  using Answer = std::pair<int, Receipt>;
  TaskGroup many;
  for (int i = 0; i < 150; ++i)
    many.spawn([](Customer &who, int64_t id) -> Task<Result<Answer>> { co_return co_await who.order({.id = id, .item = 2, .quantity = 1}); }(c, 100 + i));
  const auto answers = co_await many.join_all<Answer>();
  int yes = 0;
  int no = 0;
  for (const auto &[s, r] : *answers) {
    yes += s == 201 ? 1 : 0;
    no += s == 409 ? 1 : 0;
    if (s == 201) sold.insert(r.id);
  }
  const int64_t nothing = co_await c.left(2);
  check(std::format("{}: 150 want the last 100: {} sold, {} sold out", shape, yes, no), yes == 100 && no == 50 && nothing == 0);

  std::vector<double> times;
  for (int i = 0; i < 500; ++i) {
    const auto begin = Clock::now();
    const auto [s, r] = co_await c.order({.id = 1000 + i, .item = 1, .quantity = 1});
    if (s == 201) times.push_back(std::chrono::duration<double, std::micro>(Clock::now() - begin).count());
    sold.insert(1000 + i);
  }
  std::ranges::sort(times);
  check(shape + ": 500 orders, one after the other", times.size() == 500);
  if (times.size() == 500) std::cout << std::format("     {}: an order takes {:.0f} us, 1 of 100 more than {:.0f} us", shape, times[250], times[495]) << std::endl;

  if (stock != nullptr) {
    stock->kill();
    const auto begin = Clock::now();
    const auto away = co_await c.order({.id = 5, .item = 1, .quantity = 1});
    check(shape + ": stock is killed: 503 or 504, and not after long", (away.first == 503 || away.first == 504) && Clock::now() - begin < 2500ms);
    stock->start();
    const bool back = co_await c.ready();
    const auto later = co_await c.order({.id = 5, .item = 1, .quantity = 1});
    check(shape + ": stock is back, and the same order goes through", back && later.first == 201);
    sold.insert(5);
  }
  if (mail != nullptr) {
    for (int i = 0; i < 200 && mails(log) != sold; ++i) co_await sleep(10ms);
    mail->kill();
    check(shape + ": mail is killed: orders go on", (co_await c.order({.id = 6, .item = 1, .quantity = 1})).first == 201);
    sold.insert(6);
    mail->start();
  }
  const auto last = co_await c.order({.id = 7, .item = 1, .quantity = 1});
  sold.insert(7);
  check(shape + ": ends when it is told to", last.first == 201 && shop.end());
  for (int i = 0; i < 300 && mails(log) != sold; ++i) co_await sleep(10ms);
  check(std::format("{}: the mail knows all {} orders, and no others", shape, sold.size()), mails(log) == sold);
  if (stock != nullptr) check(shape + ": so do the others", stock->end() && mail->end());
}

/// There is no mail service. Orders go on, and the end does not take longer the more events are waiting.
Task<void> without_mail(std::string dir) {
  const std::string port = free_port();
  const std::string stock_at = "tcp:127.0.0.1:" + free_port();
  const std::string log = dir + "/without_mail";
  Process stock({"stock", stock_at}, log);
  Process shop({"orders", port, stock_at, "tcp:127.0.0.1:" + free_port()}, log);
  Customer c{.url = "http://127.0.0.1:" + port};
  int yes = co_await c.ready() ? 0 : -1;
  for (int i = 0; i < 200; ++i) yes += (co_await c.order({.id = 1 + i, .item = 1, .quantity = 1})).first == 201 ? 1 : 0;
  check("without mail: 200 orders", yes == 200);
  const auto begin = Clock::now();
  const bool ended = shop.end();
  check("without mail: ends within 5 s all the same", ended && Clock::now() - begin < 5s);
  std::ifstream in(log);
  const std::string text(std::istreambuf_iterator<char>(in), {});
  check("without mail: and says what nobody has heard of", text.contains("orders: 200 events not told") && stock.end());
}

int trial() {
  const auto place = std::filesystem::temp_directory_path() / std::format("shop.{}", ::getpid());
  std::filesystem::create_directory(place);
  Dispatcher threads(1);
  threads.spawn([](std::string dir, Dispatcher &d) -> Task<void> {
    {
      const std::string port = free_port();
      const std::string log = dir + "/monolith";
      Process shop({"all", port}, log);
      co_await ask("one process", port, log, shop, nullptr, nullptr);
    }
    const std::string name = std::format("shm:shop{}", ::getpid());
    const auto apart = [&dir](std::string shape, std::string stock_at, std::string mail_at) -> Task<void> {
      const std::string port = free_port();
      const std::string log = dir + "/" + std::string(shape, 0, shape.find(' '));
      Process shop({"orders", port, stock_at, mail_at}, log); // the others come later: any order will do
      Process stock({"stock", stock_at}, log);
      Process mail({"mail", mail_at}, log);
      co_await ask(shape, port, log, shop, &stock, &mail);
    };
    co_await apart("shared memory", name + ".stock", name + ".mail");
    co_await apart("services", "tcp:127.0.0.1:" + free_port(), "tcp:127.0.0.1:" + free_port());
    co_await without_mail(dir);
    d.stop();
  }(place.string(), threads));
  threads.run();
  if (failed == 0) std::filesystem::remove_all(place);
  else std::cout << "what they have printed: " << place.string() << std::endl;
  return failed == 0 ? 0 : 1;
}

} // namespace

int main(int argc, char **argv) {
  program = argv[0];
  const std::vector<std::string> a(argv + 1, argv + argc);
  if (a.empty()) return trial();
  if (a[0] == "all" && a.size() == 2) return monolith(port_of(a[1]));
  if (a[0] == "orders" && a.size() == 4) return orders_alone(port_of(a[1]), a[2], a[3]);
  if (a[0] == "stock" && a.size() == 2) return alone<stock::Api, Warehouse>("stock", a[1]);
  if (a[0] == "mail" && a.size() == 2) return alone<mail::Api, Mailer>("mail", a[1]);
  std::cout << "all PORT | orders PORT STOCK MAIL | stock WHERE | mail WHERE, with shm:NAME, unix:PATH or tcp:HOST:PORT for STOCK, MAIL and WHERE\n";
  return 2;
}
