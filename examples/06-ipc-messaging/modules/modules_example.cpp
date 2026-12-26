/**
 * @file modules_example.cpp
 * @brief Parts of a program that have a queue each and know only each other's address.
 *
 * tell       one receiver, no answer
 * ask        one receiver, its answer, a time limit
 * broadcast  many receivers, no answer
 * ask_all    many receivers, the answers of those who gave one in time
 *
 * What takes long is answered later, while the module goes on with other messages: with the answer to the question
 * itself, or as a job that reports how far it is.
 *
 * No thread ever waits for another one: who asks is a coroutine that sleeps. Large data is not copied, and
 * a message of high priority overtakes it. The program checks what it shows and ends with 1 if something is wrong.
 */
#include "inbox.hpp"

#include <qbuem/core/awaiters.hpp>
#include <qbuem/core/dispatcher.hpp>
#include <qbuem/core/offload_pool.hpp>
#include <qbuem/core/task.hpp>
#include <qbuem/pipeline/task_group.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <future>
#include <iostream>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

using namespace qbuem;
using namespace modules;
using namespace std::chrono_literals;

// ---- The modules ------------------------------------------------------------------------------

struct Reserve { int32_t quantity; };
struct Reserved { int32_t shelf, left; };
struct PriceChanged { int64_t cents; };
struct Picture { std::shared_ptr<const std::vector<std::byte>> bytes; }; // only the owner is passed on
struct Halt {};

struct Audit {}; // takes long
struct Audited { int32_t left; };

// The same as a job: who starts it gets a number at once, and the rest as messages into a queue of its own.
struct Progress { int32_t job, percent; };
struct Finished { int32_t job; Audited result; };
using ReportBox = Inbox<Progress, Finished>;
struct StartAudit { Address<ReportBox> report_to; };
struct Started { int32_t job; };

using ShelfBox = Inbox<Ask<Reserve, Reserved>, Ask<Audit, Audited>, Ask<StartAudit, Started>, PriceChanged, Picture, Halt>;

/// One shelf of the stock. Only its own coroutine touches `left_`, so there is no lock.
class Shelf {
public:
  Shelf(int32_t number, int32_t left, OffloadPool &pool) : number_(number), left_(left), pool_(&pool) {}
  [[nodiscard]] Address<ShelfBox> address() const { return Address<ShelfBox>(box_); }

  /// One message after the other, until Halt.
  Task<void> run() {
    while (auto message = co_await box_->recv()) {
      if (std::holds_alternative<Halt>(*message)) break;
      if (auto *a = std::get_if<Ask<Reserve, Reserved>>(&*message)) reserve(*a);
      else if (auto *slow = std::get_if<Ask<Audit, Audited>>(&*message)) work_.spawn(audit(*pool_, left_, std::move(slow->reply)));
      else if (auto *start = std::get_if<Ask<StartAudit, Started>>(&*message)) {
        start->reply(Started{++jobs_});
        work_.spawn(audit_job(*pool_, left_, jobs_, start->question.report_to));
      } else if (auto *price = std::get_if<PriceChanged>(&*message)) cents.store(price->cents);
      else if (auto *picture = std::get_if<Picture>(&*message)) bytes_seen.fetch_add(picture->bytes->size());
    }
    box_->close();
    while (box_->try_recv()) {} // who still waits for an answer hears that there is none
    (void)co_await work_.join(); // what has been begun is finished
  }

  std::atomic<int64_t> cents{0};
  std::atomic<size_t> bytes_seen{0};

private:
  void reserve(Ask<Reserve, Reserved> &a) {
    if (a.question.quantity > left_) return a.reply(unexpected(error(std::errc::result_out_of_range)));
    left_ -= a.question.quantity;
    a.reply(Reserved{number_, left_});
  }

  static Audited count(int32_t left) { // blocks its thread
    std::this_thread::sleep_for(10ms);
    return {left};
  }

  /// Has the reply, and a copy of what it needs: `left_` may change while it runs.
  static Task<Result<void>> audit(OffloadPool &pool, int32_t left, Reply<Audited> reply) {
    reply(co_await pool.run([left] { return count(left); }));
    co_return Result<void>{};
  }

  static Task<Result<void>> audit_job(OffloadPool &pool, int32_t left, int32_t job, Address<ReportBox> to) {
    for (int32_t percent = 25; percent < 100; percent += 25) {
      (void)co_await pool.run([left] { return count(left); });
      if (!to.tell(Progress{job, percent})) co_return Result<void>{}; // nobody is interested any more
    }
    (void)to.tell(Finished{job, {left}});
    co_return Result<void>{};
  }

  std::shared_ptr<ShelfBox> box_ = std::make_shared<ShelfBox>(1024);
  int32_t number_, left_, jobs_ = 0;
  OffloadPool *pool_;
  TaskGroup work_;
};

/// The way into the stock. Others get this one and never the address of a shelf.
class Stock {
public:
  explicit Stock(std::vector<Address<ShelfBox>> shelves) : shelves_(std::move(shelves)) {}

  Task<Result<Reserved>> reserve(int32_t quantity) {
    if (quantity <= 0) co_return unexpected(error(std::errc::invalid_argument)); // checked here once for all shelves
    co_return co_await ask<Reserved>(shelves_[next_.fetch_add(1) % shelves_.size()], Reserve{quantity}, 1s);
  }
  Task<std::vector<Result<Reserved>>> count() { return ask_all<Reserved>(shelves_, Reserve{0}, 1s); }
  size_t price(int64_t cents) { return broadcast<ShelfBox>(shelves_, PriceChanged{cents}); }

private:
  std::vector<Address<ShelfBox>> shelves_;
  std::atomic<size_t> next_{0};
};

// ---- What happens -----------------------------------------------------------------------------

int failed = 0;
void check(std::string_view what, bool ok) {
  std::cout << (ok ? "ok   " : "FAIL ") << what << '\n';
  failed += ok ? 0 : 1;
}

Task<void> story(std::vector<std::unique_ptr<Shelf>> &shelves, std::promise<void> &done) {
  std::vector<Address<ShelfBox>> all;
  for (const auto &s : shelves) all.push_back(s->address());
  Stock stock(all);

  const auto one = co_await stock.reserve(3);
  check("ask: shelf 0 has 7 left", one && one->shelf == 0 && one->left == 7);
  const auto many = co_await stock.reserve(100);
  check("ask: the error of the module is that of the caller", !many && many.error() == std::errc::result_out_of_range);
  const auto wrong = co_await stock.reserve(-1);
  check("entry: refuses before any shelf is asked", !wrong && wrong.error() == std::errc::invalid_argument);

  check("broadcast: reaches 3", stock.price(950) == 3);
  const auto counts = co_await stock.count(); // after the broadcast, in each queue
  check("ask_all: 3 answers", counts.size() == 3 && counts[0] && counts[1] && counts[2]);
  int32_t left = 0;
  for (const auto &c : counts) left += c ? c->left : 0;
  check("ask_all: 27 left in all", left == 27);
  check("broadcast: has arrived everywhere", shelves[0]->cents == 950 && shelves[1]->cents == 950 && shelves[2]->cents == 950);

  // 8 MB, twenty times: 20 messages of a few bytes, and no copy.
  const auto bytes = std::make_shared<const std::vector<std::byte>>(8 << 20);
  for (int i = 0; i < 20; ++i) (void)all[1].tell(Picture{bytes}, Priority::Low);
  const auto after = co_await ask<Reserved>(all[1], Reserve{1}, 1s);
  check("large: does not hold up a question", after.has_value());

  // A long question. The module answers others meanwhile.
  Ask<Audit, Audited> slow;
  const auto later = slow.reply.channel();
  (void)all[0].tell(std::move(slow));
  const auto quick = co_await ask<Reserved>(all[0], Reserve{0}, 1s);
  check("long: another question is answered first", quick && later->size_approx() == 0);
  const auto audited = co_await answer<Audited>(later, Clock::now() + 1s);
  check("long: its answer comes later", audited && audited->left == 7);

  // As a job.
  const auto reports = std::make_shared<ReportBox>(16);
  const auto job = co_await ask<Started>(all[0], StartAudit{Address<ReportBox>(reports)}, 1s);
  int heard = 0;
  std::optional<Finished> finished;
  while (job && !finished) {
    auto m = co_await reports->recv();
    if (std::holds_alternative<Progress>(*m)) ++heard;
    else finished = std::get<Finished>(*m);
  }
  check("job: 3 reports, then the result", heard == 3 && finished && finished->job == job->job && finished->result.left == 7);

  // One of the three ends. The others still answer, and nobody waits in vain.
  (void)all[2].tell(Halt{}, Priority::High);
  while (all[2].tell(PriceChanged{1})) co_await sleep(1);
  const auto rest = co_await stock.count();
  check("ask_all: 2 answers and 1 error", rest[0] && rest[1] && !rest[2] && rest[2].error() == std::errc::not_connected);

  // How long it takes to ask a module in another thread that sleeps.
  std::vector<double> us;
  for (int i = 0; i < 2000; ++i) {
    const auto begin = Clock::now();
    (void)co_await ask<Reserved>(all[1], Reserve{0}, 1s);
    us.push_back(std::chrono::duration<double, std::micro>(Clock::now() - begin).count());
  }
  std::ranges::sort(us);
  std::cout << "     asked and answered by another thread: p50 " << us[1000] << " us, p99 " << us[1980] << " us\n";

  for (const auto &a : all) (void)a.tell(Halt{}, Priority::High);
  done.set_value();
}

int main() {
  OffloadPool pool(2); // for what blocks
  Dispatcher threads(4);
  std::thread running([&] { threads.run(); });

  std::vector<std::unique_ptr<Shelf>> shelves;
  for (int32_t i = 0; i < 3; ++i) shelves.push_back(std::make_unique<Shelf>(i, 10, pool));
  for (size_t i = 0; i < shelves.size(); ++i) threads.spawn_on(i + 1, shelves[i]->run()); // each has a thread

  std::promise<void> done;
  threads.spawn_on(0, story(shelves, done));
  done.get_future().wait();
  check("end: all coroutines have ended", threads.drain(2s) == 0);
  running.join();
  return failed == 0 ? 0 : 1;
}
