#pragma once
// A port for tests in which nobody may listen: also not another program, which runs at the same time.

#include <arpa/inet.h>
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

/// Free for IPv4 and IPv6, and another one each time. It is below those that the system gives to whoever asks for port 0:
/// one of these may belong to another test a moment after it was closed, or for the other kind of address all the while.
/// 0 if there is none.
inline uint16_t quiet_port() {
  static std::atomic<int> next{::getpid() % 10'000 * 631}; // several tests may run at once, and their numbers follow each other
  const auto is_free = [](int family, const auto &address) {
    const int fd = ::socket(family, SOCK_STREAM, 0);
    if (fd < 0) return true; // no such addresses here
    const int on = 1;
    if (family == AF_INET6) (void)::setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &on, sizeof(on));
    const bool is = ::bind(fd, reinterpret_cast<const sockaddr *>(&address), sizeof(address)) == 0 || errno == EADDRNOTAVAIL;
    ::close(fd);
    return is;
  };
  for (int i = 0; i < 1000; ++i) {
    const auto port = static_cast<uint16_t>(10'000 + next++ % 10'000);
    sockaddr_in four{};
    four.sin_family = AF_INET;
    four.sin_port = htons(port);
    four.sin_addr.s_addr = htonl(INADDR_ANY);
    sockaddr_in6 six{};
    six.sin6_family = AF_INET6;
    six.sin6_port = htons(port);
    six.sin6_addr = in6addr_any;
    if (is_free(AF_INET, four) && is_free(AF_INET6, six)) return port;
  }
  return 0;
}
