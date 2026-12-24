#include <qbuem/qbuem_stack.hpp>
#include <qbuem/core/awaiters.hpp>
#include <algorithm>
#include <cstdlib>
#include <string>

using namespace qbuem;

// The server that run.sh talks to: server <port> <threads> [uring]
int main(int argc, char **argv) {
  const int port = argc > 1 ? std::atoi(argv[1]) : 8080;
  App app(argc > 2 ? std::atoi(argv[2]) : 2, argc > 3 && std::string(argv[3]) == "uring" ? ReactorKind::IoUring : ReactorKind::Default);
  app.get("/", Handler([](const Request &, Response &res) { res.header("Content-Type", "text/plain").body("Hello, World!"); }));
  app.post("/", Handler([](const Request &req, Response &res) { res.body(std::to_string(req.body().size())); }));
  app.post("/echo", Handler([](const Request &req, Response &res) { res.body(req.body()); }));
  app.get("/big", Handler([](const Request &, Response &res) { res.body(std::string(3000000, 'x')); }));
  app.get("/file", Handler([file = std::string(argv[0])](const Request &, Response &res) { res.sendfile_path(file, 1); }));
  app.get("/slow", AsyncHandler([](const Request &, Response &res) -> Task<void> { co_await sleep(20); res.body("slow"); }));
  app.get("/parts", AsyncHandler([](const Request &, Response &res) -> Task<void> {
    for (int i = 0; i < 5; ++i) { res.chunk("part " + std::to_string(i) + "\n"); co_await res.flush(); co_await sleep(5); }
    res.trailer("X-End", "yes");
  }));
  app.stream(Method::Post, "/count", [](const Request &req, Response &res) -> Task<void> {
    size_t n = 0, parts = 0;
    for (auto b = co_await req.read(); !b.empty(); b = co_await req.read()) { n += b.size(); ++parts; }
    res.body(std::to_string(n) + (req.is_complete() ? " complete" : " broken"));
  });
  auto r = app.listen(port);
  return r ? 0 : 1;
}
