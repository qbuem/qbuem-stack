#pragma once
// A network that is slow, cuts everything into small pieces, breaks off at any byte, falls silent, or changes bits.

#include "test.hpp"

#include <arpa/inet.h>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <list>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <random>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

class BadNetwork {
public:
  struct Kind {
    size_t budget = 100'000; ///< So many bytes go through a connection, more or less, before something happens to it.
    int flips = 0;           ///< Of a million bytes so many have a wrong bit.
  };
  /// To a server at 127.0.0.1.
  BadNetwork(uint16_t server, Kind kind) : server_(server), kind_(kind) {
#ifdef __APPLE__
    std::signal(SIGPIPE, SIG_IGN);
#endif
    listener_ = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in a = here(0);
    EXPECT_EQ(::bind(listener_, reinterpret_cast<sockaddr *>(&a), sizeof(a)), 0);
    EXPECT_EQ(::listen(listener_, 64), 0);
    socklen_t n = sizeof(a);
    (void)::getsockname(listener_, reinterpret_cast<sockaddr *>(&a), &n);
    port = ntohs(a.sin_port);
    acceptor_ = std::thread([this] { accept(); });
  }
  BadNetwork(const BadNetwork &) = delete;
  BadNetwork &operator=(const BadNetwork &) = delete;
  ~BadNetwork() {
    is_over_ = true;
    acceptor_.join();
    for (auto &t : threads_) t.join();
    ::close(listener_);
  }
  /// From now on nothing happens to new connections, and the old ones end.
  void mend() { is_good_ = true; }

  uint16_t port = 0;
  std::atomic<int> broken{0};  ///< Connections.
  std::atomic<int> flipped{0}; ///< Bits.

private:
  static sockaddr_in here(uint16_t port) {
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = htons(port);
    return a;
  }
  void accept() {
    unsigned seed = 1;
    while (!is_over_) {
      pollfd p{.fd = listener_, .events = POLLIN, .revents = 0};
      if (::poll(&p, 1, 20) != 1) continue;
      const int fd = ::accept(listener_, nullptr, nullptr);
      if (fd >= 0) threads_.emplace_back([this, fd, s = seed++] { serve(fd, s); });
    }
  }
  static bool send_all(int fd, const char *p, size_t n) {
    while (n > 0) {
#ifdef MSG_NOSIGNAL
      const ssize_t w = ::send(fd, p, n, MSG_NOSIGNAL);
#else
      const ssize_t w = ::send(fd, p, n, 0);
#endif
      if (w < 0 && errno == EINTR) continue;
      if (w <= 0) return false;
      p += w;
      n -= static_cast<size_t>(w);
    }
    return true;
  }
  void serve(int client, unsigned seed) {
    std::minstd_rand random(seed * 7919);
    const auto one_of = [&](unsigned n) { return random() % n == 0; };
    const bool is_good = is_good_;
    const int server = ::socket(AF_INET, SOCK_STREAM, 0);
    const sockaddr_in a = here(server_);
    bool goes_on = ::connect(server, reinterpret_cast<const sockaddr *>(&a), sizeof(a)) == 0;
    const int on = 1;
    const timeval limit{.tv_sec = 1, .tv_usec = 0};
    for (const int fd : {client, server}) {
      (void)::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &on, sizeof(on));
      (void)::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &limit, sizeof(limit)); // both ends may wait for each other to read
    }
    size_t left = is_good ? SIZE_MAX : random() % (2 * kind_.budget);
    std::array<char, 16384> bytes{};
    while (goes_on && !is_over_ && is_good == is_good_) {
      std::array<pollfd, 2> p{{{.fd = client, .events = POLLIN, .revents = 0}, {.fd = server, .events = POLLIN, .revents = 0}}};
      if (::poll(p.data(), 2, 20) <= 0) continue;
      for (size_t i = 0; goes_on && i < 2; ++i) {
        if (p[i].revents == 0) continue;
        const ssize_t n = ::recv(p[i].fd, bytes.data(), !is_good && one_of(4) ? 1 + random() % 7 : bytes.size(), 0);
        if (n < 0 && errno == EINTR) continue;
        goes_on = n > 0;
        for (size_t at = 0; goes_on && at < static_cast<size_t>(n);) {
          size_t part = static_cast<size_t>(n) - at;
          if (!is_good && one_of(3)) part = std::min<size_t>(part, 1 + random() % 40);
          if (part >= left) {
            part = left;
            goes_on = false;
          }
          left -= part;
          for (size_t k = 0; !is_good && kind_.flips > 0 && k < part; ++k)
            if (random() % 1'000'000 < static_cast<unsigned>(kind_.flips)) {
              bytes[at + k] = static_cast<char>(bytes[at + k] ^ (1 << (random() % 8)));
              ++flipped;
            }
          if (!is_good && one_of(50)) std::this_thread::sleep_for(std::chrono::microseconds(random() % 3000));
          if (!send_all(p[1 - i].fd, bytes.data() + at, part)) goes_on = false;
          at += part;
        }
      }
    }
    if (left == 0) {
      ++broken;
      if (one_of(3)) // nobody says that it is over
        for (int i = 0; i < 80 && !is_over_ && !is_good_; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    if (one_of(2)) { // a reset, not an end
      const linger l{.l_onoff = 1, .l_linger = 0};
      for (const int fd : {client, server}) (void)::setsockopt(fd, SOL_SOCKET, SO_LINGER, &l, sizeof(l));
    }
    ::close(client);
    ::close(server);
  }

  uint16_t server_;
  Kind kind_;
  int listener_ = -1;
  std::atomic<bool> is_over_{false}, is_good_{false};
  std::list<std::thread> threads_;
  std::thread acceptor_;
};
