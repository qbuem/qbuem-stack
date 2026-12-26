#pragma once

/**
 * @file qbuem/msg/expose.hpp
 * @brief A message of a module as a route of the web server: `expose()`.
 * @ingroup qbuem_msg
 *
 * JSON is only for those outside. This library has none, so bring one: a type with these two functions.
 *
 * @code
 * struct Json { // with whatever library you like
 *   template <typename T> static Result<T> read(std::string_view text);
 *   template <typename T> static std::string write(const T &value);
 * };
 *
 * expose<stock::Reserve, Json>(app, "/reserve", stock, 300ms);
 * @endcode
 * @{
 */

#include <qbuem/common.hpp>
#include <qbuem/core/task.hpp>
#include <qbuem/http/request.hpp>
#include <qbuem/http/response.hpp>
#include <qbuem/msg/inbox.hpp>
#include <qbuem/qbuem_stack.hpp>

#include <algorithm>
#include <chrono>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

namespace qbuem {

/**
 * @brief The answer for a client whose question to a module had no good end.
 *
 * | Error | Status | |
 * | :-- | --: | :-- |
 * | surely not done, see `surely_not_done()` | 503 | with `Retry-After` |
 * | `timed_out`, `connection_reset` | 504 | nobody knows whether it was done |
 * | `invalid_argument`, `argument_out_of_domain`, `result_out_of_range` | 422 | |
 * | `permission_denied`, `operation_not_permitted` | 403 | |
 * | `no_such_file_or_directory` | 404 | |
 * | `file_exists`, `device_or_resource_busy` | 409 | |
 * | others | 500 | |
 */
inline void answer_with_error(Response &res, std::error_code e) {
  const auto is = [e](auto... those) { return ((e == those) || ...); };
  if (surely_not_done(e)) res.status(503).header("Retry-After", "1").body("not now, try again");
  else if (is(std::errc::timed_out, std::errc::connection_reset)) res.status(504).body("no answer in time");
  else if (is(std::errc::invalid_argument, std::errc::argument_out_of_domain, std::errc::result_out_of_range)) res.status(422).body("this cannot be done");
  else if (is(std::errc::permission_denied, std::errc::operation_not_permitted)) res.status(403).body("not allowed");
  else if (is(std::errc::no_such_file_or_directory)) res.status(404).body("not found");
  else if (is(std::errc::file_exists, std::errc::device_or_resource_busy)) res.status(409).body("in use");
  else res.status(500).body("failed"); // what it was is nobody's business outside
}

/**
 * @brief `POST path` with an `M` as JSON goes to `to`.
 *
 * A question is answered with 200 and its answer as JSON, or see `answer_with_error()`. An event with 202 when it is in
 * the queue. 400 if the text is no `M`, and 415 if it does not say that it is `application/json`: a form on another
 * website can send all else in the name of a visitor.
 *
 * Whoever may call it is for middleware to decide, as with every route.
 *
 * @param limit For the answer. An event does not wait.
 */
template <typename M, typename Json, typename P>
  requires(P::template knows<M>)
void expose(App &app, std::string_view path, Address<P> to, std::chrono::nanoseconds limit = std::chrono::seconds(1)) {
  app.post(path, [to = std::move(to), limit](const Request &req, Response &res) -> Task<void> {
    std::string_view type = req.header("Content-Type");
    type = type.substr(0, type.find(';'));
    while (type.ends_with(' ')) type.remove_suffix(1);
    constexpr std::string_view kJson = "application/json";
    if (type.size() != kJson.size() || !std::ranges::equal(type, kJson, {}, [](char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c + 32) : c; })) {
      res.status(415).body("application/json, please");
      co_return;
    }
    Result<M> m = std::unexpected(std::make_error_code(std::errc::bad_message));
    try {
      m = Json::template read<M>(req.body());
    } catch (...) { // NOLINT(bugprone-empty-catch): some libraries say it that way
    }
    if (!m) {
      res.status(400).body("not understood");
      co_return;
    }
    if constexpr (Question<M>) {
      const auto a = co_await to.ask(std::move(*m), limit);
      if (!a) co_return answer_with_error(res, a.error());
      if constexpr (std::is_void_v<typename M::Answer>) res.status(204);
      else res.status(200).header("Content-Type", kJson).body(Json::write(*a));
    } else {
      (void)limit;
      const auto r = to.tell(std::move(*m));
      if (!r) co_return answer_with_error(res, r.error());
      res.status(202);
    }
  });
}

/** @} */

} // namespace qbuem
