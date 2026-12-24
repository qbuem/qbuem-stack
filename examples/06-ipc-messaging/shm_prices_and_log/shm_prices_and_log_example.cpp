/**
 * @file shm_prices_and_log_example.cpp
 * @brief Two processes: one tells prices to everybody who listens, the other answers with lines of text.
 *
 * SHMPublisher / SHMSubscriber: one to many, who is too slow misses some.
 * SHMSender / SHMReceiver: one to one, messages of any length, nothing is lost.
 */

#include <qbuem/core/dispatcher.hpp>
#include <qbuem/shm/shm_broadcast.hpp>
#include <qbuem/shm/shm_byte_channel.hpp>

#include <cstdio>
#include <iostream>
#include <string>
#include <sys/wait.h>
#include <unistd.h>

using namespace qbuem;

struct Price {
  int item;
  double value;
};

Task<void> watch(shm::SHMSubscriber<Price> &prices, shm::SHMSender &log, Dispatcher &threads) {
  while (auto p = co_await prices.recv()) {
    std::string line = "item " + std::to_string(p->item) + " now costs " + std::to_string(p->value);
    if (!co_await log.send(line)) break;
  }
  if (prices.lost() > 0) co_await log.send("missed " + std::to_string(prices.lost()));
  log.close();
  threads.stop();
}

Task<void> print(shm::SHMReceiver &log, int &lines, Dispatcher &threads) {
  while (auto line = co_await log.recv()) {
    std::cout << line->text() << '\n';
    ++lines;
  }
  threads.stop();
}

int main() {
  const std::string prices_name = "ex_prices" + std::to_string(::getpid());
  const std::string log_name = "ex_log" + std::to_string(::getpid());

  // Make both before the other process starts, so that it finds them.
  auto prices = shm::SHMPublisher<Price>::create(prices_name, 256);
  { auto made = shm::SHMSender::create(log_name, 1 << 16); }
  auto log = shm::SHMReceiver::open(log_name);
  if (!prices || !log) {
    std::cerr << "no shared memory\n";
    return 1;
  }

  const pid_t child = ::fork();
  if (child == 0) {
    auto in = shm::SHMSubscriber<Price>::open(prices_name, shm::From::Oldest);
    auto out = shm::SHMSender::create(log_name, 1 << 16);
    if (!in || !out) ::_exit(1);
    Dispatcher threads(1);
    threads.spawn(watch(**in, **out, threads));
    threads.run();
    ::_exit(0);
  }

  for (int i = 1; i <= 5; ++i) (*prices)->publish(Price{i, i * 1.5}); // never waits
  (*prices)->close();

  int lines = 0;
  Dispatcher threads(1);
  threads.spawn(print(**log, lines, threads));
  threads.run();

  int status = 0;
  ::waitpid(child, &status, 0);
  (void)shm::SHMPublisher<Price>::unlink(prices_name);
  (void)shm::SHMSender::unlink(log_name);
  return status == 0 && lines == 5 ? 0 : 1;
}
