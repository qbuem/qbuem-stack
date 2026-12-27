#pragma once
// The way in for customers: the only place with JSON. The same in every shape.

#include "../../json.hpp"
#include "domain.hpp"

#include <qbuem/qbuem_stack.hpp>

#include <charconv>
#include <stdexcept>
#include <string>

namespace shop {

JSON_FIELDS(Order, id, item, quantity)
JSON_FIELDS(Receipt, id, cents, left)

inline int status_of(std::error_code e) {
  if (e == std::errc::invalid_argument) return 422;
  if (e == std::errc::result_out_of_range) return 409;
  if (e == std::errc::permission_denied) return 402;
  if (e == std::errc::timed_out || e == std::errc::connection_reset) return 504; // nobody knows. The same order again does no harm
  return 503;
}

inline void routes(App &app, Address<orders::Api> orders, Address<stock::Api> stock) {
  app.post("/orders", [orders](const Request &req, Response &res) -> Task<void> {
    Order order{};
    try {
      order = from_json<Order>(req.body());
    } catch (const std::invalid_argument &) {
      res.status(400);
      co_return;
    }
    const auto receipt = co_await orders.ask(orders::Place{order}, 3s);
    if (receipt) res.status(201).header("Content-Type", "application/json").body(to_json(*receipt));
    else res.status(status_of(receipt.error())).body(receipt.error().message());
  });
  app.get("/stock/:item", [stock](const Request &req, Response &res) -> Task<void> {
    const auto text = req.param("item");
    int32_t item = 0;
    std::from_chars(text.data(), text.data() + text.size(), item);
    const auto n = co_await stock.ask(stock::Left{item}, 300ms);
    if (n) res.body(std::to_string(*n));
    else res.status(status_of(n.error())).body(n.error().message());
  });
}

} // namespace shop
