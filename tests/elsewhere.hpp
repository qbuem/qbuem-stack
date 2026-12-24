#pragma once
// Coroutines that go on in another thread, for tests.

#include <coroutine>
#include <cstdlib>
#include <pthread.h>

/// Not with std::thread::detach(): if the thread ends in that moment, pthread_detach() of glibc (seen
/// with 2.39) reads its memory after it is gone. This one is detached from the start.
///
/// Not inline: when an awaiter without members is awaited in a loop, Clang 18 puts the variables of
/// its await_suspend() into the frame of the coroutine, which the other thread may have destroyed.
[[gnu::noinline]] inline void resume_in_another_thread(std::coroutine_handle<> h) noexcept {
  pthread_attr_t detached;
  pthread_attr_init(&detached);
  pthread_attr_setdetachstate(&detached, PTHREAD_CREATE_DETACHED);
  pthread_t thread{};
  const int e = pthread_create(
      &thread, &detached,
      [](void *frame) -> void * {
        std::coroutine_handle<>::from_address(frame).resume();
        return nullptr;
      },
      h.address());
  pthread_attr_destroy(&detached);
  if (e != 0) std::abort(); // the test would wait for ever
}
