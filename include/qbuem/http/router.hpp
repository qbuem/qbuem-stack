#ifndef QBUEM_HTTP_ROUTER_HPP
#define QBUEM_HTTP_ROUTER_HPP

#include <qbuem/core/task.hpp>
#include <qbuem/core/unique_function.hpp>
#include <qbuem/http/request.hpp>
#include <qbuem/http/response.hpp>

#include <algorithm>
#include <array>
#include <concepts>
#include <cstddef>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

namespace qbuem {

using Handler = std::function<void(const Request &, Response &)>;
using AsyncHandler = std::function<Step<void>(const Request &, Response &)>;
/** @brief A handler that starts before the body of the request is there, see `Request::read()`. */
struct StreamHandler {
  /// The handler.
  AsyncHandler run;
};
using HandlerVariant = std::variant<std::monostate, Handler, AsyncHandler, StreamHandler>;

/**
 * @brief Any function as a handler: one that returns `void`, or a coroutine that returns `Task<void>`.
 *
 * One that returns `Step<void>` can be either, call by call: only coroutines take memory.
 *
 * `std::function<void(...)>` takes both, so the choice cannot be left to the variant.
 */
template <typename Fn>
requires std::invocable<Fn &, const Request &, Response &>
[[nodiscard]] HandlerVariant make_handler(Fn &&fn) {
  using Returned = std::invoke_result_t<Fn &, const Request &, Response &>;
  static_assert(std::is_void_v<Returned> || std::is_same_v<Returned, Task<void>> || std::is_same_v<Returned, Step<void>>,
                "a handler returns void, Task<void> or Step<void>: anything else would be lost");
  if constexpr (std::is_void_v<Returned>) return Handler(std::forward<Fn>(fn));
  else return AsyncHandler(std::forward<Fn>(fn));
}

/** @brief Synchronous middleware — returning false stops the chain. */
using Middleware = std::function<bool(const Request &, Response &)>;

/**
 * @brief next()-based asynchronous middleware.
 *
 * co_await next() executes the rest of the chain (next middleware or route
 * handler).  Not calling next() stops the chain.
 *
 * Example:
 * @code
 * app.use_async([](const qbuem::Request& req, qbuem::Response& res,
 *                  qbuem::NextFn next) -> qbuem::Task<bool> {
 *   // pre-processing
 *   co_await next();
 *   // post-processing (after response has been populated)
 *   co_return true;
 * });
 * @endcode
 */
using NextFn = UniqueFunction<Step<void>(), 32>;
using AsyncMiddleware = std::function<Step<bool>(const Request &, Response &, NextFn)>;

/** @brief Variant that stores either a synchronous or asynchronous middleware. */
using AnyMiddleware = std::variant<Middleware, AsyncMiddleware>;

/**
 * @brief Error handler called when a route handler throws an exception.
 *
 * Parameters: exception_ptr, request, response.
 * If not set, the default behaviour is 500 Internal Server Error.
 *
 * Example:
 *   app.on_error([](std::exception_ptr ep, const Request& req, Response& res) {
 *     try { std::rethrow_exception(ep); }
 *     catch (const std::exception& e) {
 *       res.status(500).body(e.what());
 *     }
 *   });
 */
using ErrorHandler =
    std::function<void(std::exception_ptr, const Request &, Response &)>;

/**
 * @brief Path parameters of a match, as views into the path and into the routes.
 *
 * Valid as long as both of them are.
 */
struct RouteParams {
  /// Routes with more parameters are refused by `Router::add_route()`.
  static constexpr size_t kMax = 16;

  /// Names and values. The first `count` are valid.
  std::array<std::pair<std::string_view, std::string_view>, kMax> items;
  /// How many there are.
  size_t count = 0;

  [[nodiscard]] auto begin() const noexcept { return items.begin(); }
  [[nodiscard]] auto end() const noexcept { return items.begin() + static_cast<std::ptrdiff_t>(count); }
};

/**
 * @brief Path-compressed radix tree of routes.
 *
 * A `:name` stands for one or more characters up to the next `/`. Literal text wins over a
 * parameter at the same place. A lookup does not allocate, and visits every node at most once.
 */
class RadixTree {
public:
  /// @throws std::invalid_argument if the path has more than `RouteParams::kMax` parameters.
  void insert(std::string_view path, HandlerVariant handler);

  /// The handler of the path, or nullptr. `params` is only meaningful with a handler.
  [[nodiscard]] const HandlerVariant *find(std::string_view path, RouteParams &params) const noexcept;

private:
  struct Node {
    std::string text;                             // literal text from the parent to here
    std::string first;                            // first character of each child's text
    std::vector<std::unique_ptr<Node>> children;  // in the order of `first`
    std::unique_ptr<Node> param;                  // what follows a parameter at this place
    std::vector<std::string> names;               // of the parameters of the route ending here
    HandlerVariant handler;
  };

  static const Node *find(const Node &node, std::string_view path, size_t at, RouteParams &params) noexcept;

  Node root_;
};

/**
 * @brief Router handles HTTP route matching and middleware.
 */
class Router {
public:
  /// Add a route. `:name` in the path is a parameter.
  void add_route(Method method, std::string_view path, HandlerVariant handler);

  /**
   * @brief Find the handler of a request without copying anything.
   *
   * @param params Receives the path parameters; the rest of the path after a prefix route is "**".
   * @returns nullptr if there is none. Valid until a route is added.
   */
  [[nodiscard]] const HandlerVariant *find(Method method, std::string_view path,
                                           RouteParams &params) const noexcept;

  /** @brief Methods that have a handler for the path, as the value of `Allow`. Empty for none. */
  [[nodiscard]] std::string allowed_methods(std::string_view path) const;

  /// The same for a handler that reads the body while it arrives.
  void add_route(Method method, std::string_view path, StreamHandler handler) {
    add_route(method, path, HandlerVariant(std::move(handler)));
  }

  /** @brief The same with a function, see `make_handler()`. */
  template <typename Fn>
  requires std::invocable<Fn &, const Request &, Response &>
  void add_route(Method method, std::string_view path, Fn &&fn) {
    add_route(method, path, make_handler(std::forward<Fn>(fn)));
  }

  /** @brief Add a synchronous middleware to the chain. */
  void use(Middleware mw);

  /** @brief Add a next()-based asynchronous middleware to the chain. */
  void use_async(AsyncMiddleware mw);

  /// The same as find(), with copies of the handler and the parameters. An empty handler if there is none.
  HandlerVariant
  match(Method method, std::string_view path,
        std::unordered_map<std::string, std::string> &params) const;

  /**
   * Register a prefix route that matches all paths beginning with @p prefix.
   *
   * The matched suffix (everything after the prefix) is available via
   * req.param("**").
   *
   * Used internally by App::serve_static() to serve an entire directory tree
   * without requiring wildcard support in the RadixTree.
   */
  void add_prefix_route(Method method, std::string_view prefix,
                        HandlerVariant handler);

  /**
   * Return true if @p path is registered for ANY method.
   * Used to distinguish 404 (path unknown) from 405 (method not allowed).
   */
  [[nodiscard]] bool path_exists(std::string_view path) const;

  /// In the order in which they run.
  [[nodiscard]] const std::vector<AnyMiddleware> &middlewares() const { return middlewares_; }

  /** @brief Returns true if at least one async middleware is registered. */
  [[nodiscard]] bool has_async_middlewares() const { return has_async_mw_; }

  /** @brief Returns true if there is a handler that reads the body itself. */
  [[nodiscard]] bool has_stream_handlers() const { return has_stream_handlers_; }

private:
  struct PrefixRoute {
    Method        method;
    std::string   prefix;
    HandlerVariant handler;
  };

  // Direct-indexed array: Method enum values are 0..7 (Get..Unknown).
  static constexpr size_t kMethodCount = 8;
  std::array<RadixTree, kMethodCount> routes_;
  std::vector<AnyMiddleware>            middlewares_;
  std::vector<PrefixRoute>             prefix_routes_; // longest prefix first
  bool                                  has_async_mw_ = false;
  bool                                  has_stream_handlers_ = false;
};

} // namespace qbuem

#endif // QBUEM_HTTP_ROUTER_HPP
