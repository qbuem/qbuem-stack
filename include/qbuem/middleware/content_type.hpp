#pragma once

/**
 * @file qbuem/middleware/content_type.hpp
 * @brief Refuses requests whose body is of another type than expected.
 * @ingroup qbuem_middleware
 *
 * @code
 * app.use(require_json());
 * app.use(require_content_type("multipart/form-data", {Method::Post}));
 * @endcode
 */

#include <algorithm>
#include <initializer_list>
#include <string>
#include <string_view>
#include <vector>

#include <qbuem/http/router.hpp>
#include <qbuem/middleware/header_list.hpp>

namespace qbuem::middleware {

/**
 * @brief Middleware that answers 415 unless `Content-Type` is @p content_type.
 *
 * Case and parameters such as `charset` do not matter. A request without the header is refused.
 *
 * @param content_type A media type, such as "application/json".
 * @param methods      The methods to check; others pass.
 */
[[nodiscard]] inline Middleware require_content_type(
    std::string_view content_type,
    std::initializer_list<Method> methods = {Method::Post, Method::Put, Method::Patch}) {
  return [type = std::string(content_type), methods = std::vector<Method>(methods)](
             const Request &req, Response &res) -> bool {
    if (std::ranges::find(methods, req.method()) == methods.end() ||
        ascii_iequals(media_type(req.header("Content-Type")), type))
      return true;
    res.status(415).body("Unsupported Media Type: expected " + type);
    return false;
  };
}

/** @brief Middleware that answers 415 to POST, PUT and PATCH unless they are `application/json`. */
[[nodiscard]] inline Middleware require_json() { return require_content_type("application/json"); }

} // namespace qbuem::middleware
