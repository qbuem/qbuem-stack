/**
 * @file shm_calls_example.cpp
 * @brief Ask another process and wait for its answer, over shared memory.
 *
 * The child knows the prices. The parent asks for some of them, all at the same time.
 */

#include <qbuem/core/awaiters.hpp>
#include <qbuem/core/dispatcher.hpp>
#include <qbuem/shm/shm_call.hpp>

#include <csignal>
#include <cstdio>
#include <string_view>
#include <sys/wait.h>
#include <unistd.h>

using namespace qbuem;
using namespace qbuem::shm;

struct Price {
  double bid;
  double ask;
};

static Result<Price> look_up(std::string_view symbol) {
  if (symbol == "QBM") return Price{.bid = 99.5, .ask = 100.5};
  if (symbol == "THR") return Price{.bid = 12.0, .ask = 12.1};
  return std::unexpected(std::make_error_code(std::errc::invalid_argument));
}

static Task<void> ask(SHMClient &client, std::string_view symbol, int &left, Dispatcher &d) {
  const Result<Price> p = co_await client.call<Price>(symbol);
  if (p) std::printf("%.*s %.2f %.2f\n", static_cast<int>(symbol.size()), symbol.data(), p->bid, p->ask);
  else std::printf("%.*s: %s\n", static_cast<int>(symbol.size()), symbol.data(), p.error().message().c_str());
  if (--left == 0) d.stop();
}

int main() {
  constexpr std::string_view kName = "example.prices";
  auto server = SHMServer::create(kName); // before the fork, so that the client finds it
  if (!server) {
    std::printf("no server: %s\n", server.error().message().c_str());
    return 1;
  }
  const pid_t parent = ::getpid();
  const pid_t child = ::fork();
  if (child == 0) { // the client
    Dispatcher d(1);
    auto client = SHMClient::open(kName);
    if (!client) ::_exit(1);
    int left = 3;
    for (const std::string_view symbol : {"QBM", "THR", "???"}) d.spawn(ask(**client, symbol, left, d));
    d.run();
    std::fflush(stdout);
    ::kill(parent, SIGTERM);
    ::_exit(0);
  }
  Dispatcher d(1);
  d.spawn((*server)->serve(look_up));
  (void)d.get_worker_reactor(0)->register_signal(SIGTERM, [&](int) {
    (*server)->stop();
    d.stop();
  });
  d.run();
  int status = 0;
  ::waitpid(child, &status, 0);
  (void)SHMServer::unlink(kName);
  return WIFEXITED(status) ? WEXITSTATUS(status) : 1;
}
