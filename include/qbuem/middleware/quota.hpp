#pragma once

/**
 * @file qbuem/middleware/quota.hpp
 * @brief Limits how many requests a customer may send per hour, day or month.
 * @ingroup qbuem_middleware
 *
 * @code
 * app.use(bearer_auth(verifier));                                       // says who it is
 * app.use(quota({.limit = 10'000, .window = std::chrono::hours{24}}));  // counts for them
 * @endcode
 *
 * The window of a customer starts with the first request and is over after `window`; then
 * counting starts again. Against too many requests at a time there is `rate_limit()`.
 *
 * The limit holds for the whole process, however many threads it has. The counters are in
 * memory: they are not shared between servers, and start from 0 when the server does. If that
 * matters, count in a database.
 *
 * Every request gets `X-Quota-Limit` and `X-Quota-Remaining`; one too many is answered with 429
 * and `Retry-After`.
 */

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <utility>

#include <qbuem/http/router.hpp>
#include <qbuem/middleware/client_key.hpp>

namespace qbuem::middleware {

/** @brief Settings of `quota()`. */
struct QuotaConfig {
  /// Requests per window; at most 2^32 - 1.
  int64_t limit = 1000;

  /// How long a window is, at most 68 years.
  std::chrono::seconds window = std::chrono::seconds{3600};

  /// How many keys to remember, at least. If there are more, those who used least are forgotten
  /// first, and start again. Make it larger than the number of your customers.
  size_t max_keys = 10'000;

  /// Who a request counts for. By default the attribute `X-Auth-Sub`, which `bearer_auth()` has
  /// set, or without one the address of the client, see `client_address()`. A header such as
  /// `X-Tenant-Id` is only good for this if a proxy of your own sets it.
  std::function<std::string(const Request &)> key_fn{};

  /// Another limit for some keys, such as those who pay more; nothing for the usual ones.
  std::function<std::optional<int64_t>(const std::string &key)> per_key_override{};

  /// How many proxies of your own are in front of the server, see `client_address()`.
  unsigned trusted_proxies = 0;
};

/** @brief Middleware that stops requests above the quota. Each one counts for itself. */
[[nodiscard]] inline Middleware quota(QuotaConfig cfg = {}) {
  static constexpr int64_t kMax = std::numeric_limits<uint32_t>::max();
  return [table = std::make_shared<detail::CounterTable>(cfg.max_keys), usual = cfg.limit,
          window = static_cast<int32_t>(std::clamp<int64_t>(cfg.window.count(), 1, INT32_MAX)),
          key_fn = std::move(cfg.key_fn), override_fn = std::move(cfg.per_key_override),
          proxies = cfg.trusted_proxies](const Request &req, Response &res) -> bool {
    std::string own;
    std::string_view key;
    std::string_view address;
    std::array<char, 16> network; // NOLINT(cppcoreguidelines-pro-type-member-init)
    if (key_fn) {
      key = own = key_fn(req);
    } else {
      key = req.attribute("X-Auth-Sub");
      if (key.empty())
        address = key = client_address(req, proxies);
    }
    int64_t limit = usual;
    if (override_fn) {
      if (!key_fn)
        own = key;
      limit = override_fn(own).value_or(usual);
    }
    limit = std::clamp<int64_t>(limit, 0, kMax);
    if (!address.empty())
      key = detail::limited_as(address, network);

    // The number of a key: the second in which its window started, and how many came since.
    const auto now = static_cast<uint32_t>(detail::ticks() / 1'000'000'000 + 1);
    const auto over = [now, window](uint64_t n) {
      // Signed: another thread may have started the window in a second that is still to come here.
      return n == 0 || static_cast<int32_t>(now - static_cast<uint32_t>(n >> 32)) >= window;
    };
    bool allowed = false;
    uint32_t start = now;
    int64_t used = 0;
    table->update(
        key,
        [&](uint64_t n) {
          const bool fresh = over(n);
          start = fresh ? now : static_cast<uint32_t>(n >> 32);
          used = fresh ? 0 : static_cast<uint32_t>(n);
          allowed = used < limit;
          if (!allowed)
            return n;
          ++used;
          return static_cast<uint64_t>(start) << 32 | static_cast<uint64_t>(used);
        },
        [&over](uint64_t n) { return over(n) ? 0 : static_cast<uint64_t>(static_cast<uint32_t>(n)); });

    detail::number_header(res, "X-Quota-Limit", limit);
    detail::number_header(res, "X-Quota-Remaining", std::max<int64_t>(0, limit - used));
    if (allowed)
      return true;
    detail::number_header(res, "Retry-After",
                          std::max<int64_t>(1, int64_t{start} + window - now));
    res.status(429).body("Quota Exceeded");
    return false;
  };
}

} // namespace qbuem::middleware
