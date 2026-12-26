/**
 * @file shop_example.cpp
 * @brief The same shop as a monolith, as processes that share memory, and as services with HTTP.
 *
 *     one process      shop_example all 8080
 *
 *     one machine      shop_example stock shm:tea
 *                      shop_example mail shm:tea
 *                      shop_example orders 8080 shm:tea shm:tea          "tea" is the name of this shop
 *
 *     services         shop_example stock 9001
 *                      shop_example mail 9002
 *                      shop_example orders 8080 http://localhost:9001 http://localhost:9002
 *
 *     curl -d '{"id":1,"item":1,"quantity":2}' http://localhost:8080/orders
 *     curl http://localhost:8080/stock/1
 *
 * They can be started in any order, and each one can be killed and started again. Without arguments the program starts all three
 * shapes one after the other, asks each the same, and kills parts of it.
 *
 * domain.hpp is what the shop does, links.hpp is how its parts reach each other, and here is who starts what.
 * The data is in memory: what a killed process knew is gone. The guide: docs/guide/21-shapes.md
 */

#include "links.hpp"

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

/// "shm:NAME" is shared memory, everything else a port or a URL.
constexpr std::string_view kShm = "shm:";
bool is_shm(const std::string &where) { return where.starts_with(kShm); }

uint16_t port_of(const std::string &text) { return static_cast<uint16_t>(std::stoi(text)); }

/// The orders and their web server, wherever stock and mail are.
int run_orders(uint16_t port, Stock &stock, Mail &mail, Dispatcher &threads) {
  Orders orders(stock, mail);
  if (const auto r = orders.start(threads); !r) return say("orders", r.error());
  std::thread working([&] { threads.run(); });

  App app(2);
  routes(app, orders, stock);
  app.liveness_endpoint();
  app.readiness_endpoint();
  const auto served = app.listen(port); // until SIGTERM or SIGINT; what has been asked is still answered

  threads.spawn([](Orders &o, Dispatcher &d) -> Task<void> {
    co_await o.end();
    d.stop();
  }(orders, threads));
  working.join();
  return served ? 0 : say("orders", served.error());
}

int monolith(uint16_t port) {
  Warehouse stock;
  Mailer mailer;
  MailHere mail(mailer);
  Dispatcher threads(2);
  threads.spawn(mail.run());
  const int status = run_orders(port, stock, mail, threads);
  while (const auto left = mail.take()) mailer.heard(*left);
  return status;
}

int orders(uint16_t port, const std::string &stock_at, const std::string &mail_at) {
  std::unique_ptr<Stock> stock;
  std::unique_ptr<Mail> mail;
  if (is_shm(stock_at)) stock = std::make_unique<StockShm>(stock_at.substr(kShm.size()));
  else stock = std::make_unique<StockHttp>(stock_at);
  if (is_shm(mail_at)) mail = std::make_unique<MailShm>(mail_at.substr(kShm.size()));
  else mail = std::make_unique<MailHttp>(mail_at);
  Dispatcher threads(2);
  return run_orders(port, *stock, *mail, threads);
}

/// Runs until SIGTERM or SIGINT.
template <typename End>
void run_until_told(Dispatcher &threads, End end) {
  for (const int s : {SIGTERM, SIGINT}) {
    (void)threads.get_worker_reactor(0)->register_signal(s, [&](int) {
      end();
      threads.stop();
    });
  }
  threads.run();
}

int stock_shm(const std::string &shop) {
  Warehouse stock;
  auto server = shm::SHMServer::create(stock_name(shop));
  if (!server) return say("stock", server.error());
  Dispatcher threads(1);
  threads.spawn(serve(**server, stock));
  run_until_told(threads, [&] { (*server)->stop(); });
  return 0;
}

int mail_shm(const std::string &shop) {
  Mailer mailer;
  auto channel = shm::SHMChannel<Placed>::open_or_create(mail_name(shop), 256);
  if (!channel) return say("mail", channel.error());
  Dispatcher threads(1);
  threads.spawn(listen(**channel, mailer));
  run_until_told(threads, [] {});
  return 0;
}

template <typename Module>
int over_http(std::string_view who, uint16_t port) {
  Module module;
  App app(1);
  routes(app, module);
  app.liveness_endpoint();
  app.readiness_endpoint();
  const auto served = app.listen(port);
  return served ? 0 : say(who, served.error());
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
  check(shape + ": the same once more changes nothing", again == 201 && same.left == 997 && co_await c.left(1) == 997);
  sold.insert(1);
  check(shape + ": no such item, 422", (co_await c.order({.id = 2, .item = 9, .quantity = 1})).first == 422);
  const auto refused = co_await c.order({.id = 3, .item = 3, .quantity = 900});
  check(shape + ": not paid, 402, and the stock is given back", refused.first == 402 && co_await c.left(3) == 1000);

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
  check(std::format("{}: 150 want the last 100: {} sold, {} sold out", shape, yes, no), yes == 100 && no == 50 && co_await c.left(2) == 0);

  std::vector<double> times;
  for (int i = 0; i < 500; ++i) {
    const auto begin = modules::Clock::now();
    const auto [s, r] = co_await c.order({.id = 1000 + i, .item = 1, .quantity = 1});
    if (s == 201) times.push_back(std::chrono::duration<double, std::micro>(modules::Clock::now() - begin).count());
    sold.insert(1000 + i);
  }
  std::ranges::sort(times);
  check(shape + ": 500 orders, one after the other", times.size() == 500);
  if (times.size() == 500) std::cout << std::format("     {}: an order takes {:.0f} us, 1 of 100 more than {:.0f} us", shape, times[250], times[495]) << std::endl;

  if (stock != nullptr) {
    stock->kill();
    const auto begin = modules::Clock::now();
    const auto away = co_await c.order({.id = 5, .item = 1, .quantity = 1});
    check(shape + ": stock is killed: 503 or 504, and not after long", (away.first == 503 || away.first == 504) && modules::Clock::now() - begin < 2500ms);
    stock->start();
    const bool back = co_await c.ready();
    check(shape + ": stock is back, and the same order goes through", back && (co_await c.order({.id = 5, .item = 1, .quantity = 1})).first == 201);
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
  const std::string stock_port = free_port();
  const std::string log = dir + "/without_mail";
  Process stock({"stock", stock_port}, log);
  Process shop({"orders", port, "http://127.0.0.1:" + stock_port, "http://127.0.0.1:" + free_port()}, log);
  Customer c{.url = "http://127.0.0.1:" + port};
  int yes = co_await c.ready() ? 0 : -1;
  for (int i = 0; i < 200; ++i) yes += (co_await c.order({.id = 1 + i, .item = 1, .quantity = 1})).first == 201 ? 1 : 0;
  check("without mail: 200 orders", yes == 200);
  const auto begin = modules::Clock::now();
  const bool ended = shop.end();
  check("without mail: ends within 5 s all the same", ended && modules::Clock::now() - begin < 5s);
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
    const std::string name = std::format("shop{}", ::getpid());
    const std::string memory = std::string(kShm) + name;
    {
      const std::string port = free_port();
      const std::string log = dir + "/machine";
      Process shop({"orders", port, memory, memory}, log); // the others come later: any order will do
      Process stock({"stock", memory}, log);
      Process mail({"mail", memory}, log);
      co_await ask("shared memory", port, log, shop, &stock, &mail);
      (void)shm::SHMServer::unlink(stock_name(name));
      (void)shm::SHMChannel<Placed>::unlink(mail_name(name));
    }
    {
      const std::string port = free_port();
      const std::string stock_port = free_port();
      const std::string mail_port = free_port();
      const std::string log = dir + "/services";
      Process shop({"orders", port, "http://127.0.0.1:" + stock_port, "http://127.0.0.1:" + mail_port}, log);
      Process stock({"stock", stock_port}, log);
      Process mail({"mail", mail_port}, log);
      co_await ask("services", port, log, shop, &stock, &mail);
    }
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
  if (a[0] == "orders" && a.size() == 4) return orders(port_of(a[1]), a[2], a[3]);
  if (a[0] == "stock" && a.size() == 2) return is_shm(a[1]) ? stock_shm(a[1].substr(kShm.size())) : over_http<Warehouse>("stock", port_of(a[1]));
  if (a[0] == "mail" && a.size() == 2) return is_shm(a[1]) ? mail_shm(a[1].substr(kShm.size())) : over_http<Mailer>("mail", port_of(a[1]));
  std::cout << "all PORT | orders PORT STOCK MAIL | stock PORT | mail PORT, with shm:NAME or http://HOST:PORT for STOCK and MAIL, and shm:NAME for PORT\n";
  return 2;
}
