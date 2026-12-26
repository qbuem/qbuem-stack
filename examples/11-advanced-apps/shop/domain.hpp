#pragma once
// What the shop does. Nothing in this file knows how many programs there are, or how they reach each other.

#include "../../06-ipc-messaging/modules/inbox.hpp"

#include <qbuem/core/awaiters.hpp>
#include <qbuem/core/dispatcher.hpp>
#include <qbuem/pipeline/static_pipeline.hpp>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <iostream>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <system_error>

namespace shop {

using namespace qbuem;
using namespace std::chrono_literals;
using modules::error;

// ─── Messages: values without pointers, so that they can go anywhere ──────────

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
struct Placed { ///< An event: this has happened.
  int64_t id;
  int64_t cents;
};

// ─── What the modules know of each other ──────────────────────────────────────

/// `no_buffer_space`: sold out. `invalid_argument`: there is no such item. All other errors: nobody knows.
class Stock {
public:
  virtual ~Stock() = default;
  virtual Task<Result<int32_t>> reserve(Order order) = 0; ///< How many are left. Twice is like once.
  virtual Task<Result<int32_t>> release(Order order) = 0; ///< Undoes it. Twice is like once.
  virtual Task<Result<int32_t>> left(int32_t item) = 0;
};

class Mail {
public:
  virtual ~Mail() = default;
  virtual Task<Result<void>> tell(Placed event) = 0; ///< An error: try again later.
  virtual void end() {}                              ///< There will be no more.
};

// ─── Stock ────────────────────────────────────────────────────────────────────

class Warehouse : public Stock {
public:
  Task<Result<int32_t>> reserve(Order o) override {
    const std::lock_guard lock(mu_); // no co_await while it is held
    const auto it = items_.find(o.item);
    if (it == items_.end() || o.quantity < 1) co_return unexpected(error(std::errc::invalid_argument));
    if (reserved_.contains(o.id)) co_return it->second;
    if (it->second < o.quantity) co_return unexpected(error(std::errc::no_buffer_space));
    reserved_.insert(o.id);
    co_return it->second -= o.quantity;
  }
  Task<Result<int32_t>> release(Order o) override {
    const std::lock_guard lock(mu_);
    const auto it = items_.find(o.item);
    if (it == items_.end()) co_return unexpected(error(std::errc::invalid_argument));
    if (reserved_.erase(o.id) != 0) it->second += o.quantity;
    co_return it->second;
  }
  Task<Result<int32_t>> left(int32_t item) override {
    const std::lock_guard lock(mu_);
    const auto it = items_.find(item);
    if (it == items_.end()) co_return unexpected(error(std::errc::invalid_argument));
    co_return it->second;
  }

private:
  std::mutex mu_;
  std::map<int32_t, int32_t> items_{{1, 1000}, {2, 100}, {3, 1000}}; // a table of its database
  std::set<int64_t> reserved_;                                       // and another one
};

// ─── Mail ─────────────────────────────────────────────────────────────────────

class Mailer {
public:
  /// Events may come twice.
  void heard(const Placed &e) {
    const std::lock_guard lock(mu_);
    if (sent_.insert(e.id).second) std::cout << "mail: order " << e.id << ", " << e.cents << " cents" << std::endl;
  }

private:
  std::mutex mu_;
  std::set<int64_t> sent_;
};

// ─── Orders ───────────────────────────────────────────────────────────────────

/// A pipeline: reserve ► charge ► store. What it needs of others it asks through the interfaces.
class Orders {
public:
  Orders(Stock &stock, Mail &mail) : stock_(&stock), mail_(&mail) {}

  Result<void> start(Dispatcher &threads) {
    threads.spawn(relay());
    return line_.start(threads);
  }

  /// `permission_denied`: not paid. `resource_unavailable_try_again`: too much to do. Otherwise the errors of Stock.
  Task<Result<Receipt>> place(Order order) {
    auto reply = std::make_shared<modules::Reply<Receipt>>();
    auto channel = reply->channel();
    if (!line_.try_push(Job{.order = order, .receipt = {}, .reply = std::move(reply)}))
      co_return unexpected(error(std::errc::resource_unavailable_try_again));
    co_return co_await modules::answer<Receipt>(std::move(channel), modules::Clock::now() + 3s);
  }

  /// Finish what is there, and tell the events that are left: 2 s for all of them together, however many there are.
  Task<void> end() {
    co_await line_.drain();
    give_up_at_ = (modules::Clock::now() + 2s).time_since_epoch().count();
    outbox_.close();
    while (!told_all_) co_await sleep(1ms);
  }

private:
  struct Job {
    Order order;
    Receipt receipt;
    std::shared_ptr<modules::Reply<Receipt>> reply;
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
      if (r || r.error() == std::errc::invalid_argument || r.error() == std::errc::no_buffer_space) co_return r;
      if (attempt == 4) co_return unexpected(r.error());
      co_await sleep(20ms * attempt * attempt);
    }
  }

  Task<Result<Job>> reserve(Job job) {
    const auto left = co_await insist([&] { return stock_->reserve(job.order); });
    if (!left) co_return refuse(job, left.error());
    job.receipt = {.id = job.order.id, .cents = int64_t{450} * job.order.quantity, .left = *left};
    co_return job;
  }

  Task<Result<Job>> charge(Job job) {
    if (job.receipt.cents <= 100'000) co_return job;
    // The payment is refused, and the stock is reserved already: undo that.
    if (const auto r = co_await insist([&] { return stock_->release(job.order); }); !r)
      std::cout << "orders: somebody has to give back order " << job.order.id << std::endl;
    co_return refuse(job, error(std::errc::permission_denied));
  }

  Task<Result<Job>> store(Job job) {
    // In a database: the order and the event in one transaction.
    const auto [it, is_new] = done_.try_emplace(job.order.id, job.receipt);
    if (is_new) co_await outbox_.send(Placed{.id = job.order.id, .cents = job.receipt.cents});
    (*job.reply)(it->second);
    co_return no_result();
  }

  /// The customer does not wait for the mail. If nobody takes the events they stay here, and at some point orders have to wait.
  Task<void> relay() {
    int lost = 0;
    while (const auto event = co_await outbox_.recv()) {
      bool told = false;
      while (!told && modules::Clock::now().time_since_epoch().count() < give_up_at_) {
        told = (co_await mail_->tell(*event)).has_value();
        if (!told) co_await sleep(50ms);
      }
      lost += told ? 0 : 1;
    }
    mail_->end();
    if (lost != 0) std::cout << "orders: " << lost << " events not told" << std::endl;
    told_all_ = true;
  }

  Stock *stock_;
  Mail *mail_;
  std::map<int64_t, Receipt> done_; // only store() uses it, which has one worker
  AsyncChannel<Placed> outbox_{1024};
  std::atomic<modules::Clock::rep> give_up_at_ = std::numeric_limits<modules::Clock::rep>::max();
  std::atomic<bool> told_all_ = false;
  StaticPipeline<Job, Job> line_ = PipelineBuilder<Job>{}
                                       .add<Job>([this](Job j) { return reserve(std::move(j)); }, {.min_workers = 16, .channel_cap = 256})
                                       .add<Job>([this](Job j) { return charge(std::move(j)); }, {.min_workers = 4})
                                       .add<Job>([this](Job j) { return store(std::move(j)); }, {.min_workers = 1})
                                       .build();
};

} // namespace shop
