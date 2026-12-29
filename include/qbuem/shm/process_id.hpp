#pragma once

/**
 * @file qbuem/shm/process_id.hpp
 * @brief Tell whether the process that holds something in shared memory still runs.
 * @ingroup qbuem_shm
 */

#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#if defined(__APPLE__)
#  include <sys/proc.h>
#  include <sys/sysctl.h>
#endif

namespace qbuem::shm::detail {

/// A process, in a way that another can check. Numbers of processes are used again, so the time
/// of its start belongs to it. All zero: nobody.
struct ProcessId {
  uint64_t who = 0;   ///< Its number (22 bits), ten bits of `where`, and above that when it started.
  uint64_t where = 0; ///< The namespace of the number. Processes in other containers cannot be checked.
};
/// Numbers of processes are below this: 4 million on Linux, 100 thousand on macOS.
inline constexpr uint64_t kPidBits = 22;
/// The ten bits that belong to a namespace.
constexpr uint64_t mark_of(uint64_t where) noexcept { return ((where * 0x9E37'79B9'7F4A'7C15U) >> 54U) << kPidBits; }

/// When a process started, in some unit that is never 0. 0 if it has ended, 1 if that cannot be told.
inline uint32_t start_of(pid_t pid) noexcept {
#if defined(__APPLE__)
  int name[] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, pid};
  kinfo_proc info{};
  size_t n = sizeof(info);
  if (::sysctl(name, 4, &info, &n, nullptr, 0) != 0) return 1;
  if (n == 0 || info.kp_proc.p_stat == SZOMB) return 0;
  const timeval t = info.kp_proc.p_starttime;
  return static_cast<uint32_t>(static_cast<uint64_t>(t.tv_sec) * 1'000'000 + static_cast<uint64_t>(t.tv_usec)) | 2U;
#else
  char path[32];
  (void)std::snprintf(path, sizeof(path), "/proc/%d/stat", static_cast<int>(pid));
  std::FILE *f = std::fopen(path, "re");
  if (f == nullptr) return ::kill(pid, 0) != 0 && errno == ESRCH ? 0 : 1;
  char text[1024];
  const size_t n = std::fread(text, 1, sizeof(text) - 1, f);
  (void)std::fclose(f);
  if (n == 0) return 0; // it ended just now
  text[n] = '\0';
  // "number (name) state ...": the name may contain anything, also ')'.
  const char *p = std::strrchr(text, ')');
  if (p == nullptr || p[1] == '\0') return 1;
  const char state = p[2];
  unsigned long long threads = 0;
  unsigned long long start = 0;
  int field = 2;
  for (++p; *p != '\0'; ++p) {
    if (*p != ' ') continue;
    ++field;
    if (field == 20) threads = std::strtoull(p + 1, nullptr, 10);
    if (field == 22) {
      start = std::strtoull(p + 1, nullptr, 10);
      break;
    }
  }
  if (field != 22) return 1;
  // Ended, but its parent has not asked for the result yet. With other threads it goes on.
  if ((state == 'Z' || state == 'X') && threads <= 1) return 0;
  return static_cast<uint32_t>(start << 1U) | 2U;
#endif
}

inline uint64_t namespace_of_processes() noexcept {
#if defined(__linux__)
  struct stat st{};
  if (::stat("/proc/self/ns/pid", &st) == 0) return static_cast<uint64_t>(st.st_ino);
#endif
  return 1;
}

inline ProcessId this_process() noexcept {
  const pid_t pid = ::getpid();
  const uint64_t where = namespace_of_processes();
  return {.who = static_cast<uint64_t>(start_of(pid)) << 32U | mark_of(where) | static_cast<uint32_t>(pid), .where = where};
}

/// True only if that is certain.
inline bool has_ended(ProcessId id) noexcept {
  if (id.who == 0) return false;
  const uint64_t here = namespace_of_processes();
  // `where` is written after `who`, and cleared before it. Whoever was killed in between has left none, and nobody could ever
  // take the place again. The mark in `who` says enough then.
  if (id.where != here && (id.where != 0 || (id.who & (uint64_t{0x3ff} << kPidBits)) != mark_of(here))) return false;
  const uint32_t start = start_of(static_cast<pid_t>(id.who & ((uint64_t{1} << kPidBits) - 1)));
  if (start == 0) return true;
  const auto then = static_cast<uint32_t>(id.who >> 32U);
  return start != 1 && then != 1 && start != then;
}

/// A place in shared memory for somebody who uses it.
struct User {
  std::atomic<uint64_t> who; ///< 0: nobody. See ProcessId.
  std::atomic<uint64_t> where;
};

inline bool user_has_ended(const User &u) noexcept {
  const uint64_t who = u.who.load(std::memory_order_acquire);
  return has_ended({.who = who, .where = u.where.load(std::memory_order_relaxed)});
}
/// Take the place, if it is free or if the process that had it has ended.
inline bool become_user(User &u) noexcept {
  uint64_t who = u.who.load(std::memory_order_acquire);
  if (who != 0 && !user_has_ended(u)) return false;
  const ProcessId id = this_process();
  if (!u.who.compare_exchange_strong(who, id.who)) return false;
  u.where.store(id.where, std::memory_order_release);
  return true;
}
inline void leave_user(User &u) noexcept {
  u.where.store(0, std::memory_order_relaxed);
  u.who.store(0, std::memory_order_release);
}
/// Leaves again unless keep() is called: for the time until there is an object that does so.
class UserGuard {
public:
  explicit UserGuard(User &u) noexcept : user_(&u) {}
  UserGuard(const UserGuard &) = delete;
  UserGuard &operator=(const UserGuard &) = delete;
  ~UserGuard() {
    if (user_ != nullptr) leave_user(*user_);
  }
  void keep() noexcept { user_ = nullptr; }

private:
  User *user_;
};

} // namespace qbuem::shm::detail
