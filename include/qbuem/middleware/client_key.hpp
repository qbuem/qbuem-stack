#pragma once

/**
 * @file qbuem/middleware/client_key.hpp
 * @brief Who a request counts for, and a table of counters by that; for `rate_limit()` and
 *        `quota()`.
 * @ingroup qbuem_middleware
 */

#include <algorithm>
#include <arpa/inet.h>
#include <array>
#include <atomic>
#include <bit>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <netinet/in.h>
#include <string_view>

#include <qbuem/crypto/random.hpp>
#include <qbuem/crypto/siphash.hpp>
#include <qbuem/http/request.hpp>
#include <qbuem/http/response.hpp>

namespace qbuem::middleware {

namespace detail {
/// Some proxies write the port behind an address: `1.2.3.4:5`, `[2001:db8::1]:5`. With it each connection would be another client.
[[nodiscard]] inline std::string_view without_port(std::string_view address) noexcept {
  if (address.starts_with('[')) {
    const size_t end = address.find(']');
    return end == std::string_view::npos ? address : address.substr(1, end - 1);
  }
  const size_t colon = address.find(':');
  return colon != std::string_view::npos && address.find(':', colon + 1) == std::string_view::npos ? address.substr(0, colon) : address;
}
} // namespace detail

/**
 * @brief The address of the client, without a port.
 *
 * @param trusted_proxies How many proxies of your own a request comes through. Each of them adds
 *        the address that it sees to the end of `X-Forwarded-For`, so with one proxy the last
 *        address is right, with two the last but one. What stands before that was sent by the
 *        client, who can write anything. With 0, the header is not looked at. Proxies that add a
 *        line of their own instead, as HAProxy does, are understood as well.
 */
[[nodiscard]] inline std::string_view client_address(const Request &req,
                                                     unsigned trusted_proxies = 0) noexcept {
  if (trusted_proxies != 0) {
    // All lines of that name are one list (RFC 9110 §5.3), and only its end can be believed.
    std::string_view found;
    unsigned seen = 0;
    for (size_t line = 0;; ++line) {
      std::string_view list = req.header_from_last("X-Forwarded-For", line);
      if (list.empty())
        break;
      while (true) {
        const size_t comma = list.rfind(',');
        found = trim_ows(comma == std::string_view::npos ? list : list.substr(comma + 1));
        if (++seen == trusted_proxies)
          return detail::without_port(found);
        if (comma == std::string_view::npos)
          break;
        list = list.substr(0, comma);
      }
    }
    if (!found.empty())
      return detail::without_port(found);
  }
  return req.remote_addr();
}

namespace detail {

/**
 * What limits count an address as. With IPv6 a customer has at least a network of 64 bits, so whoever
 * takes another address of it for each request is still the same one. An IPv4 address counts the same however
 * it is written: `::ffff:1.2.3.4` is 1.2.3.4. @p to keeps the result.
 */
[[nodiscard]] inline std::string_view limited_as(std::string_view address, std::array<char, 16> &to) noexcept {
  std::array<char, INET6_ADDRSTRLEN> text{};
  address = address.substr(0, address.find('%'));
  if (address.find(':') == std::string_view::npos || address.size() >= text.size())
    return address;
  std::memcpy(text.data(), address.data(), address.size());
  in6_addr a{};
  if (::inet_pton(AF_INET6, text.data(), &a) != 1)
    return address;
  if (IN6_IS_ADDR_V4MAPPED(&a)) {
    const char *s = ::inet_ntop(AF_INET, reinterpret_cast<const char *>(&a) + 12, to.data(), static_cast<socklen_t>(to.size()));
    return s != nullptr ? std::string_view(s) : address;
  }
  std::memcpy(to.data(), &a, 8);
  return {to.data(), 8};
}

/**
 * Who a request counts for, with `rate_limit()` and `quota()`: what `key_fn` says, or else the attribute @p attribute if there is one with a
 * value, or else the address of the client. Lives as long as the request is counted: `key` may point into it.
 */
struct CountedKey {
  template <typename KeyFn>
  [[gnu::always_inline]] CountedKey(const Request &req, const KeyFn &key_fn, std::string_view attribute, unsigned proxies) {
    if (key_fn) {
      given = key = own_ = key_fn(req);
      return;
    }
    if (!attribute.empty()) given = key = req.attribute(attribute);
    if (key.empty()) {
      given = client_address(req, proxies);
      key = limited_as(given, network_);
    }
  }
  CountedKey(const CountedKey &) = delete;
  CountedKey &operator=(const CountedKey &) = delete;

  std::string_view given; ///< For `per_key_override`: a whole address, and not only its network.
  std::string_view key;   ///< What is counted.

private:
  std::string own_;
  std::array<char, 16> network_; // NOLINT(cppcoreguidelines-pro-type-member-init)
};

/**
 * One 64-bit number per key, for a fixed number of keys: no allocation after the start, no lock
 * for keys that are known, and no search through the table when it is full. Keys are kept as 64-bit hashes with a random
 * key, so nobody can choose a key that falls on the one of somebody else.
 */
class CounterTable {
public:
  explicit CounterTable(size_t max_keys)
      : mask_(std::bit_ceil(std::max<size_t>(max_keys, 1) / kWays + 1) - 1),
        sets_(std::make_unique<Set[]>(mask_ + 1)) { // NOLINT(modernize-avoid-c-arrays)
    if (auto r = crypto::random_bytes<sizeof(seed_)>())
      seed_ = std::bit_cast<crypto::SipKey>(*r);
  }

  /**
   * Changes the number of @p key with `next(old)` until nobody else changes it meanwhile. New
   * keys start from 0. They take a free place, or else the one whose number has the least
   * `worth(number)`; 0 means that forgetting it changes nothing.
   */
  template <typename Next, typename Worth>
  void update(std::string_view key, Next next, Worth worth) noexcept {
    const uint64_t tag = crypto::siphash(seed_, key) | 1; // 0 is a free place
    Set &set = sets_[(tag >> 1) & mask_];
    std::atomic<uint64_t> *number = nullptr;
    for (size_t w = 0; w < kWays && number == nullptr; ++w)
      if (set.tags[w].load(std::memory_order_acquire) == tag)
        number = &set.numbers[w];
    if (number == nullptr)
      number = &claim(set, tag, worth);
    uint64_t old = number->load(std::memory_order_relaxed);
    while (!number->compare_exchange_weak(old, next(old), std::memory_order_relaxed)) {
    }
  }

private:
  static constexpr size_t kWays = 4;
  struct alignas(64) Set {
    std::array<std::atomic<uint64_t>, kWays> tags{};
    std::array<std::atomic<uint64_t>, kWays> numbers{};
  };

  /// A place for a new key. With a lock: two threads must not give one key two places, and the number has to be 0 before anybody
  /// can find it, or what others have counted meanwhile would be lost.
  template <typename Worth>
  [[nodiscard]] std::atomic<uint64_t> &claim(Set &set, uint64_t tag, Worth worth) noexcept {
    const std::lock_guard lock(locks_[static_cast<size_t>(&set - sets_.get()) % locks_.size()]);
    size_t way = 0;
    uint64_t least = UINT64_MAX;
    bool is_free = false;
    for (size_t w = 0; w < kWays; ++w) {
      const uint64_t t = set.tags[w].load(std::memory_order_relaxed);
      if (t == tag)
        return set.numbers[w]; // another thread was faster
      if (is_free)
        continue;
      // A number that is worth nothing may be of somebody who has come just now. So a free place is better than that.
      is_free = t == 0;
      const uint64_t value = is_free ? 0 : worth(set.numbers[w].load(std::memory_order_relaxed));
      if (is_free || value < least) {
        least = value;
        way = w;
      }
    }
    set.tags[way].store(0, std::memory_order_relaxed);
    set.numbers[way].store(0, std::memory_order_relaxed);
    set.tags[way].store(tag, std::memory_order_release);
    return set.numbers[way];
  }

  crypto::SipKey seed_{};
  size_t mask_;
  std::unique_ptr<Set[]> sets_; // NOLINT(modernize-avoid-c-arrays)
  std::array<std::mutex, 64> locks_; ///< Only for new keys.
};

/** Nanoseconds since the first call, from 1 on. */
[[nodiscard]] inline uint64_t ticks() noexcept {
  static const auto start = std::chrono::steady_clock::now();
  return static_cast<uint64_t>((std::chrono::steady_clock::now() - start).count()) + 1;
}

/** Writes @p v into a field without an allocation. */
inline void number_header(Response &res, std::string_view name, int64_t v) {
  std::array<char, 24> b;
  const auto r = std::to_chars(b.data(), b.data() + b.size(), v);
  res.header(name, std::string_view(b.data(), static_cast<size_t>(r.ptr - b.data())));
}

} // namespace detail
} // namespace qbuem::middleware
