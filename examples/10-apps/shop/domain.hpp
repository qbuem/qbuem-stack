#pragma once
// What the shop does. Nothing in this file knows how many programs there are, or how they reach each other.

#include <qbuem/core/awaiters.hpp>
#include <qbuem/core/dispatcher.hpp>
#include <qbuem/msg.hpp>
#include <qbuem/pipeline/static_pipeline.hpp>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <iostream>
#include <limits>
#include <map>
#include <memory>
#include <set>
#include <system_error>
#include <utility>

namespace shop {

using namespace qbuem;
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

inline std::unexpected<std::error_code> error(std::errc e) { return unexpected(std::make_error_code(e)); }

// ─── Messages: plain structs, so that they can go anywhere ────────────────────

struct Order {
  int64_t id; ///< Chosen by the customer's program. The same one again is the same order.
  int32_t item;
  int32_t quantity;
};
struct Receipt {
  int64_t id;
  int64_t cents;
  int32_t left;
};

/// `result_out_of_range`: sold out. `invalid_argument`: there is no such item. All other errors: it is not known, or not done.
namespace stock {
struct Reserve { ///< How many are left. Twice is like once.
  using Answer = int32_t;
  Order order;
};
struct Release { ///< Undoes it. Twice is like once.
  using Answer = int32_t;
  Order order;
};
struct Left {
  using Answer = int32_t;
  int32_t item;
};
using Api = Protocol<Reserve, Release, Left>;
} // namespace stock

namespace mail {
struct Placed { ///< This has happened. The answer is only that somebody has heard it.
  using Answer = void;
  int64_t id;
  int64_t cents;
};
using Api = Protocol<Placed>;
} // namespace mail

namespace orders {
struct Place { ///< `permission_denied`: not paid. `resource_unavailable_try_again`: too much to do. Otherwise the errors of the stock.
  using Answer = Receipt;
  Order order;
};
using Api = Protocol<Place>;
} // namespace orders

// ─── Stock ────────────────────────────────────────────────────────────────────

/// Takes one message after the other, so it needs no lock.
class Warehouse {
public:
  Result<int32_t> on(stock::Reserve &m) {
    const Order &o = m.order;
    const auto it = items_.find(o.item);
    if (it == items_.end() || o.quantity < 1) return error(std::errc::invalid_argument);
    if (reserved_.contains(o.id)) return it->second;
    if (it->second < o.quantity) return error(std::errc::result_out_of_range);
    reserved_.insert(o.id);
    return it->second -= o.quantity;
  }
  Result<int32_t> on(stock::Release &m) {
    const auto it = items_.find(m.order.item);
    if (it == items_.end()) return error(std::errc::invalid_argument);
    if (reserved_.erase(m.order.id) != 0) it->second += m.order.quantity;
    return it->second;
  }
  Result<int32_t> on(stock::Left &m) {
    const auto it = items_.find(m.item);
    if (it == items_.end()) return error(std::errc::invalid_argument);
    return it->second;
  }

private:
  std::map<int32_t, int32_t> items_{{1, 1000}, {2, 100}, {3, 1000}}; // a table of its database
  std::set<int64_t> reserved_;                                       // and another one
};

// ─── Mail ─────────────────────────────────────────────────────────────────────

class Mailer {
public:
  /// Events may come twice.
  void on(mail::Placed &e) {
    if (sent_.insert(e.id).second) std::cout << "mail: order " << e.id << ", " << e.cents << " cents" << std::endl;
  }

private:
  std::set<int64_t> sent_;
};

// ─── Orders ───────────────────────────────────────────────────────────────────

/// A pipeline: reserve ► charge ► store. What it needs of others it asks at their addresses.
class Orders {
public:
  Orders(Address<stock::Api> stock, Address<mail::Api> mail) : stock_(std::move(stock)), mail_(std::move(mail)) {}

  Result<void> start(Dispatcher &threads) {
    threads.spawn(relay());
    return line_.start(threads);
  }

  /// The answer comes from the end of the pipeline, while this already takes the next order.
  void on(orders::Place &m, Reply<Receipt> reply) {
    Job job{.order = m.order, .receipt = {}, .reply = std::make_shared<Reply<Receipt>>(std::move(reply))};
    const auto answer = job.reply;
    if (!line_.try_push(std::move(job))) (*answer)(error(std::errc::resource_unavailable_try_again));
  }

  /// Finish what is there, and tell the events that are left: 2 s for all of them together, however many there are.
  Task<void> end() {
    co_await line_.drain();
    give_up_at_ = (Clock::now() + 2s).time_since_epoch().count();
    outbox_.close();
    while (!told_all_) co_await sleep(1ms);
  }

private:
  struct Job {
    Order order;
    Receipt receipt;
    std::shared_ptr<Reply<Receipt>> reply; // the pipeline copies jobs
  };

  static Result<Job> refuse(const Job &job, std::error_code why) {
    (*job.reply)(unexpected(why));
    return no_result(); // its way ends here
  }

  /// Something that may be done twice is tried again if nobody knows how it went. Only here: not in the layers below, too.
  template <typename F>
  static Task<Result<int32_t>> insist(F ask) {
    for (int attempt = 1;; ++attempt) {
      auto r = co_await ask();
      if (r || r.error() == std::errc::invalid_argument || r.error() == std::errc::result_out_of_range) co_return r;
      if (attempt == 4) co_return unexpected(r.error());
      co_await sleep(20ms * attempt * attempt);
    }
  }

  Task<Result<Job>> reserve(Job job) {
    const auto left = co_await insist([&] { return stock_.ask(stock::Reserve{job.order}, 300ms); });
    if (!left) co_return refuse(job, left.error());
    job.receipt = {.id = job.order.id, .cents = int64_t{450} * job.order.quantity, .left = *left};
    co_return job;
  }

  Task<Result<Job>> charge(Job job) {
    if (job.receipt.cents <= 100'000) co_return job;
    // The payment is refused, and the stock is reserved already: undo that.
    if (const auto r = co_await insist([&] { return stock_.ask(stock::Release{job.order}, 300ms); }); !r)
      std::cout << "orders: somebody has to give back order " << job.order.id << std::endl;
    co_return refuse(job, std::make_error_code(std::errc::permission_denied));
  }

  Task<Result<Job>> store(Job job) {
    // In a database: the order and the event in one transaction.
    const auto [it, is_new] = done_.try_emplace(job.order.id, job.receipt);
    if (is_new) co_await outbox_.send(mail::Placed{.id = job.order.id, .cents = job.receipt.cents});
    (*job.reply)(it->second);
    co_return no_result();
  }

  /// The customer does not wait for the mail. If nobody takes the events they stay here, and at some point orders have to wait.
  Task<void> relay() {
    int lost = 0;
    while (const auto event = co_await outbox_.recv()) {
      bool told = false;
      while (!told && Clock::now().time_since_epoch().count() < give_up_at_) {
        told = (co_await mail_.ask(*event, 300ms)).has_value();
        if (!told) co_await sleep(50ms);
      }
      lost += told ? 0 : 1;
    }
    if (lost != 0) std::cout << "orders: " << lost << " events not told" << std::endl;
    told_all_ = true;
  }

  Address<stock::Api> stock_;
  Address<mail::Api> mail_;
  std::map<int64_t, Receipt> done_; // only store() uses it, which has one worker
  AsyncChannel<mail::Placed> outbox_{1024};
  std::atomic<Clock::rep> give_up_at_ = std::numeric_limits<Clock::rep>::max();
  std::atomic<bool> told_all_ = false;
  StaticPipeline<Job, Job> line_ = PipelineBuilder<Job>{}
                                       .add<Job>([this](Job j) { return reserve(std::move(j)); }, {.min_workers = 16, .channel_cap = 256})
                                       .add<Job>([this](Job j) { return charge(std::move(j)); }, {.min_workers = 4})
                                       .add<Job>([this](Job j) { return store(std::move(j)); }, {.min_workers = 1})
                                       .build();
};

} // namespace shop
