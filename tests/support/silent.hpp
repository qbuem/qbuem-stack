#pragma once
// An address of this machine from which no answer comes.

#include "test.hpp"

#include <qbuem/net/socket_addr.hpp>
#include <qbuem/net/socket_compat.hpp>

#include <chrono>
#include <netinet/in.h>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <vector>

/// Does not answer those who want to connect: like an address behind a network that leads nowhere.
class Silent {
public:
  Silent() {
    const int fd = keep(::socket(AF_INET, SOCK_STREAM, 0));
    sockaddr_in at{};
    at.sin_family = AF_INET;
    at.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t n = sizeof(at);
    EXPECT_EQ(::bind(fd, reinterpret_cast<const sockaddr *>(&at), n), 0);
    ::getsockname(fd, reinterpret_cast<sockaddr *>(&at), &n);
    address = qbuem::SocketAddr::from_sockaddr_in(at, ntohs(at.sin_port));
#ifdef __linux__ // it is silent when its queue is full. macOS is when nobody listens
    EXPECT_EQ(::listen(fd, 1), 0);
    for (int i = 0; i < 16; ++i) {
      const int c = keep(qbuem::net::make_socket(AF_INET, SOCK_STREAM, 0));
      (void)::connect(c, reinterpret_cast<const sockaddr *>(&at), n);
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
#endif
  }
  Silent(const Silent &) = delete;
  Silent &operator=(const Silent &) = delete;
  ~Silent() {
    for (const int fd : files_) ::close(fd);
  }
  qbuem::SocketAddr address;

private:
  int keep(int fd) { return files_.emplace_back(fd); }
  std::vector<int> files_;
};
