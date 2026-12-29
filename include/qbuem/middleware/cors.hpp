#pragma once

/**
 * @file qbuem/middleware/cors.hpp
 * @brief Lets pages of other origins use the server (Cross-Origin Resource Sharing).
 * @ingroup qbuem_middleware
 *
 * @code
 * app.use(cors());                                        // everybody, without cookies
 * app.use(cors({.allow_origins = {"https://app.example.com"},
 *               .allow_credentials = true}));             // one origin, with cookies
 * @endcode
 *
 * CORS tells browsers what a page may read. It keeps nobody else away: requests still
 * arrive and run, so it does not replace authentication.
 *
 * Preflight requests, the questions that a browser asks first, are answered here with 204. Other
 * OPTIONS requests go on to the routes. Register it before `bearer_auth()`: a preflight has no
 * token.
 */

#include <algorithm>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <qbuem/http/request.hpp>
#include <qbuem/http/response.hpp>
#include <qbuem/http/router.hpp>
#include <qbuem/middleware/header_list.hpp>

namespace qbuem::middleware {

/** @brief Settings of `cors()`. */
struct CorsConfig {
  /// The origin that may use the server, or "*" for all. Not used if there are `allow_origins`.
  std::string allow_origin = "*";

  /// Several origins, each exactly as browsers send it: `https://app.example.com`.
  std::vector<std::string> allow_origins{};

  /// What a preflight allows.
  std::string allow_methods = "GET, POST, PUT, DELETE, PATCH, OPTIONS, HEAD";
  /// Request headers that a preflight allows.
  std::string allow_headers = "Content-Type, Authorization";

  /// Response headers that pages may read besides the common ones, for example "ETag, X-Request-ID".
  std::string expose_headers{};

  /// Let pages send cookies. Needs origins by name, not "*".
  bool allow_credentials = false;

  /// For how many seconds a browser may remember the answer to a preflight.
  int max_age = 86400;
};

/**
 * @brief Middleware for CORS.
 * @throws std::invalid_argument for "*" together with credentials, which browsers refuse.
 */
[[nodiscard]] inline Middleware cors(CorsConfig cfg = {}) {
  if (cfg.allow_origins.empty())
    cfg.allow_origins.push_back(cfg.allow_origin);
  else
    cfg.allow_origin.clear();
  const bool all = cfg.allow_origin == "*";
  if (cfg.allow_credentials && std::ranges::find(cfg.allow_origins, "*") != cfg.allow_origins.end())
    throw std::invalid_argument("cors: credentials need origins by name, not \"*\"");

  return [cfg = std::move(cfg), all](const Request &req, Response &res) -> bool {
    const std::string_view origin = req.header("Origin");
    if (all) {
      res.header("Access-Control-Allow-Origin", "*");
    } else {
      // Caches must know that the answer depends on who asks, also when the answer is no.
      add_vary(res, "Origin");
      if (origin.empty() || std::ranges::find(cfg.allow_origins, origin) == cfg.allow_origins.end())
        return true;
      res.header("Access-Control-Allow-Origin", origin);
    }
    if (cfg.allow_credentials)
      res.header("Access-Control-Allow-Credentials", "true");

    if (req.method() != Method::Options || origin.empty() ||
        req.header("Access-Control-Request-Method").empty()) {
      if (!cfg.expose_headers.empty())
        res.header("Access-Control-Expose-Headers", cfg.expose_headers);
      return true;
    }
    res.status(204)
        .header("Access-Control-Allow-Methods", cfg.allow_methods)
        .header("Access-Control-Allow-Headers", cfg.allow_headers)
        .header("Access-Control-Max-Age", std::to_string(cfg.max_age));
    return false;
  };
}

} // namespace qbuem::middleware
