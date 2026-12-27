#pragma once

/**
 * @file qbuem/net/dns.hpp
 * @brief Find the addresses of a host without blocking the reactor.
 * @defgroup qbuem_dns DNS
 * @ingroup qbuem_net
 *
 * @code
 * auto address = co_await DnsResolver::resolve("example.com", 80);
 * if (!address) std::println("{}", address.error().message());
 * auto stream = co_await connect_tcp("example.com", 80);        // tries all addresses
 * @endcode
 *
 * It asks the system (`getaddrinfo()`), so /etc/hosts and the like are respected. That call
 * blocks: it runs in threads for that purpose, up to 16 and created when needed, and more lookups
 * wait for a free one. Nothing is cached here; whether the system does it depends on the system.
 * Going to a thread and back costs some 5 to 20 µs, an address in place of a name costs nothing.
 * @{
 */

#include <qbuem/common.hpp>
#include <qbuem/core/cancel.hpp>
#include <qbuem/core/offload_pool.hpp>
#include <qbuem/core/task.hpp>
#include <qbuem/net/socket_addr.hpp>
#include <qbuem/net/tcp_stream.hpp>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <coroutine>
#include <functional>
#include <mutex>
#include <netdb.h>
#include <new>
#include <optional>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>

namespace qbuem {

/** @brief The errors of `getaddrinfo()`: EAI_NONAME, EAI_AGAIN, ... */
inline const std::error_category &dns_category() noexcept {
  static const struct : std::error_category {
    [[nodiscard]] const char *name() const noexcept override { return "dns"; }
    [[nodiscard]] std::string message(int e) const override { return ::gai_strerror(e); }
  } category;
  return category;
}

/// Finds the addresses of a host with `getaddrinfo()`, in threads, so that no reactor waits.
class DnsResolver {
public:
  /** @brief Lookups that can run at the same time in this process. */
  static constexpr size_t kMaxThreads = 16;

  /**
   * @brief Remember the addresses of names for so long. 0, as it is at first: ask the system each time.
   *
   * The system does not say how long an address is good for, so this is for you to decide: until
   * then connections go to the old address. Failures are not remembered. For the whole process.
   */
  static void keep_for(std::chrono::nanoseconds time) {
    Cache &c = cache();
    const std::lock_guard lock(c.mu);
    c.keep = std::max(time, std::chrono::nanoseconds(0));
    c.is_on.store(c.keep.count() > 0, std::memory_order_relaxed);
    c.names.clear();
  }

  /**
   * @brief All addresses of a host, never none, best first in the opinion of the system.
   * @param host A name, or an IPv4 or IPv6 address (without brackets). "localhost" and names below
   *             it are this machine, whatever the system says (RFC 6761).
   */
  [[nodiscard]] static Step<Result<std::vector<SocketAddr>>> resolve_all(std::string host, uint16_t port) {
    if (host.empty() || host.find('\0') != std::string::npos)
      return std::unexpected(std::make_error_code(std::errc::invalid_argument));
    if (const auto a = literal(host, port)) return Result<std::vector<SocketAddr>>(std::in_place, 1, *a);
    if (is_localhost(host)) return Result<std::vector<SocketAddr>>({*SocketAddr::from_ipv4("127.0.0.1", port), *SocketAddr::from_ipv6("::1", port)});
    if (cache().is_on.load(std::memory_order_relaxed))
      if (auto known = cache().find(host)) {
        for (SocketAddr &a : *known) a = with_port(a, port);
        return Result<std::vector<SocketAddr>>(std::move(*known));
      }
    return ask(std::move(host), port);
  }

  /** @brief One address of a host: the first for IPv4, or if there is none, for IPv6. */
  [[nodiscard]] static Step<Result<SocketAddr>> resolve(std::string host, uint16_t port) {
    if (host.find('\0') == std::string::npos)
      if (const auto a = literal(host, port)) return Result<SocketAddr>(*a);
    auto all = resolve_all(std::move(host), port);
    if (all.await_ready()) return best(all.await_resume());
    return [](Step<Result<std::vector<SocketAddr>>> a) -> Task<Result<SocketAddr>> { co_return best(co_await a); }(std::move(all));
  }

private:
  static Result<SocketAddr> best(const Result<std::vector<SocketAddr>> &all) {
    if (!all) return std::unexpected(all.error());
    for (const SocketAddr &a : *all)
      if (a.family() == SocketAddr::Family::IPv4) return a;
    return all->front();
  }
  static bool is_localhost(std::string_view host) noexcept {
    if (host.ends_with('.')) host.remove_suffix(1);
    constexpr std::string_view kName = "localhost";
    if (host.size() < kName.size()) return false;
    const size_t at = host.size() - kName.size();
    return (at == 0 || host[at - 1] == '.') &&
           std::ranges::equal(host.substr(at), kName, [](char a, char b) { return (a >= 'A' && a <= 'Z' ? a + 32 : a) == b; });
  }

  struct Cache {
    static constexpr size_t kMost = 1024;
    /// Lets the cache be searched with a string_view.
    struct Hash {
      /// For the standard library.
      using is_transparent = void;
      /// The hash of a name.
      size_t operator()(std::string_view s) const noexcept { return std::hash<std::string_view>{}(s); }
    };
    /// What is known about a host.
    struct Known {
      /// Its addresses.
      std::vector<SocketAddr> addresses;
      /// Not used any more after that.
      std::chrono::steady_clock::time_point until;
    };
    std::optional<std::vector<SocketAddr>> find(std::string_view host) {
      const std::lock_guard lock(mu);
      const auto it = names.find(host);
      if (it == names.end() || it->second.until <= std::chrono::steady_clock::now()) return std::nullopt;
      return it->second.addresses;
    }
    void put(const std::string &host, const std::vector<SocketAddr> &addresses) {
      const std::lock_guard lock(mu);
      if (keep.count() == 0) return;
      const auto now = std::chrono::steady_clock::now();
      if (names.size() >= kMost && !names.contains(host)) {
        std::erase_if(names, [&](const auto &n) { return n.second.until <= now; });
        if (names.size() >= kMost) names.erase(names.begin());
      }
      const bool ends = keep < std::chrono::steady_clock::time_point::max() - now;
      names[host] = {addresses, ends ? now + std::chrono::duration_cast<std::chrono::steady_clock::duration>(keep) : std::chrono::steady_clock::time_point::max()};
    }
    std::atomic<bool> is_on{false};
    std::mutex mu;
    std::chrono::nanoseconds keep{0};
    std::unordered_map<std::string, Known, Hash, std::equal_to<>> names;
  };
  static Cache &cache() {
    static Cache &c = *new Cache; // NOLINT(cppcoreguidelines-owning-memory): lookups may outlast the end of main()
    return c;
  }
  static SocketAddr with_port(const SocketAddr &a, uint16_t port) {
    sockaddr_storage s{};
    socklen_t n{};
    (void)a.to_sockaddr(s, n);
    if (s.ss_family == AF_INET6) return SocketAddr::from_sockaddr_in6(*reinterpret_cast<const sockaddr_in6 *>(&s), port);
    return SocketAddr::from_sockaddr_in(*reinterpret_cast<const sockaddr_in *>(&s), port);
  }

  static std::optional<SocketAddr> literal(const std::string &host, uint16_t port) {
    if (const auto a = SocketAddr::from_ipv4(host.c_str(), port)) return *a;
    if (const auto a = SocketAddr::from_ipv6(host.c_str(), port)) return *a;
    return std::nullopt;
  }
  static Task<Result<std::vector<SocketAddr>>> ask(std::string host, uint16_t port) {
    co_return co_await threads().run([host = std::move(host), port] { return lookup(host, port); });
  }

  static OffloadPool &threads() {
    // Never destroyed: the end of the program must not wait for a name server.
    static OffloadPool &pool = *new OffloadPool(kMaxThreads); // NOLINT(cppcoreguidelines-owning-memory)
    return pool;
  }

  static Result<std::vector<SocketAddr>> lookup(const std::string &host, uint16_t port) {
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo *list = nullptr;
    if (const int e = ::getaddrinfo(host.c_str(), nullptr, &hints, &list); e != 0) {
      if (e == EAI_SYSTEM) return std::unexpected(std::error_code(errno, std::system_category()));
      return std::unexpected(std::error_code(e, dns_category()));
    }
    const std::unique_ptr<addrinfo, decltype([](addrinfo *a) { ::freeaddrinfo(a); })> mine(list);
    std::vector<SocketAddr> all;
    for (const addrinfo *i = list; i != nullptr; i = i->ai_next) {
      if (i->ai_family == AF_INET)
        all.push_back(SocketAddr::from_sockaddr_in(*reinterpret_cast<const sockaddr_in *>(i->ai_addr), port));
      else if (i->ai_family == AF_INET6)
        all.push_back(SocketAddr::from_sockaddr_in6(*reinterpret_cast<const sockaddr_in6 *>(i->ai_addr), port));
    }
    if (all.empty()) return std::unexpected(std::error_code(EAI_NONAME, dns_category()));
    if (cache().is_on.load(std::memory_order_relaxed)) {
      try {
        cache().put(host, all);
      } catch (const std::bad_alloc &) {} // NOLINT(bugprone-empty-catch): then the next one asks again
    }
    return all;
  }
};

namespace detail {

/// One coroutine that waits for the first of several others to say something, or for a time.
class Bell : private Reactor::Soon {
public:
  Bell() {
    this->run_ = [](Reactor::Soon *s) {
      auto *const me = static_cast<Bell *>(s);
      me->is_queued_ = false;
      me->resume();
    };
  }
  Bell(const Bell &) = delete;
  Bell &operator=(const Bell &) = delete;
  ~Bell() {
    disarm();
    if (is_queued_) reactor_->cancel_soon(this);
  }
  /// Needs no memory. The one that waits goes on later, so it may destroy whoever has called this.
  void ring() noexcept {
    has_rung_ = true;
    if (!waiter_ || is_queued_) return;
    is_queued_ = true;
    reactor_->run_soon(this);
  }
  auto wait(std::chrono::nanoseconds limit) noexcept {
    struct Waiting {
      Bell &bell;
      std::chrono::nanoseconds limit;
      [[nodiscard]] bool await_ready() const noexcept { return bell.has_rung_ || bell.reactor_ == nullptr; }
      void await_suspend(std::coroutine_handle<> h) {
        bell.waiter_ = h;
        if (limit == std::chrono::nanoseconds::max()) return;
        if (auto t = bell.reactor_->register_timer(limit, [b = &bell](int) {
              b->timer_ = -1;
              b->resume();
            }))
          bell.timer_ = *t;
        else bell.ring(); // no memory for it: then it does not wait
      }
      void await_resume() const noexcept {
        bell.disarm();
        bell.has_rung_ = false;
      }
    };
    return Waiting{*this, limit};
  }

private:
  void resume() {
    if (const auto h = std::exchange(waiter_, {})) h.resume(); // last
  }
  void disarm() noexcept {
    if (timer_ >= 0) (void)reactor_->unregister_timer(std::exchange(timer_, -1));
  }
  Reactor *reactor_ = Reactor::current();
  std::coroutine_handle<> waiter_;
  int timer_ = -1;
  bool has_rung_ = false;
  bool is_queued_ = false;
};

/// IPv6 and IPv4 in turn, beginning with the kind of the first one: if one of them leads nowhere, that is soon over.
inline void take_turns(std::vector<SocketAddr> &all) {
  for (size_t i = 1; i < all.size(); ++i) {
    const auto other = std::find_if(all.begin() + static_cast<std::ptrdiff_t>(i), all.end(), [&](const SocketAddr &a) { return a.family() != all[i - 1].family(); });
    if (other == all.end()) return;
    std::rotate(all.begin() + static_cast<std::ptrdiff_t>(i), other, other + 1);
  }
}

/// `co_await` tells whether a step has ended in time. If not it goes on, and has to be awaited again or destroyed.
class ForAWhile {
public:
  ForAWhile(Step<Result<TcpStream>> &step, std::chrono::nanoseconds limit) noexcept : step_(step), limit_(limit) {}
  ForAWhile(const ForAWhile &) = delete;
  ForAWhile &operator=(const ForAWhile &) = delete;
  ~ForAWhile() { disarm(); }
  bool await_ready() { return step_.await_ready() || step_.start(); }
  auto await_suspend(std::coroutine_handle<> h) {
    if (reactor_ != nullptr) {
      auto t = reactor_->register_timer(limit_, [this, h](int) {
        timer_ = -1;
        is_late_ = true;
        h.resume(); // last
      });
      if (!t) throw std::bad_alloc(); // it might wait for ever
      timer_ = *t;
    }
    return step_.await_suspend(h);
  }
  bool await_resume() noexcept {
    disarm();
    return !is_late_;
  }

private:
  void disarm() noexcept {
    if (timer_ >= 0) (void)reactor_->unregister_timer(std::exchange(timer_, -1));
  }
  Step<Result<TcpStream>> &step_;
  std::chrono::nanoseconds limit_;
  Reactor *reactor_ = Reactor::current();
  int timer_ = -1;
  bool is_late_ = false;
};

/// Connects to the first of these addresses that answers (RFC 8305). `now` is the attempt at `all[0]`.
class ConnectRace {
public:
  static constexpr std::chrono::milliseconds kNext{250}; ///< Without an answer for so long, the next one is tried as well.

  static Task<Result<TcpStream>> run(std::vector<SocketAddr> all, Step<Result<TcpStream>> now, std::chrono::milliseconds patience) {
    const auto next = std::min(kNext, patience);
    std::error_code first;
    for (size_t i = 0;; now = TcpStream::connect(all[++i])) { // as long as each says yes or no
      const bool is_last = i + 1 == all.size();
      if (!is_last && !co_await ForAWhile(now, next)) co_return co_await rest(std::move(all), i, std::move(now), first, patience);
      Result<TcpStream> s = co_await now;
      if (s) co_return s;
      if (!first) first = s.error();
      if (is_last) co_return std::unexpected(first);
    }
  }

private:
  /// From the first one on that is silent. It goes on beside the others.
  static Task<Result<TcpStream>> rest(std::vector<SocketAddr> all, size_t begun, Step<Result<TcpStream>> silent, std::error_code first, std::chrono::milliseconds patience) {
    struct Entry {
      std::optional<Result<TcpStream>> result = std::nullopt;
      std::optional<Task<void>> task = std::nullopt;
    };
    Bell bell; // is destroyed after those that ring it
    std::vector<Entry> tries(all.size() - begun);
    const auto next = std::min(kNext, patience);
    all.erase(all.begin(), all.begin() + static_cast<std::ptrdiff_t>(begun));
    tries[0].task.emplace(attempt(std::move(silent), patience - next, tries[0].result, bell));
    tries[0].task->resume();
    for (begun = 1;;) {
      if (begun < all.size()) {
        Entry &e = tries[begun];
        const auto limit = begun + 1 < all.size() ? patience : std::chrono::milliseconds::max();
        e.task.emplace(attempt(TcpStream::connect(all[begun]), limit, e.result, bell));
        ++begun;
        e.task->resume();
      }
      size_t failed = 0;
      for (size_t i = 0; i < begun; ++i) {
        if (!tries[i].result) continue;
        if (*tries[i].result) co_return std::move(*tries[i].result);
        if (tries[i].result->error() == std::errc::not_enough_memory) throw std::bad_alloc();
        ++failed;
      }
      if (failed == all.size()) co_return std::unexpected(first ? first : tries[0].result->error());
      if (failed == begun) continue; // nobody is left to wait for
      co_await bell.wait(begun < all.size() ? std::chrono::nanoseconds(next) : std::chrono::nanoseconds::max());
    }
  }
  static Task<void> attempt(Step<Result<TcpStream>> connect, std::chrono::milliseconds limit, std::optional<Result<TcpStream>> &result, Bell &bell) {
    try {
      if (limit == std::chrono::milliseconds::max()) result.emplace(co_await connect);
      else result.emplace(co_await with_timeout(std::move(connect), limit));
    } catch (const std::bad_alloc &) {
      result.emplace(std::unexpected(std::make_error_code(std::errc::not_enough_memory)));
    }
    bell.ring();
  }
};

} // namespace detail

/**
 * @brief Connect to a host by its name.
 *
 * Tries its addresses, IPv6 and IPv4 in turn, beginning with the one the system thinks best of. If one fails the next
 * is tried at once; if one does not answer for 250 ms, the next one is tried as well, and the first connection counts
 * (RFC 8305). So a network that says it has IPv6, but does not get anywhere with it, costs 250 ms and not seconds.
 *
 * @param patience One that does not answer is given up after so long; only the last has as long as the system waits. Put
 *                 `with_timeout()` around it to limit the whole.
 * @returns The connection, or the error of the first address.
 */
[[nodiscard]] inline Step<Result<TcpStream>> connect_tcp(std::string host, uint16_t port,
                                                         std::chrono::milliseconds patience = std::chrono::seconds(2)) {
  struct Rest {
    static Task<Result<TcpStream>> after(Step<Result<std::vector<SocketAddr>>> lookup, std::chrono::milliseconds patience) {
      auto all = co_await lookup;
      if (!all) co_return std::unexpected(all.error());
      detail::take_turns(*all);
      auto attempt = TcpStream::connect(all->front());
      if (all->size() == 1) co_return co_await attempt;
      co_return co_await detail::ConnectRace::run(std::move(*all), std::move(attempt), patience);
    }
  };
  auto lookup = DnsResolver::resolve_all(std::move(host), port);
  if (!lookup.await_ready()) return Rest::after(std::move(lookup), patience);
  auto all = lookup.await_resume();
  if (!all) return std::unexpected(all.error());
  detail::take_turns(*all);
  auto attempt = TcpStream::connect(all->front());
  if (all->size() == 1) return attempt;
  if (attempt.await_ready()) {
    auto s = attempt.await_resume();
    if (s) return Result<TcpStream>(std::move(*s));
    attempt = Result<TcpStream>(std::unexpected(s.error()));
  }
  return detail::ConnectRace::run(std::move(*all), std::move(attempt), patience);
}

} // namespace qbuem

/** @} */
