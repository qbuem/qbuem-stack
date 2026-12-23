/**
 * @file hello_world.cpp
 * @brief An HTTP server with two routes and a middleware.
 *
 *   curl http://localhost:8080/user/42
 */
#include <qbuem/compat/print.hpp>
#include <qbuem/qbuem_stack.hpp>

#include <string>

using namespace qbuem;

int main() {
  App app;

  app.use([](const Request &req, Response &res) {
    if (req.path().size() <= 100) return true;
    res.status(414);
    return false; // no handler runs
  });

  app.get("/", [](const Request &, Response &res) { res.body("Hello from qbuem-stack!\n"); });

  app.get("/user/:id", [](const Request &req, Response &res) {
    res.header("Content-Type", "text/plain").body("User " + std::string(req.param("id")) + "\n");
  });

  if (auto result = app.listen(8080); !result) {
    std::println(stderr, "Failed to listen: {}", result.error().message());
    return 1;
  }
}
