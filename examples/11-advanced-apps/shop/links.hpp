#pragma once
// How the modules reach each other: in the same process, through shared memory, or with HTTP. Nothing of the shop is decided here.

#include "../../json.hpp"
#include "domain.hpp"

#include <qbuem/core/cancel.hpp>
#include <qbuem/http/fetch.hpp>
#include <qbuem/qbuem_stack.hpp>
#include <qbuem/shm/shm_call.hpp>
#include <qbuem/shm/shm_channel.hpp>

#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace shop {

// ─── The same process ─────────────────────────────────────────────────────────

/// Stock needs nothing: Warehouse is one. Mail gets a queue, so that nobody waits for it.
class MailHere : public Mail {
public:
  explicit MailHere(Mailer &mailer) : mailer_(&mailer) {}
  Task<Result<void>> tell(Placed e) override {
    if (!queue_.try_send(e)) co_return unexpected(error(std::errc::no_buffer_space));
    co_return Result<void>{};
  }
  Task<void> run() {
    while (const auto e = co_await queue_.recv()) mailer_->heard(*e);
  }
  /// At the end: what nobody has taken yet.
  std::optional<Placed> take() { return queue_.try_recv(); }

private:
  Mailer *mailer_;
  AsyncChannel<Placed> queue_{256};
};

// ─── Another process of this machine ──────────────────────────────────────────

/// Of the shared memory. `shop` is what this shop is called: two on the same machine need two names. v1 is the layout of the messages.
inline std::string stock_name(std::string_view shop) { return std::string(shop) + ".stock.v1"; }
inline std::string mail_name(std::string_view shop) { return std::string(shop) + ".mail.v1"; }

struct StockCall {
  enum class Kind : int32_t { Reserve, Release, Left } kind;
  Order order;
};

class StockShm : public Stock { // one in a process, because of `client`
public:
  explicit StockShm(std::string_view shop) : name_(stock_name(shop)) {}
  Task<Result<int32_t>> reserve(Order o) override { return call({StockCall::Kind::Reserve, o}); }
  Task<Result<int32_t>> release(Order o) override { return call({StockCall::Kind::Release, o}); }
  Task<Result<int32_t>> left(int32_t item) override { return call({StockCall::Kind::Left, {.id = 0, .item = item, .quantity = 0}}); }

private:
  Task<Result<int32_t>> call(StockCall c) {
    thread_local shm::SHMClient::Ptr client; // one for each thread
    if (!client) {
      auto opened = shm::SHMClient::open(name_);
      if (!opened) co_return unexpected(opened.error()); // it has not been started yet
      client = std::move(*opened);
    }
    co_return co_await with_timeout(client->call<int32_t>(c), 300ms);
  }
  std::string name_;
};

inline Task<void> serve(shm::SHMServer &server, Stock &stock) {
  co_await server.serve<StockCall>([&stock](const StockCall &c) -> Task<Result<int32_t>> {
    switch (c.kind) {
    case StockCall::Kind::Reserve: return stock.reserve(c.order);
    case StockCall::Kind::Release: return stock.release(c.order);
    case StockCall::Kind::Left: break;
    }
    return stock.left(c.order.item);
  });
}

/// The events wait in shared memory while the mail process is away.
class MailShm : public Mail {
public:
  explicit MailShm(std::string_view shop) : name_(mail_name(shop)) {}
  Task<Result<void>> tell(Placed e) override {
    if (!channel_) {
      auto c = shm::SHMChannel<Placed>::open_or_create(name_, 256);
      if (!c) co_return unexpected(c.error());
      channel_ = std::move(*c);
    }
    if (!channel_->try_send(e)) co_return unexpected(error(std::errc::no_buffer_space));
    co_return Result<void>{};
  }

private:
  std::string name_;
  shm::SHMChannel<Placed>::Ptr channel_;
};

inline Task<void> listen(shm::SHMChannel<Placed> &channel, Mailer &mailer) {
  while (auto e = co_await channel.recv()) mailer.heard(**e);
}

// ─── Another machine ──────────────────────────────────────────────────────────

JSON_FIELDS(Order, id, item, quantity)
JSON_FIELDS(Receipt, id, cents, left)
JSON_FIELDS(Placed, id, cents)

/// The same errors on both sides of a connection.
inline int status_of(std::error_code e) {
  if (e == std::errc::invalid_argument) return 422;
  if (e == std::errc::no_buffer_space) return 409;
  if (e == std::errc::permission_denied) return 402;
  if (e == std::errc::timed_out) return 504;
  return 503;
}
inline std::error_code error_of(int status) {
  if (status == 422) return error(std::errc::invalid_argument);
  if (status == 409) return error(std::errc::no_buffer_space);
  return error(std::errc::io_error);
}

inline Task<Result<std::string>> request(std::string url, std::string body) {
  thread_local FetchClient client; // keeps connections; one for each thread
  auto r = client.request(url);
  if (!body.empty()) r.post().header("Content-Type", "application/json").body(std::move(body));
  const auto response = co_await r.timeout(300ms).send();
  if (!response) co_return unexpected(response.error());
  if (!response->ok()) co_return unexpected(error_of(response->status()));
  co_return std::string(response->body());
}

class StockHttp : public Stock {
public:
  explicit StockHttp(std::string url) : url_(std::move(url)) {}
  Task<Result<int32_t>> reserve(Order o) override { return number(url_ + "/reserve", to_json(o)); }
  Task<Result<int32_t>> release(Order o) override { return number(url_ + "/release", to_json(o)); }
  Task<Result<int32_t>> left(int32_t item) override { return number(url_ + "/left/" + std::to_string(item), {}); }

private:
  static Task<Result<int32_t>> number(std::string url, std::string body) {
    const auto text = co_await request(std::move(url), std::move(body));
    if (!text) co_return unexpected(text.error());
    int32_t n = 0;
    if (std::from_chars(text->data(), text->data() + text->size(), n).ec != std::errc{}) co_return unexpected(error(std::errc::bad_message));
    co_return n;
  }
  std::string url_;
};

class MailHttp : public Mail {
public:
  explicit MailHttp(std::string url) : url_(std::move(url)) {}
  Task<Result<void>> tell(Placed e) override {
    const auto r = co_await request(url_ + "/placed", to_json(e));
    if (!r) co_return unexpected(r.error());
    co_return Result<void>{};
  }

private:
  std::string url_;
};

/// The body as a `T`, or nothing and 400.
template <typename T>
std::optional<T> read(const Request &req, Response &res) {
  try {
    return from_json<T>(req.body());
  } catch (const std::invalid_argument &) {
    res.status(400);
    return std::nullopt;
  }
}
inline void write(Response &res, const Result<int32_t> &n) {
  if (n) res.body(std::to_string(*n));
  else res.status(status_of(n.error())).body(n.error().message());
}
inline int32_t item_of(const Request &req) {
  int32_t n = 0;
  const auto text = req.param("item");
  std::from_chars(text.data(), text.data() + text.size(), n);
  return n;
}

/// For the other services. Not for customers.
inline void routes(App &app, Stock &stock) {
  app.post("/reserve", [&stock](const Request &req, Response &res) -> Task<void> {
    if (const auto o = read<Order>(req, res)) write(res, co_await stock.reserve(*o));
  });
  app.post("/release", [&stock](const Request &req, Response &res) -> Task<void> {
    if (const auto o = read<Order>(req, res)) write(res, co_await stock.release(*o));
  });
  app.get("/left/:item", [&stock](const Request &req, Response &res) -> Task<void> { write(res, co_await stock.left(item_of(req))); });
}
inline void routes(App &app, Mailer &mailer) {
  app.post("/placed", [&mailer](const Request &req, Response &res) {
    if (const auto e = read<Placed>(req, res)) mailer.heard(*e);
  });
}

// ─── For customers: the same in every shape ───────────────────────────────────

inline void routes(App &app, Orders &orders, Stock &stock) {
  app.post("/orders", [&orders](const Request &req, Response &res) -> Task<void> {
    const auto order = read<Order>(req, res);
    if (!order) co_return;
    const auto receipt = co_await orders.place(*order);
    if (receipt) res.status(201).header("Content-Type", "application/json").body(to_json(*receipt));
    else res.status(status_of(receipt.error())).body(receipt.error().message());
  });
  app.get("/stock/:item", [&stock](const Request &req, Response &res) -> Task<void> { write(res, co_await stock.left(item_of(req))); });
}

} // namespace shop
