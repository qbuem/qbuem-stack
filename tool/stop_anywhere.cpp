// Stops the threads of a program at any place, for up to STOP microseconds: what happens once in a year on a quiet machine, because
// a thread has to lose its processor between two certain instructions, happens within seconds then.
//
// A library to be loaded before a test program, see stop_anywhere.sh. It sends signals to all threads, and their handler waits.

#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <pthread.h>
#include <thread>
#include <unistd.h>
#ifdef __APPLE__
#include <mach/mach.h>
#include <poll.h>
#include <sys/socket.h>
#else
#include <dirent.h>
#include <sys/syscall.h>
#endif

namespace {

std::atomic<uint32_t> g_most{0};
std::atomic<long> g_stops{0};

/// No thread_local: its first use in a thread takes memory, and the thread may have been stopped in malloc().
uint32_t any() noexcept {
  static std::atomic<uint32_t> state{12345};
  uint32_t x = state.fetch_add(0x9E37'79B9U, std::memory_order_relaxed);
  x = (x ^ (x >> 16U)) * 0x85EB'CA6BU;
  x = (x ^ (x >> 13U)) * 0xC2B2'AE35U;
  return x ^ (x >> 16U);
}

int64_t now_ns() noexcept {
  timespec t{};
  ::clock_gettime(CLOCK_MONOTONIC, &t);
  return int64_t{t.tv_sec} * 1'000'000'000 + t.tv_nsec;
}

void stop(int /*signal*/) {
  const int e = errno;
  ++g_stops;
  const int64_t wait = int64_t{any() % g_most} * 1000;
  if (any() % 4 == 0) {
    const timespec t{.tv_sec = 0, .tv_nsec = static_cast<long>(wait)};
    ::nanosleep(&t, nullptr); // another thread gets this processor
  } else {
    for (const int64_t end = now_ns() + wait; now_ns() < end;) {}
  }
  errno = e;
}

void stop_others() {
  sigset_t all;
  sigfillset(&all);
  ::pthread_sigmask(SIG_BLOCK, &all, nullptr);
  while (true) {
#ifdef __APPLE__
    thread_act_array_t threads = nullptr;
    mach_msg_type_number_t n = 0;
    if (::task_threads(mach_task_self(), &threads, &n) == KERN_SUCCESS) {
      const auto t = threads[any() % n]; // NOLINT(cppcoreguidelines-pro-bounds-pointer-arithmetic)
      if (t != ::pthread_mach_thread_np(::pthread_self()))
        if (const pthread_t p = ::pthread_from_mach_thread_np(t); p != nullptr) ::pthread_kill(p, SIGUSR2);
      for (mach_msg_type_number_t i = 0; i < n; ++i) ::mach_port_deallocate(mach_task_self(), threads[i]);
      ::vm_deallocate(mach_task_self(), reinterpret_cast<vm_address_t>(threads), n * sizeof(*threads));
    }
#else
    if (DIR *d = ::opendir("/proc/self/task"); d != nullptr) {
      const long me = ::syscall(SYS_gettid);
      while (const dirent *e = ::readdir(d))
        if (const long t = std::atol(e->d_name); t > 0 && t != me && any() % 3 == 0) ::syscall(SYS_tgkill, ::getpid(), t, SIGUSR2);
      ::closedir(d);
    }
#endif
    std::this_thread::sleep_for(std::chrono::microseconds(20 + any() % 300));
  }
}

struct Begin {
  Begin() {
    const char *most = std::getenv("STOP");
    if (most == nullptr || std::atoi(most) <= 0) return;
    g_most = static_cast<uint32_t>(std::atoi(most));
    struct sigaction s{};
    s.sa_handler = stop;
    sigemptyset(&s.sa_mask);
    s.sa_flags = SA_RESTART;
    ::sigaction(SIGUSR2, &s, nullptr);
    std::thread(stop_others).detach();
  }
  ~Begin() {
    if (g_stops > 0) std::fprintf(stderr, "stopped %ld times\n", g_stops.load());
  }
} const g_begin;

} // namespace

#ifdef __APPLE__
// Here connect() and poll() end with EINTR in spite of SA_RESTART, and the clients of the tests do not expect that.
static int connect_again(int fd, const sockaddr *to, socklen_t size) {
  const int r = ::connect(fd, to, size);
  if (r == 0 || errno != EINTR) return r;
  pollfd p{.fd = fd, .events = POLLOUT, .revents = 0};
  while (::poll(&p, 1, -1) < 0 && errno == EINTR) {}
  int e = 0;
  socklen_t n = sizeof(e);
  ::getsockopt(fd, SOL_SOCKET, SO_ERROR, &e, &n);
  errno = e;
  return e == 0 ? 0 : -1;
}
static int poll_again(pollfd *p, nfds_t n, int ms) {
  const int64_t end = now_ns() + int64_t{ms} * 1'000'000;
  while (true) {
    const int r = ::poll(p, n, ms);
    if (r >= 0 || errno != EINTR) return r;
    if (ms > 0) ms = static_cast<int>(end > now_ns() ? (end - now_ns()) / 1'000'000 : 0);
  }
}
struct Instead {
  const void *mine;
  const void *theirs;
};
__attribute__((used, section("__DATA,__interpose"))) static const Instead g_instead[] = {
    {reinterpret_cast<const void *>(connect_again), reinterpret_cast<const void *>(::connect)},
    {reinterpret_cast<const void *>(poll_again), reinterpret_cast<const void *>(::poll)},
};
#endif
