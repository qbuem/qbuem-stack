#pragma once

/**
 * @file qbuem/msg/spread.hpp
 * @brief The same module several times, on several chips or machines, behind one address: `Spread`.
 * @ingroup qbuem_msg
 *
 * @code
 * Spread<vision::Api> all;
 * all.add("front", front_link->address<vision::Api>("vision"));   // another SoC
 * all.add("rear", rear_link->address<vision::Api>("vision"));     // and one more
 * all.add("here", own_inbox.address());
 *
 * Address<vision::Api> vision = all.address();                    // used like any other
 * auto boxes = co_await vision.ask(vision::Detect{.picture = p}, 50ms);
 *
 * all.at(camera_id).tell(...);                                    // always the same one for the same key
 * @endcode
 *
 * | | goes to |
 * | :-- | :-- |
 * | a question to `address()` | whoever will probably be ready first: by the time it took lately and by what it has to do already |
 * | an event to `address()` | one after the other |
 * | anything to `at(key)` | the one that has this key. For modules that remember something |
 *
 * **If one is gone**, or has no room, the next one gets the message: `not_connected` only comes if all are gone. When it comes back it is
 * used again, by itself.
 *
 * **If one goes while it works on a question** nobody knows what it has done. So the error `connection_reset` goes to whoever asked,
 * unless the message says that it may be done twice:
 *
 * @code
 * struct Detect {
 *   using Answer = Boxes;
 *   static constexpr bool repeatable = true;    // another one is asked, within the same time limit
 *   Blob picture;
 * };
 * @endcode
 *
 * It may be used from any thread.
 * @{
 */

#include <qbuem/common.hpp>
#include <qbuem/core/awaiters.hpp>
#include <qbuem/core/task.hpp>
#include <qbuem/msg/inbox.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace qbuem {

/** @brief A question that may be done twice, and says so. */
template <typename M>
concept Repeatable = Question<M> && std::copy_constructible<M> && requires { requires M::repeatable; };

/** @brief How one of the members of a `Spread` does. */
struct SpreadMember {
  std::string name{};                 ///< As in add().
  uint32_t under_way = 0;             ///< Questions that it has not answered yet.
  uint64_t answered = 0;              ///< Also with an error of its own.
  uint64_t lost = 0;                  ///< Questions during which it has gone.
  std::chrono::nanoseconds usual{0};  ///< From question to answer, lately, with the way there and back. 0: it has not been asked.
};

namespace detail {

/// The same everywhere and for ever: programs on several machines must come to the same result.
constexpr uint64_t mix_key(uint64_t x) noexcept {
  x = (x ^ (x >> 30U)) * 0xbf58476d1ce4e5b9ULL;
  x = (x ^ (x >> 27U)) * 0x94d049bb133111ebULL;
  return x ^ (x >> 31U);
}
constexpr uint64_t key_of(std::string_view s) noexcept {
  uint64_t h = 0xcbf29ce484222325ULL;
  for (const char c : s) h = (h ^ static_cast<uint8_t>(c)) * 0x100000001b3ULL;
  return mix_key(h);
}

/// Whom to ask, and how it went. Times in ns.
class SpreadLoad {
public:
  void begun() noexcept { under_way_.fetch_add(1, std::memory_order_relaxed); }
  /// It has not even got it.
  void taken_back() noexcept { under_way_.fetch_sub(1, std::memory_order_relaxed); }
  void ended(int64_t now, int64_t took, bool well, bool is_lost) noexcept {
    under_way_.fetch_sub(1, std::memory_order_relaxed);
    (is_lost ? lost_ : answered_).fetch_add(1, std::memory_order_relaxed);
    const int64_t before = usual_.load(std::memory_order_relaxed);
    took = std::max<int64_t>(took, 1);
    // To refuse is quick, and must not make it look fast. Two at once: one of them counts.
    usual_.store(before == 0 ? took : std::max<int64_t>(well ? before + (took - before) / 8 : before, 1), std::memory_order_relaxed);
    const uint32_t bad = bad_.load(std::memory_order_relaxed);
    bad_.store(well ? bad / 4 : bad + (kAll - bad) / 4, std::memory_order_relaxed);
    last_.store(now, std::memory_order_relaxed);
  }
  /**
   * When it would be ready with one more, about. What is long ago counts less, so that a slow one gets another chance. To refuse
   * is quick: so one that did it more often than not comes after all others, but for one question in a second. If that goes well
   * a few times it is one of them again.
   */
  [[nodiscard]] double score(int64_t now) const noexcept {
    const auto ago = static_cast<double>(std::max<int64_t>(now - last_.load(std::memory_order_relaxed), 0));
    const double bad = ago < 1e9 ? static_cast<double>(bad_.load(std::memory_order_relaxed)) / kAll : 0;
    const double usual = std::max(static_cast<double>(usual_.load(std::memory_order_relaxed)) * 2e9 / (2e9 + ago), 1.0);
    return (under_way_.load(std::memory_order_relaxed) + 1.0) * usual * (1 + 15 * bad) + (bad > 0.5 ? kLast : 0);
  }
  void tell(SpreadMember &m) const noexcept {
    m.under_way = under_way_.load(std::memory_order_relaxed);
    m.answered = answered_.load(std::memory_order_relaxed);
    m.lost = lost_.load(std::memory_order_relaxed);
    m.usual = std::chrono::nanoseconds(usual_.load(std::memory_order_relaxed));
  }

private:
  static constexpr uint32_t kAll = 1U << 16U;
  static constexpr double kLast = 1e18;
  std::atomic<uint32_t> under_way_{0}, bad_{0}; ///< And the share of errors lately, of kAll.
  std::atomic<int64_t> usual_{0}, last_{0};
  std::atomic<uint64_t> answered_{0}, lost_{0};
};

template <typename P>
class SpreadPort final : public Port<P>, public std::enable_shared_from_this<SpreadPort<P>> {
public:
  using Any = typename P::Any;
  struct Member {
    Member(std::string n, Address<P> a) : name(std::move(n)), key(key_of(name)), address(std::move(a)) {}
    std::string name;
    uint64_t key;
    Address<P> address;
    SpreadLoad load{};
  };
  using Members = std::vector<std::shared_ptr<Member>>;

  [[nodiscard]] std::shared_ptr<const Members> list() const {
    const std::lock_guard lock(mu_);
    return members_;
  }
  template <typename F>
  void change(F f) {
    const std::lock_guard lock(mu_);
    auto next = std::make_shared<Members>(*members_);
    f(*next);
    members_ = std::move(next);
  }

  Result<void> push(Any &any, Priority p) override {
    return std::visit([&]<typename M>(Envelope<M> &e) -> Result<void> {
      if constexpr (Question<M>) return ask(e.message, e.reply, e.until, p, 0, nullptr);
      else return tell(any, p);
    }, any);
  }

  Task<Result<void>> push_until(Any any, Priority p, MsgTime until) override { return wait_for_room(this->shared_from_this(), std::move(any), p, until); }

private:
  static int64_t now() noexcept { return std::chrono::nanoseconds(std::chrono::steady_clock::now().time_since_epoch()).count(); }

  /// The most useful of what several have said.
  static void note(std::error_code &all, std::error_code e) noexcept {
    if (!all || all == std::errc::not_connected) all = e;
  }

  static Task<Result<void>> wait_for_room(std::shared_ptr<SpreadPort> self, Any any, Priority p, MsgTime until) {
    for (std::chrono::microseconds pause{100};; pause = std::min(pause * 2, std::chrono::microseconds(10'000))) {
      auto r = self->push(any, p);
      const auto left = until - std::chrono::steady_clock::now();
      if (r || r.error() != std::errc::no_buffer_space || left <= MsgTime::duration::zero()) co_return r;
      co_await AsyncSleep(std::min<std::chrono::nanoseconds>(left, pause));
    }
  }

  Result<void> tell(Any &any, Priority p) {
    const auto all = list();
    std::error_code why = std::make_error_code(std::errc::not_connected);
    const size_t first = next_.fetch_add(1, std::memory_order_relaxed);
    for (size_t i = 0; i < all->size(); ++i) {
      const auto &port = port_of((*all)[(first + i) % all->size()]->address);
      if (!port) continue;
      auto r = port->push(any, p); // takes it only if it succeeds
      if (r) return r;
      note(why, r.error());
    }
    return std::unexpected(why);
  }

  /// Hears the answer first.
  template <typename M>
  struct Watch final : AnswerSink<typename M::Answer> {
    using A = typename M::Answer;
    struct Nothing {};
    std::shared_ptr<SpreadPort> spread;
    std::shared_ptr<Member> member;
    Reply<A> reply;
    std::conditional_t<Repeatable<M>, std::optional<M>, Nothing> again{};
    MsgTime until;
    Priority priority;
    size_t tries;
    int64_t begun = 0;

    void give(Result<A> answer) noexcept override {
      if (!member) return; // it was refused, and the reply has been taken back
      const std::shared_ptr<Member> who = std::exchange(member, nullptr);
      const bool is_lost = !answer && answer.error() == std::errc::connection_reset;
      const int64_t at = now();
      who->load.ended(at, at - begun, answer.has_value(), is_lost);
      if constexpr (Repeatable<M>) {
        // Not for ever: it may be the question that ends them.
        try {
          if (!answer && (is_lost || surely_not_done(answer.error())) && tries < 3 && std::chrono::steady_clock::now() < until)
            if (spread->ask(*again, reply, until, priority, tries + 1, who.get())) return;
        } catch (...) {} // NOLINT(bugprone-empty-catch): no memory for another try, so this is the answer
      }
      reply(std::move(answer));
    }
  };

  /// Takes the message and the reply only if somebody has got them.
  template <typename M>
  Result<void> ask(M &message, Reply<typename M::Answer> &reply, MsgTime until, Priority p, size_t tries, const Member *not_this) {
    const auto all = list();
    const int64_t at = now();
    std::vector<std::pair<double, size_t>> order;
    order.reserve(all->size());
    const size_t first = next_.fetch_add(1, std::memory_order_relaxed);
    for (size_t i = 0; i < all->size(); ++i) { // begins with another one each time, for those that are the same
      const size_t k = (first + i) % all->size();
      if ((*all)[k].get() != not_this) order.emplace_back((*all)[k]->load.score(at), k);
    }
    std::ranges::stable_sort(order, {}, &std::pair<double, size_t>::first);

    const auto watch = std::make_shared<Watch<M>>();
    if constexpr (Repeatable<M>) watch->again.emplace(message);
    watch->spread = this->shared_from_this();
    watch->reply = std::move(reply);
    watch->until = until;
    watch->priority = p;
    watch->tries = tries;
    Any any(std::in_place_type<Envelope<M>>, std::move(message), Reply<typename M::Answer>(watch), until);
    std::error_code why = std::make_error_code(std::errc::not_connected);
    const auto take_back = [&] {
      watch->member = nullptr;
      reply = std::move(watch->reply);
      message = std::move(std::get<Envelope<M>>(any).message);
    };
    for (const auto &[score, k] : order) {
      const std::shared_ptr<Member> &m = (*all)[k];
      const auto &port = port_of(m->address);
      if (!port) continue;
      watch->member = m; // before: the answer may be there at once, in another thread
      watch->begun = now();
      m->load.begun();
      try {
        if (auto r = port->push(any, p)) return r;
        else note(why, r.error());
      } catch (...) {
        m->load.taken_back();
        take_back();
        throw;
      }
      m->load.taken_back();
    }
    take_back();
    return std::unexpected(why);
  }

  mutable std::mutex mu_;
  std::shared_ptr<const Members> members_ = std::make_shared<const Members>();
  std::atomic<size_t> next_{0};
};

} // namespace detail

/** @brief Several modules that can do the same. See the top of this file. */
template <typename P>
class Spread {
public:
  Spread() : port_(std::make_shared<detail::SpreadPort<P>>()) {}

  /**
   * @brief One more, from any thread.
   * @param name By it `at()` finds the member for a key, so give it the same name in all programs. One that is there already is replaced.
   */
  void add(std::string name, Address<P> address) {
    auto m = std::make_shared<Member>(std::move(name), std::move(address));
    port_->change([&](auto &all) {
      std::erase_if(all, [&](const auto &o) { return o->name == m->name; });
      all.push_back(std::move(m));
    });
  }
  /// It gets nothing new. What it has it will answer.
  void remove(std::string_view name) {
    port_->change([&](auto &all) { std::erase_if(all, [&](const auto &o) { return o->name == name; }); });
  }

  /// Of all together. May outlive this object.
  [[nodiscard]] Address<P> address() const noexcept { return Address<P>(port_); }

  /**
   * @brief The one that has this key, whether it is there at the moment or not.
   *
   * With the same names every program finds the same one. When a member is added or removed only the keys go elsewhere that have to.
   */
  [[nodiscard]] Address<P> at(uint64_t key) const {
    const auto all = port_->list();
    const Member *best = nullptr;
    uint64_t most = 0;
    for (const auto &m : *all)
      if (const uint64_t v = detail::mix_key(m->key ^ detail::mix_key(key + 0x9e3779b97f4a7c15ULL)); best == nullptr || v > most) {
        best = m.get();
        most = v;
      }
    return best != nullptr ? best->address : Address<P>();
  }
  /// The same for a name.
  [[nodiscard]] Address<P> at(std::string_view key) const { return at(detail::key_of(key)); }

  /// How they do, in the order in which they were added.
  [[nodiscard]] std::vector<SpreadMember> members() const {
    std::vector<SpreadMember> out;
    for (const auto &m : *port_->list()) m->load.tell(out.emplace_back(SpreadMember{.name = m->name}));
    return out;
  }

private:
  using Member = typename detail::SpreadPort<P>::Member;
  std::shared_ptr<detail::SpreadPort<P>> port_;
};

} // namespace qbuem

/** @} */
