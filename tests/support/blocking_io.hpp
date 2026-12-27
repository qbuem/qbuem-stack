#pragma once

// read() and write() for the clients of tests, which have threads and sockets that block.
//
// A thread that has given up an io_uring gets EINTR for a call that is waiting, without any signal: the
// kernel makes it clean up. With SO_RCVTIMEO such a call is not started again by itself.

#include <cerrno>
#include <cstddef>
#include <unistd.h>

inline ssize_t blocking_read(int fd, void *buf, size_t n) {
  ssize_t r = 0;
  do r = ::read(fd, buf, n);
  while (r < 0 && errno == EINTR);
  return r;
}
inline ssize_t blocking_write(int fd, const void *buf, size_t n) {
  ssize_t r = 0;
  do r = ::write(fd, buf, n);
  while (r < 0 && errno == EINTR);
  return r;
}
