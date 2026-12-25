#pragma once

/**
 * @file qbuem/security/jwt_action.hpp
 * @brief Checks Bearer tokens in a pipeline. In an HTTP server use `bearer_auth()`.
 * @ingroup qbuem_middleware
 *
 * @code
 * struct Order { std::string token; int amount; };
 *
 * auto auth = require_token<Order>(verifier, &Order::token);
 * // Task<Result<Authenticated<Order>>>(Order, ActionEnv), for example for
 * // PipelineBuilder<Order>().add<Authenticated<Order>>(auth)
 * @endcode
 */

#include <concepts>
#include <functional>
#include <memory>
#include <optional>
#include <string_view>
#include <system_error>
#include <utility>

#include <qbuem/common.hpp>
#include <qbuem/core/task.hpp>
#include <qbuem/middleware/token_auth.hpp>
#include <qbuem/pipeline/concepts.hpp>

namespace qbuem::security {

/** @brief A message together with who sent it. */
template <typename Msg>
struct Authenticated {
  /// The message.
  Msg message;
  /// Who sent it, and what else the token says.
  middleware::TokenClaims claims;
};

/**
 * @brief An action that lets messages through whose token is valid.
 *
 * Others end with `errc::permission_denied`.
 *
 * @param verifier Decides about tokens; a `CachingTokenVerifier` if they come again and again.
 * @param token_of Takes a `const Msg &` and returns its token as something that converts to
 *                 `std::string_view`; a pointer to a member will do. "Bearer " may stand before it.
 */
template <typename Msg, typename TokenOf>
  requires std::invocable<const TokenOf &, const Msg &>
[[nodiscard]] auto require_token(std::shared_ptr<middleware::ITokenVerifier> verifier,
                                 TokenOf token_of) {
  return [verifier = std::move(verifier), token_of = std::move(token_of)](
             Msg msg, const ActionEnv &) -> StageStep<Authenticated<Msg>> {
    std::optional<middleware::TokenClaims> claims;
    {
      const auto &field = std::invoke(token_of, std::as_const(msg));
      const std::string_view whole(field);
      const std::string_view token = middleware::bearer_token(whole);
      claims = verifier->verify(token.empty() ? whole : token);
    }
    if (!claims)
      return std::unexpected(std::make_error_code(std::errc::permission_denied));
    return Authenticated<Msg>{std::move(msg), std::move(*claims)};
  };
}

} // namespace qbuem::security
