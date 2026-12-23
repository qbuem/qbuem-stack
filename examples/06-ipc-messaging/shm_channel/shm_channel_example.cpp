/**
 * @file shm_channel_example.cpp
 * @brief Two processes: one sends sensor readings, the other waits for them in its reactor.
 */

#include <qbuem/compat/print.hpp>
#include <qbuem/core/dispatcher.hpp>
#include <qbuem/shm/shm_channel.hpp>

#include <sys/wait.h>
#include <unistd.h>

using namespace qbuem;
using namespace qbuem::shm;

struct Reading { // bytes only: a pointer would mean nothing to the other process
  uint32_t sensor;
  float temperature;
};
using Channel = SHMChannel<Reading>;

static constexpr const char *kName = "qbuem_example_readings";

static Task<void> receive(Channel &channel, Dispatcher &dispatcher) {
  int n = 0;
  double sum = 0;
  while (auto reading = co_await channel.recv()) { // sleeps while there is none
    sum += (*reading)->temperature;                // read where the sender has written it
    ++n;
  }
  std::println("receiver: {} readings, {:.1f} degrees on average", n, sum / n);
  dispatcher.stop();
}

static int receiver() {
  auto channel = Channel::open_or_create(kName, 256); // whoever comes first
  if (!channel) return 1;
  Dispatcher dispatcher(1);
  dispatcher.spawn(receive(**channel, dispatcher));
  dispatcher.run();
  return 0;
}

static int sender() {
  auto channel = Channel::open_or_create(kName, 256);
  if (!channel) return 1;
  for (uint32_t i = 0; i < 10'000; ++i)
    while (!(*channel)->try_send({.sensor = i % 4, .temperature = 20.0F + static_cast<float>(i % 10)})) ::usleep(10);
  (*channel)->close(); // the receiver still gets what is left
  return 0;
}

int main() {
  (void)Channel::unlink(kName); // left by an earlier run?
  const pid_t child = ::fork();
  if (child == 0) ::_exit(sender());
  const int result = receiver();
  int status = 0;
  ::waitpid(child, &status, 0);
  (void)Channel::unlink(kName);
  return result != 0 || status != 0 ? 1 : 0;
}
