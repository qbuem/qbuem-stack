#pragma once

/**
 * @file inbox.hpp
 * @brief A queue for each part of a program: tell, ask, broadcast, ask all. Used by modules_example and jobs_example.
 *
 * Not a part of the library: copy it, and change it as you need.
 */
#include <qbuem/core/task.hpp>
#include <qbuem/pipeline/async_channel.hpp>
#include <qbuem/pipeline/priority_channel.hpp>

#include <chrono>
#include <cstddef>
#include <memory>
#include <span>
#include <system_error>
#include <utility>
#include <variant>
#include <vector>

namespace modules {

using namespace qbuem;

inline std::error_code error(std::errc e) { return std::make_error_code(e); }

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

} // namespace modules
