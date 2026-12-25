#pragma once

/**
 * @file qbuem/middleware/security.hpp
 * @brief Response headers that make browsers more careful.
 * @ingroup qbuem_middleware
 *
 * @code
 * app.use(secure_headers());                                // the usual ones together
 * app.use(csp("default-src 'self'; img-src *"));            // or one by one
 * @endcode
 */

#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <qbuem/http/request.hpp>
#include <qbuem/http/response.hpp>
#include <qbuem/http/router.hpp>

namespace qbuem::middleware {

namespace detail {

[[nodiscard]] inline Middleware always_header(std::string_view name, std::string_view value) {
  return [name = std::string(name), value = std::string(value)](const Request &,
                                                                Response &res) -> bool {
    res.header(name, value);
    return true;
  };
}

[[nodiscard]] inline std::string hsts_value(int max_age, bool include_subdomains, bool preload) {
  std::string v = "max-age=" + std::to_string(max_age);
  if (include_subdomains)
    v += "; includeSubDomains";
  if (preload)
    v += "; preload";
  return v;
}

} // namespace detail

/**
 * @brief `Strict-Transport-Security`: browsers use HTTPS for this host from now on.
 *
 * Browsers only believe it over HTTPS, so there has to be a proxy that does TLS. They remember it
 * for @p max_age seconds and cannot be told otherwise over HTTP: try a short time first.
 *
 * @param include_subdomains For all subdomains too.
 * @param preload            Consent to the list that comes with browsers (hstspreload.org).
 */
[[nodiscard]] inline Middleware hsts(int max_age = 31'536'000, bool include_subdomains = true,
                                     bool preload = false) {
  return detail::always_header("Strict-Transport-Security",
                               detail::hsts_value(max_age, include_subdomains, preload));
}

/** @brief `Content-Security-Policy`: from where a page may load what. */
[[nodiscard]] inline Middleware csp(std::string_view policy) {
  return detail::always_header("Content-Security-Policy", policy);
}

/** @brief `X-Frame-Options`: who may show the page in a frame, "DENY" or "SAMEORIGIN". */
[[nodiscard]] inline Middleware x_frame_options(std::string_view option = "SAMEORIGIN") {
  return detail::always_header("X-Frame-Options", option);
}

/** @brief `X-Content-Type-Options: nosniff`: browsers believe the `Content-Type`. */
[[nodiscard]] inline Middleware x_content_type_options() {
  return detail::always_header("X-Content-Type-Options", "nosniff");
}

/** @brief `Referrer-Policy`: how much other sites learn about where a visitor comes from. */
[[nodiscard]] inline Middleware
referrer_policy(std::string_view policy = "strict-origin-when-cross-origin") {
  return detail::always_header("Referrer-Policy", policy);
}

/** @brief `Permissions-Policy`: what a page may use, for example "camera=(), microphone=()". */
[[nodiscard]] inline Middleware permissions_policy(std::string_view policy) {
  return detail::always_header("Permissions-Policy", policy);
}

/** @brief Settings of `secure_headers()`. A header whose text is empty is left out. */
struct SecureHeadersConfig {
  /// Send `Strict-Transport-Security`: browsers use only HTTPS from then on.
  bool hsts_enabled = true;
  /// For how many seconds they do.
  int hsts_max_age = 31'536'000;
  /// For subdomains, too.
  bool hsts_subdomains = true;
  /// Agree to be in the lists that browsers are shipped with. Hard to undo.
  bool hsts_preload = false;
  /// `Content-Security-Policy`: where a page may load things from.
  std::string csp_policy = "default-src 'self'";
  /// `X-Frame-Options`: who may show the page in a frame.
  std::string frame_options = "SAMEORIGIN";
  /// `Referrer-Policy`: what other sites are told about where somebody comes from.
  std::string referrer = "strict-origin-when-cross-origin";
  /// `Permissions-Policy`: what a page may use.
  std::string perms_policy;
};

/** @brief Middleware that sets all of the headers above. */
[[nodiscard]] inline Middleware secure_headers(const SecureHeadersConfig &cfg = {}) {
  std::vector<std::pair<std::string, std::string>> fields;
  const auto add = [&fields](std::string_view name, std::string_view value) {
    if (!value.empty())
      fields.emplace_back(name, value);
  };
  if (cfg.hsts_enabled)
    add("Strict-Transport-Security",
        detail::hsts_value(cfg.hsts_max_age, cfg.hsts_subdomains, cfg.hsts_preload));
  add("Content-Security-Policy", cfg.csp_policy);
  add("X-Frame-Options", cfg.frame_options);
  add("X-Content-Type-Options", "nosniff");
  add("Referrer-Policy", cfg.referrer);
  add("Permissions-Policy", cfg.perms_policy);
  return [fields = std::move(fields)](const Request &, Response &res) -> bool {
    for (const auto &[name, value] : fields)
      res.header(name, value);
    return true;
  };
}

} // namespace qbuem::middleware
