/**
 * @file async_timer.cpp
 * @brief A handler that waits without keeping its thread from serving others.
 *
 *   curl http://localhost:8080/sleep & curl http://localhost:8080/hello
 */
#include <qbuem/compat/print.hpp>
#include <qbuem/core/awaiters.hpp>
#include <qbuem/qbuem_stack.hpp>

using namespace qbuem;

int main() {
  App app(1); // one thread is enough to see it

  app.get("/hello", [](const Request &, Response &res) { res.body("Hello at once\n"); });

  app.get("/sleep", [](const Request &, Response &res) -> Task<void> {
    co_await sleep(1000);
    res.body("Hello after a second\n");
  });

  if (auto result = app.listen(8080); !result) {
    std::println(stderr, "Failed to listen: {}", result.error().message());
    return 1;
  }
}
