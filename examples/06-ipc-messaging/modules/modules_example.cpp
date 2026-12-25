/**
 * @file modules_example.cpp
 * @brief Parts of a program that have a queue each and know only each other's address.
 *
 * tell       one receiver, no answer
 * ask        one receiver, its answer, a time limit
 * broadcast  many receivers, no answer
 * ask_all    many receivers, the answers of those who gave one in time
 *
 * No thread ever waits for another one: who asks is a coroutine that sleeps. Large data is not copied, and
 * a message of high priority overtakes it. The program checks what it shows and ends with 1 if something is wrong.
 */
#include <qbuem/core/awaiters.hpp>
#include <qbuem/core/dispatcher.hpp>
#include <qbuem/core/task.hpp>
#include <qbuem/pipeline/async_channel.hpp>
#include <qbuem/pipeline/priority_channel.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <future>
#include <iostream>
#include <memory>
#include <span>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

using namespace qbuem;
using namespace std::chrono_literals;

// ---- What a program needs once ----------------------------------------------------------------

std::error_code error(std::errc e) { return std::make_error_code(e); }

/// Goes with a question. If it is destroyed without an answer, the one who asks hears of it at once.
template <typename A>
class Reply {
public:
  using Channel = AsyncChannel<Result<A>>;
  Reply() : channel_(std::make_shared<Channel>(1)) {}
  Reply(Reply &&) noexcept = default;
  Reply &operator=(Reply &&o) noexcept {
    std::swap(channel_, o.channel_);
    return *this;
  }
  ~Reply() {
    if (channel_) channel_->close();
  }
  void operator()(Result<A> answer) { channel_->try_send(std::move(answer)); }
  [[nodiscard]] std::shared_ptr<Channel> channel() const { return channel_; }

private:
  std::shared_ptr<Channel> channel_;
};

/// A question of type `Q` that is answered with an `A`.
template <typename Q, typename A>
struct Ask {
  Q question;
  Reply<A> reply;
};

/// The queue of a module. `Messages` are all the types that it understands: others do not compile.
template <typename... Messages>
using Inbox = PriorityChannel<std::variant<Messages...>>;

/// Where to send. Stays valid when the module has ended: then sending fails.
template <typename Box>
class Address {
public:
  Address() = default;
  explicit Address(const std::shared_ptr<Box> &box) : box_(box) {}

  /// Never waits. The error says why the module did not get it: `not_connected` or `no_buffer_space`.
  template <typename M>
  Result<void> tell(M message, Priority p = Priority::Normal) const {
    const auto box = box_.lock();
    if (!box || box->is_closed()) return unexpected(error(std::errc::not_connected));
    if (!box->try_send(std::move(message), p)) return unexpected(error(std::errc::no_buffer_space));
    return {};
  }

private:
  std::weak_ptr<Box> box_;
};

using Clock = std::chrono::steady_clock;

template <typename A>
Task<Result<A>> answer(std::shared_ptr<AsyncChannel<Result<A>>> channel, Clock::time_point until) {
  if (auto a = co_await channel->recv_until(until)) co_return std::move(*a);
  // Closed: the module has dropped the question, or has ended. Otherwise it may still be at work on it.
  co_return unexpected(error(channel->is_closed() ? std::errc::connection_reset : std::errc::timed_out));
}

/// The coroutine waits, its thread does not.
template <typename A, typename Box, typename Q>
Task<Result<A>> ask(Address<Box> to, Q question, std::chrono::milliseconds limit) {
  Ask<Q, A> message{std::move(question), {}};
  auto channel = message.reply.channel();
  if (auto sent = to.tell(std::move(message)); !sent) co_return unexpected(sent.error());
  co_return co_await answer<A>(std::move(channel), Clock::now() + limit);
}

template <typename Box, typename M>
size_t broadcast(std::span<const Address<Box>> to, const M &message) {
  size_t reached = 0;
  for (const auto &one : to) reached += one.tell(message).has_value() ? 1 : 0;
  return reached;
}

/// All are asked at once. One result for each, in the order of `to`: those who are late or gone have an error.
template <typename A, typename Box, typename Q>
Task<std::vector<Result<A>>> ask_all(std::vector<Address<Box>> to, Q question, std::chrono::milliseconds limit) {
  const auto until = Clock::now() + limit;
  std::vector<Result<std::shared_ptr<AsyncChannel<Result<A>>>>> asked;
  for (const auto &one : to) {
    Ask<Q, A> message{question, {}};
    auto channel = message.reply.channel();
    if (auto sent = one.tell(std::move(message)); sent) asked.emplace_back(std::move(channel));
    else asked.emplace_back(unexpected(sent.error()));
  }
  std::vector<Result<A>> answers;
  for (auto &channel : asked) {
    if (channel) answers.push_back(co_await answer<A>(*channel, until));
    else answers.push_back(unexpected(channel.error()));
  }
  co_return answers;
}

// ---- The modules ------------------------------------------------------------------------------

struct Reserve { int32_t quantity; };
struct Reserved { int32_t shelf, left; };
struct PriceChanged { int64_t cents; };
struct Picture { std::shared_ptr<const std::vector<std::byte>> bytes; }; // only the owner is passed on
struct Halt {};

using ShelfBox = Inbox<Ask<Reserve, Reserved>, PriceChanged, Picture, Halt>;

/// One shelf of the stock. Only its own coroutine touches `left_`, so there is no lock.
class Shelf {
public:
  Shelf(int32_t number, int32_t left) : number_(number), left_(left) {}
  [[nodiscard]] Address<ShelfBox> address() const { return Address<ShelfBox>(box_); }

  /// One message after the other, until Halt.
  Task<void> run() {
    while (auto message = co_await box_->recv()) {
      if (std::holds_alternative<Halt>(*message)) break;
      if (auto *a = std::get_if<Ask<Reserve, Reserved>>(&*message)) reserve(*a);
      else if (auto *price = std::get_if<PriceChanged>(&*message)) cents.store(price->cents);
      else if (auto *picture = std::get_if<Picture>(&*message)) bytes_seen.fetch_add(picture->bytes->size());
    }
    box_->close();
    while (box_->try_recv()) {} // who still waits for an answer hears that there is none
  }

  std::atomic<int64_t> cents{0};
  std::atomic<size_t> bytes_seen{0};

private:
  void reserve(Ask<Reserve, Reserved> &a) {
    if (a.question.quantity > left_) return a.reply(unexpected(error(std::errc::result_out_of_range)));
    left_ -= a.question.quantity;
    a.reply(Reserved{number_, left_});
  }

  std::shared_ptr<ShelfBox> box_ = std::make_shared<ShelfBox>(1024);
  int32_t number_, left_;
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
  Dispatcher threads(4);
  std::thread running([&] { threads.run(); });

  std::vector<std::unique_ptr<Shelf>> shelves;
  for (int32_t i = 0; i < 3; ++i) shelves.push_back(std::make_unique<Shelf>(i, 10));
  for (size_t i = 0; i < shelves.size(); ++i) threads.spawn_on(i + 1, shelves[i]->run()); // each has a thread

  std::promise<void> done;
  threads.spawn_on(0, story(shelves, done));
  done.get_future().wait();
  check("end: all coroutines have ended", threads.drain(2s) == 0);
  running.join();
  return failed == 0 ? 0 : 1;
}
