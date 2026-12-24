/**
 * @file http2_server_example.cpp
 * @brief One App for HTTP/1.1 and HTTP/2: requests side by side, uploads and downloads in parts.
 *
 *   ./http2_server_example 8080
 *   curl -i --http2-prior-knowledge http://localhost:8080/
 *   curl --http2-prior-knowledge --data-binary @file http://localhost:8080/size
 *   curl --http2-prior-knowledge -N http://localhost:8080/ticks?n=5
 *
 * Browsers speak HTTP/2 only over TLS: put a proxy in front that ends it and passes HTTP/2 on.
 */

#include <qbuem/core/awaiters.hpp>
#include <qbuem/qbuem_stack.hpp>

#include <cstdlib>
#include <string>

using namespace qbuem;

namespace {

// The body is read while it arrives. A client that is faster than this has to wait.
Task<void> size(const Request &req, Response &res) {
  size_t bytes = 0;
  for (auto part = co_await req.read(); !part.empty(); part = co_await req.read()) bytes += part.size();
  if (!req.is_complete()) co_return; // the client has gone
  res.body(std::to_string(bytes) + " bytes\n");
}

// The response is sent while it is made. A handler that waits does not hold up anything else.
Task<void> ticks(const Request &req, Response &res) {
  const int n = std::atoi(std::string(req.query("n")).c_str());
  for (int i = 1; i <= n; ++i) {
    res.chunk("tick " + std::to_string(i) + "\n");
    co_await res.flush();
    if (!res.is_stream_open()) co_return; // the client has gone
    co_await sleep(500);
  }
  res.trailer("X-Ticks", std::to_string(n));
}

} // namespace

int main(int argc, char **argv) {
  App app;
  app.get("/", [](const Request &, Response &res) { res.header("Content-Type", "text/plain").body("Hello\n"); });
  app.stream(Method::Post, "/size", size);
  app.get("/ticks", AsyncHandler(ticks));
  return app.listen(argc > 1 ? std::atoi(argv[1]) : 8080) ? EXIT_SUCCESS : EXIT_FAILURE;
}
