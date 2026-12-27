#pragma once

/**
 * @file qbuem/http/fetch.hpp
 * @brief HTTP/1.1 client.
 * @defgroup qbuem_http_fetch HTTP client
 * @ingroup qbuem_http
 *
 * @code
 * FetchClient client;                                     // keeps connections; one per reactor
 * auto r = co_await client.request("http://10.0.0.7:8080/orders")
 *              .post()
 *              .header("Content-Type", "application/json")
 *              .body(std::move(json))
 *              .timeout(500ms)
 *              .send();
 * if (!r) std::println("no answer: {}", r.error().message());
 * else if (!r->ok()) std::println("status {}", r->status());
 * else use(r->body());
 *
 * auto once = co_await fetch("http://example.com/").send();   // with a connection of its own
 * @endcode
 *
 * What it does not do:
 * - **https** by itself: that is `errc::protocol_not_supported`, until `set_tls()` was called with
 *   something that makes such connections: an `ITransport` of yours with the TLS library of your choice.
 * - HTTP/2, compression, cookies, proxies.
 * - Bodies in parts: request and response are completely in memory, see `max_body()`.
 * @{
 */

#include <qbuem/common.hpp>
#include <qbuem/core/cancel.hpp>
#include <qbuem/core/task.hpp>
#include <qbuem/core/transport.hpp>
#include <qbuem/http/request.hpp>
#include <qbuem/http/response_parser.hpp>
#include <qbuem/http/url.hpp>
#include <qbuem/net/tcp_stream.hpp>

#include <array>
#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace qbuem {

/** @brief How a request is made. Set for a `FetchClient`, or for a single request. */
struct FetchOptions {
  /** @brief For everything together: name lookup, connecting, redirects, the whole response. 0: no limit. */
  std::chrono::milliseconds timeout = std::chrono::seconds(30);
  /** @brief How many redirects to follow. The next one is returned as it is, and so is one from https to http. To another
   *         host `Authorization` and `Cookie` are not sent, but other fields are: with a key in one of those, take 0. */
  int max_redirects = 5;
  /** @brief A longer response is `errc::message_size`. */
  size_t max_body = 8 * 1024 * 1024;
};

/** @brief Connects to a host with TLS. What it gives is ready to be used: the handshake is done. */
using TlsConnector = std::function<Task<Result<std::unique_ptr<ITransport>>>(std::string host, uint16_t port)>;

namespace detail {

/// With TLS or without.
struct FetchStream {
  TcpStream tcp;
  std::unique_ptr<ITransport> tls; ///< If this is set, `tcp` is not.
  std::string out;                 ///< Memory for the header of the next request.
  [[nodiscard]] bool is_quiet() const noexcept;
};

/// Connections that wait for the next request. One thread.
class FetchPool {
public:
  std::optional<FetchStream> take(const ParsedUrl &to);
  void put(const ParsedUrl &to, FetchStream s) noexcept;

  /// What a TLS record holds. Those that wait for an answer have one each.
  static constexpr size_t kRecord = size_t{16} * 1024;
  using Record = std::unique_ptr<std::array<char, kRecord>>;
  [[nodiscard]] Record record();
  void give_back(Record r) noexcept;
  void clear() noexcept { idle_.clear(); }
  [[nodiscard]] size_t size() const noexcept;

  size_t max_per_host = 8;
  std::chrono::milliseconds idle_timeout = std::chrono::seconds(30);
  TlsConnector tls;

private:
  using Clock = std::chrono::steady_clock;
  struct Idle {
    FetchStream stream;
    Clock::time_point since;
  };
  /// Where a connection leads. A URL can be looked up without making one of these.
  struct Origin {
    explicit Origin(const ParsedUrl &u) : scheme(u.scheme), host(u.host), port(u.port) {}
    std::string scheme;
    std::string host;
    uint16_t port;
  };
  struct Hash {
    using is_transparent = void;
    size_t operator()(const auto &o) const noexcept {
      return std::hash<std::string_view>{}(o.host) ^ (size_t{o.port} << 1U) ^ o.scheme.size();
    }
  };
  struct Equal {
    using is_transparent = void;
    bool operator()(const auto &a, const auto &b) const noexcept {
      return a.port == b.port && a.host == b.host && a.scheme == b.scheme;
    }
  };
  void keep(const ParsedUrl &to, FetchStream s);
  void drop_old(Clock::time_point now);

  std::unordered_map<Origin, std::vector<Idle>, Hash, Equal> idle_;
  std::vector<Record> records_; // a few that are not in use
  Clock::time_point next_cleaning_{};
};

struct FetchData {
  Result<ParsedUrl> url;
  Method method = Method::Get;
  std::vector<std::pair<std::string, std::string>> headers;
  std::string body;
  FetchOptions options;
  std::error_code error; // in what was set
};

} // namespace detail

/** @brief What `send()` gives: to be awaited once. Becomes a `Task<Result<FetchResponse>>` where one is needed. */
using FetchCall = detail::GivingUp<Result<FetchResponse>>;

/**
 * @brief A request to be sent. Comes from `fetch()` or `FetchClient::request()`.
 *
 * Can be sent several times, also at the same time. Do not change it meanwhile.
 */
class FetchRequest {
public:
  /// For FetchClient and fetch(). A wrong URL is reported by send().
  FetchRequest(std::string_view url, FetchOptions options, std::shared_ptr<detail::FetchPool> pool)
      : data_(std::make_shared<detail::FetchData>(ParsedUrl::parse(url))), pool_(std::move(pool)) {
    data_->options = options;
  }
  FetchRequest(FetchRequest &&) noexcept = default;
  FetchRequest &operator=(FetchRequest &&) noexcept = default;
  FetchRequest(const FetchRequest &) = delete;
  FetchRequest &operator=(const FetchRequest &) = delete;
  ~FetchRequest() = default;

  /** @brief GET if nothing is said. */
  FetchRequest &method(Method m) { return data_->method = m, *this; }
  /// GET.
  FetchRequest &get() { return method(Method::Get); }
  /// POST.
  FetchRequest &post() { return method(Method::Post); }
  /// PUT.
  FetchRequest &put() { return method(Method::Put); }
  /// DELETE.
  FetchRequest &del() { return method(Method::Delete); }
  /// PATCH.
  FetchRequest &patch() { return method(Method::Patch); }
  /// HEAD: the response has no body.
  FetchRequest &head() { return method(Method::Head); }

  /**
   * @brief Set a field, in place of one with the same name.
   *
   * `send()` gives `errc::invalid_argument` if the value contains a line break or the like, or for
   * the fields that the client sets itself: Content-Length, Transfer-Encoding and Connection.
   */
  FetchRequest &header(std::string_view name, std::string_view value);
  /// Set the body.
  FetchRequest &body(std::string bytes) { return data_->body = std::move(bytes), *this; }

  /** @brief See `FetchOptions`. */
  FetchRequest &timeout(std::chrono::milliseconds limit) { return data_->options.timeout = limit, *this; }
  /// See `FetchOptions`.
  FetchRequest &max_redirects(int n) { return data_->options.max_redirects = n, *this; }
  /// See `FetchOptions`.
  FetchRequest &max_body(size_t bytes) { return data_->options.max_body = bytes, *this; }

  /**
   * @brief Send it and wait for the response.
   *
   * After a redirect with 303, or with 301 or 302 to a POST, it goes on with GET and without the
   * body. `Authorization`, `Cookie` and `Host` are not sent to another host than the first.
   *
   * If a kept connection turns out to be closed, a request that may be repeated (not POST or
   * PATCH) is sent again with a new one.
   *
   * @param stop Give up when it is requested, with `errc::operation_canceled`. From any thread.
   * @returns The response, whatever its status. An error only if there was none: `errc::timed_out`,
   *          `connection_refused`, `connection_reset`, `protocol_error`, `message_size`, an error
   *          of `dns_category()`, ...
   */
  [[nodiscard]] FetchCall send(std::stop_token stop = {}) const;

private:
  std::shared_ptr<detail::FetchData> data_;
  std::shared_ptr<detail::FetchPool> pool_;
};

/** @brief A request with a connection of its own. For more than one to the same host see `FetchClient`. */
[[nodiscard]] inline FetchRequest fetch(std::string_view url) { return {url, {}, nullptr}; }

/**
 * @brief Keeps connections open for the next requests to the same host.
 *
 * Belongs to one reactor's thread. It may be destroyed while requests are under way.
 */
class FetchClient {
public:
  /// @param options For all requests that do not say otherwise.
  explicit FetchClient(FetchOptions options = {}) : options_(options) {}

  /// A request to be sent through the connections of this client.
  [[nodiscard]] FetchRequest request(std::string_view url) const { return {url, options_, pool_}; }

  /** @brief For the requests made from now on. */
  void set_timeout(std::chrono::milliseconds limit) noexcept { options_.timeout = limit; }
  /// For requests made from now on. See `FetchOptions`.
  void set_max_redirects(int n) noexcept { options_.max_redirects = n; }

  /** @brief How to connect for https. Check the certificate and the name of the server in it. */
  void set_tls(TlsConnector connect) { pool_->tls = std::move(connect); }

  /** @brief Connections to keep for a host and port. There can be more in use at the same time. */
  void set_max_idle_per_host(size_t n) noexcept { pool_->max_per_host = n; }
  /** @brief How long to keep them. Best a little less than the servers do. */
  void set_idle_timeout(std::chrono::milliseconds t) noexcept { pool_->idle_timeout = t; }
  /** @brief Close those that are not in use. */
  void clear_pool() noexcept { pool_->clear(); }
  /// Connections that are open and wait for a request.
  [[nodiscard]] size_t idle_count() const noexcept { return pool_->size(); }

private:
  FetchOptions options_;
  std::shared_ptr<detail::FetchPool> pool_ = std::make_shared<detail::FetchPool>();
};

} // namespace qbuem

/** @} */
