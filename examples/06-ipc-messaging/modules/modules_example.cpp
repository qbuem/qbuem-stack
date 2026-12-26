/**
 * @file modules_example.cpp
 * @brief Parts of a program that have an inbox each and know only each other's address.
 *
 * tell        one receiver, no answer
 * ask         one receiver, its answer, a time limit
 * Group       many receivers: tell all, or ask all and take the answers of those who gave one in time
 *
 * What takes long is answered later, while the module goes on with other messages. For what takes minutes there is
 * `Jobs`, see the example of that name.
 *
 * No thread ever waits for another one: who asks is a coroutine that sleeps. Large data is not copied, and a message of
 * high priority overtakes it. The program checks what it shows and ends with 1 if something is wrong.
 *
 * The same modules in several processes: the example `shop`.
 */
#include <qbuem/core/awaiters.hpp>
#include <qbuem/core/dispatcher.hpp>
#include <qbuem/core/offload_pool.hpp>
#include <qbuem/msg.hpp>
#include <qbuem/pipeline/task_group.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <future>
#include <iostream>
#include <memory>
#include <optional>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

using namespace qbuem;
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

// ---- What a shelf understands -----------------------------------------------------------------

namespace shelf {
struct Reserved { int32_t shelf, left; };
struct Reserve { using Answer = Reserved; int32_t quantity; }; // a question
struct Audit { using Answer = int32_t; };                      // a question that takes long
struct PriceChanged { int64_t cents; };                        // an event
struct Picture { Blob bytes; };                                // a large one
using Api = Protocol<Reserve, Audit, PriceChanged, Picture>;
} // namespace shelf

// ---- The modules ------------------------------------------------------------------------------

/// One shelf of the stock. Its inbox gives it one message after the other, so `left_` needs no lock.
class Shelf {
public:
  Shelf(int32_t number, int32_t left, OffloadPool &pool) : number_(number), left_(left), pool_(&pool) {}

  Result<shelf::Reserved> on(shelf::Reserve &m) {
    if (m.quantity > left_) return unexpected(std::make_error_code(std::errc::result_out_of_range));
    left_ -= m.quantity;
    return shelf::Reserved{number_, left_};
  }
  /// Keeps the right to answer, and takes the next message.
  void on(shelf::Audit & /*m*/, Reply<int32_t> reply) { work_.spawn(audit(*pool_, left_, std::move(reply))); }
  void on(shelf::PriceChanged &m) { cents = m.cents; }
  void on(shelf::Picture &m) { bytes_seen += m.bytes.size(); }

  Task<void> run(Inbox<shelf::Api> &inbox) {
    co_await inbox.serve(*this);
    (void)co_await work_.join(); // what has been begun is finished
  }

  std::atomic<int64_t> cents{0};
  std::atomic<size_t> bytes_seen{0};

private:
  /// Has the reply, and a copy of what it needs: `left_` may change while it runs.
  static Task<Result<void>> audit(OffloadPool &pool, int32_t left, Reply<int32_t> reply) {
    reply(co_await pool.run([left] { // blocks a thread, but none that has other things to do
      std::this_thread::sleep_for(10ms);
      return left;
    }));
    co_return Result<void>{};
  }

  int32_t number_, left_;
  OffloadPool *pool_;
  TaskGroup work_;
};

/// The way into the stock. Others get the address of this one and never that of a shelf.
namespace stock {
struct Reserve { using Answer = shelf::Reserved; int32_t quantity; };
using Api = Protocol<Reserve>;
} // namespace stock

class Stock {
public:
  explicit Stock(std::vector<Address<shelf::Api>> shelves) : shelves_(std::move(shelves)) {}
  Task<Result<shelf::Reserved>> on(stock::Reserve &m) {
    if (m.quantity <= 0) co_return unexpected(std::make_error_code(std::errc::invalid_argument)); // checked here once for all shelves
    co_return co_await shelves_[next_++ % shelves_.size()].ask(shelf::Reserve{m.quantity}, 1s);
  }

private:
  std::vector<Address<shelf::Api>> shelves_;
  size_t next_ = 0;
};

// ---- What happens -----------------------------------------------------------------------------

int failed = 0;
void check(std::string_view what, bool ok) {
  std::cout << (ok ? "ok   " : "FAIL ") << what << '\n';
  failed += ok ? 0 : 1;
}

Task<void> story(Address<stock::Api> stock, std::vector<std::unique_ptr<Shelf>> &shelves, std::vector<std::unique_ptr<Inbox<shelf::Api>>> &inboxes, std::promise<void> &done) {
  std::vector<Address<shelf::Api>> all;
  for (const auto &i : inboxes) all.push_back(i->address());
  const Group<shelf::Api> group(all);

  const auto one = co_await stock.ask(stock::Reserve{3}, 1s);
  check("ask: shelf 0 has 7 left", one && one->shelf == 0 && one->left == 7);
  const auto many = co_await stock.ask(stock::Reserve{100}, 1s);
  check("ask: the error of the module is that of the caller", !many && many.error() == std::errc::result_out_of_range);
  const auto wrong = co_await stock.ask(stock::Reserve{-1}, 1s);
  check("entry: refuses before any shelf is asked", !wrong && wrong.error() == std::errc::invalid_argument);

  check("group: tells 3", group.tell(shelf::PriceChanged{950}) == 3);
  const auto counts = co_await group.ask(shelf::Reserve{0}, 1s); // after the price, in each inbox
  check("group: 3 answers", counts.size() == 3 && counts[0] && counts[1] && counts[2]);
  int32_t left = 0;
  for (const auto &c : counts) left += c ? c->left : 0;
  check("group: 27 left in all", left == 27);
  check("group: the price has arrived everywhere", shelves[0]->cents == 950 && shelves[1]->cents == 950 && shelves[2]->cents == 950);

  // 8 MB, twenty times: 20 small messages, and no copy.
  BlobPool pool;
  const auto bytes = pool.make(8 << 20, [](std::span<std::byte> to) { std::memset(to.data(), 1, to.size()); });
  for (int i = 0; bytes && i < 20; ++i) (void)all[1].tell(shelf::Picture{*bytes}, Priority::Low);
  const auto after = co_await all[1].ask(shelf::Reserve{1}, 1s);
  check("large: does not hold up a question", bytes && after);

  // A long question. The module answers others meanwhile.
  std::optional<Result<int32_t>> audited;
  TaskGroup later;
  later.spawn([](Address<shelf::Api> to, std::optional<Result<int32_t>> &out) -> Task<Result<void>> {
    out = co_await to.ask(shelf::Audit{}, 1s);
    co_return Result<void>{};
  }(all[0], audited));
  const auto quick = co_await all[0].ask(shelf::Reserve{0}, 1s);
  check("long: another question is answered first", quick && !audited);
  (void)co_await later.join();
  check("long: its answer comes later", audited && *audited && **audited == 7);

  // One of the three ends. The others still answer, and nobody waits in vain.
  inboxes[2]->close();
  const auto rest = co_await group.ask(shelf::Reserve{0}, 1s);
  check("group: 2 answers and 1 error", rest[0] && rest[1] && !rest[2] && rest[2].error() == std::errc::not_connected);
  check("end: who asks it now knows that nothing was done", surely_not_done(rest[2] ? std::error_code{} : rest[2].error()));

  // How long it takes to ask a module in another thread that sleeps.
  std::vector<double> us;
  for (int i = 0; i < 2000; ++i) {
    const auto begin = Clock::now();
    (void)co_await all[1].ask(shelf::Reserve{0}, 1s);
    us.push_back(std::chrono::duration<double, std::micro>(Clock::now() - begin).count());
  }
  std::ranges::sort(us);
  std::cout << "     asked and answered by another thread: p50 " << us[1000] << " us, p99 " << us[1980] << " us\n";
  done.set_value();
}

int main() {
  OffloadPool pool(2); // for what blocks
  Dispatcher threads(4);
  std::thread running([&] { threads.run(); });

  std::vector<std::unique_ptr<Shelf>> shelves;
  std::vector<std::unique_ptr<Inbox<shelf::Api>>> inboxes;
  std::vector<Address<shelf::Api>> addresses;
  for (int32_t i = 0; i < 3; ++i) {
    shelves.push_back(std::make_unique<Shelf>(i, 10, pool));
    inboxes.push_back(std::make_unique<Inbox<shelf::Api>>(1024));
    addresses.push_back(inboxes.back()->address());
    threads.spawn_on(static_cast<size_t>(i) + 1, shelves.back()->run(*inboxes.back())); // each has a thread. They could also share one
  }
  Stock stock(addresses);
  Inbox<stock::Api> entry(1024);
  threads.spawn_on(0, entry.serve(stock));

  std::promise<void> done;
  threads.spawn_on(0, story(entry.address(), shelves, inboxes, done));
  done.get_future().wait();
  entry.close();
  for (const auto &i : inboxes) i->close();
  check("end: all coroutines have ended", threads.drain(2s) == 0);
  running.join();
  return failed == 0 ? 0 : 1;
}
