#pragma once

/**
 * @file qbuem/middleware/request_id.hpp
 * @brief Gives every request a name, to find it again in the logs of several programs.
 * @ingroup qbuem_middleware
 *
 * @code
 * app.use(request_id());
 * app.get("/", [](const Request &req, Response &res) {
 *   log(req.attribute("X-Request-ID"));
 * });
 * @endcode
 *
 * The name is a new UUID, or the one that came with the request, from a proxy or another
 * service. It goes into the response, into an attribute of the request and into the JSON log.
 */

#include <algorithm>
#include <array>
#include <cstdint>
#include <string>
#include <string_view>

#include <qbuem/crypto/random.hpp>
#include <qbuem/http/request.hpp>
#include <qbuem/http/response.hpp>
#include <qbuem/http/router.hpp>

namespace qbuem::middleware {

namespace detail {

/** A random UUID (RFC 9562, version 4). It cannot be guessed. */
[[nodiscard]] inline std::string uuid_v4() {
  // One call to the kernel is enough for many of them.
  struct Pool {
    std::array<uint8_t, 512> bytes{};
    size_t used = 512;
  };
  thread_local Pool pool;
  if (pool.used == pool.bytes.size()) {
    if (!crypto::random_fill(pool.bytes))
      return {};
    pool.used = 0;
  }
  uint8_t *b = pool.bytes.data() + pool.used;
  pool.used += 16;
  b[6] = static_cast<uint8_t>((b[6] & 0x0F) | 0x40);
  b[8] = static_cast<uint8_t>((b[8] & 0x3F) | 0x80);

  std::string out(36, '-');
  size_t at = 0;
  for (size_t i = 0; i < 16; ++i) {
    if (i == 4 || i == 6 || i == 8 || i == 10)
      ++at;
    out[at++] = "0123456789abcdef"[b[i] >> 4];
    out[at++] = "0123456789abcdef"[b[i] & 15];
  }
  return out;
}

/** Names from outside end up in logs: only short ones of harmless characters are taken over. */
[[nodiscard]] inline bool good_request_id(std::string_view id) noexcept {
  return !id.empty() && id.size() <= 128 && std::ranges::all_of(id, [](char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           std::string_view("-_.:/+=@").find(c) != std::string_view::npos;
  });
}

} // namespace detail

/** @brief Middleware that names requests. @param header_name Where to read and write the name. */
[[nodiscard]] inline Middleware request_id(std::string_view header_name = "X-Request-ID") {
  return [name = std::string(header_name)](const Request &req, Response &res) -> bool {
    std::string made;
    std::string_view id = req.header(name);
    if (!detail::good_request_id(id))
      id = made = detail::uuid_v4();
    res.header(name, id);
    req.set_attribute(name, id);
    return true;
  };
}

} // namespace qbuem::middleware
