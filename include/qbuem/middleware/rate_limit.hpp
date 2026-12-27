#pragma once

/**
 * @file qbuem/middleware/rate_limit.hpp
 * @brief Limits how many requests a client may send per second.
 * @ingroup qbuem_middleware
 *
 * @code
 * app.use(rate_limit({.rate_per_sec = 50, .burst = 100}));
 * app.use(rate_limit({.rate_per_sec = 50, .burst = 100, .trusted_proxies = 1})); // behind nginx
 * @endcode
 *
 * A token bucket: `burst` requests at once, then `rate_per_sec`. The limit holds for the whole
 * process, however many threads it has. There is one number per client in a table of a fixed
 * size, 16 bytes for each key, that is changed without a lock.
 *
 * Every request gets `X-RateLimit-Limit` and `X-RateLimit-Remaining`; one too many is answered
 * with 429 and `Retry-After`.
 */

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>

#include <qbuem/http/router.hpp>
#include <qbuem/middleware/client_key.hpp>

namespace qbuem::middleware {

/** @brief Settings of `rate_limit()`. */
struct RateLimitConfig {
  /// Requests per second in the long run. 0: no more after the burst, for ever.
  double rate_per_sec = 100.0;

  /// How many clients to remember, at least. If there are more, those who used least of their
  /// limit are forgotten first, and start again with a full bucket.
  size_t max_keys = 10'000;

  /// Requests that may come at once.
  double burst = 20.0;

  /// Who a request counts for. By default the address of the client, see `client_address()`; with
  /// IPv6 its network of 64 bits, for a client can have all addresses of that.
  std::function<std::string(const Request &)> key_fn{};

  /// Another rate and burst for some keys; nothing for the usual ones.
  std::function<std::optional<std::pair<double, double>>(const std::string &key)> per_key_override{};

  /// How many proxies of your own are in front of the server, see `client_address()`.
  unsigned trusted_proxies = 0;
};

namespace detail {

/** What a bucket allows, in nanoseconds: the time that a request costs, and how much may be owed. */
struct RateShape {
  uint64_t cost = 1;
  uint64_t debt = 0;
  int64_t burst = 0;

  RateShape(double rate, double most) noexcept {
    burst = std::max<int64_t>(0, static_cast<int64_t>(std::min(most, 1e9)));
    // Without a rate a request costs so much that it is never paid back.
    const double never = 4e18 / static_cast<double>(burst + 1);
    cost = static_cast<uint64_t>(std::clamp(rate > 0 ? 1e9 / rate : never, 1.0, never));
    debt = cost * static_cast<uint64_t>(burst);
  }
};

} // namespace detail

/** @brief Middleware that stops requests above the rate. Each one counts for itself. */
[[nodiscard]] inline Middleware rate_limit(RateLimitConfig cfg = {}) {
  return [table = std::make_shared<detail::CounterTable>(cfg.max_keys),
          usual = detail::RateShape(cfg.rate_per_sec, cfg.burst), key_fn = std::move(cfg.key_fn),
          override_fn = std::move(cfg.per_key_override),
          proxies = cfg.trusted_proxies](const Request &req, Response &res) -> bool {
    std::string own;
    std::string_view key;
    std::string_view address;
    std::array<char, 16> network; // NOLINT(cppcoreguidelines-pro-type-member-init)
    if (key_fn)
      key = own = key_fn(req);
    else
      address = key = client_address(req, proxies);
    detail::RateShape shape = usual;
    if (override_fn) {
      if (!key_fn)
        own = key;
      if (const auto o = override_fn(own))
        shape = detail::RateShape(o->first, o->second);
    }

    if (!address.empty())
      key = detail::limited_as(address, network);

    // The number of a client is the time at which all of its requests are paid for (GCRA). It is
    // a full bucket if that time has passed.
    const uint64_t now = detail::ticks();
    bool allowed = false;
    uint64_t owed = 0;
    table->update(
        key,
        [&](uint64_t paid_at) {
          owed = paid_at > now ? paid_at - now : 0;
          allowed = owed + shape.cost <= shape.debt;
          if (allowed)
            owed += shape.cost;
          return allowed ? now + owed : paid_at;
        },
        [now](uint64_t paid_at) { return paid_at > now ? paid_at - now : 0; });

    detail::number_header(res, "X-RateLimit-Limit", shape.burst);
    detail::number_header(
        res, "X-RateLimit-Remaining",
        owed >= shape.debt ? 0 : static_cast<int64_t>((shape.debt - owed) / shape.cost));
    if (allowed)
      return true;
    const uint64_t wait = owed + shape.cost - shape.debt;
    detail::number_header(res, "Retry-After",
                          static_cast<int64_t>(std::clamp<uint64_t>(
                              wait / 1'000'000'000 + (wait % 1'000'000'000 != 0 ? 1 : 0), 1, 86'400)));
    res.status(429).body("Too Many Requests");
    return false;
  };
}

} // namespace qbuem::middleware
