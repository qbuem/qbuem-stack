/**
 * @file kqueue_sophistication.cpp
 * @brief The kqueue reactor of macOS used directly: descriptors, timers, wake-ups.
 */
#include <qbuem/core/kqueue_reactor.hpp>
#include <qbuem/io/buffer_pool.hpp>
#include <qbuem/compat/print.hpp>
#include <chrono>
#include <unistd.h>
#include <fcntl.h>
#include <string>
#include <vector>
#include <array>

using namespace qbuem;

int main() {
    std::println("--- qbuem-stack kqueue Sophistication Demo ---");

    qbuem::KqueueReactor reactor;
    qbuem::BufferPool<4096, 16> pool;

    // 1. Demonstrate Multi-event Batching & Pointer-direct Dispatch
    std::array<int, 2> pipe_fds;
    if (pipe(pipe_fds.data()) == -1) return 1;
    fcntl(pipe_fds[0], F_SETFL, O_NONBLOCK);

    auto start_time = std::chrono::steady_clock::now();

    reactor.register_event(pipe_fds[0], qbuem::EventType::Read, [&](int fd) {
        auto end_time = std::chrono::steady_clock::now();
        auto diff = std::chrono::duration_cast<std::chrono::microseconds>(end_time - start_time);
        std::println("[Event] Received data on fd {} in {}us", fd, diff.count());

        // A buffer from the pool
        if (auto *buf = pool.acquire()) {
            ssize_t n = read(fd, buf->data, sizeof(buf->data));
            if (n > 0) {
                std::println("[Buffer] Read {} bytes, {} buffers left", n, pool.available());
                std::println("[Buffer] Content: {}",
                             std::string(reinterpret_cast<char*>(buf->data), static_cast<size_t>(n)));
            }
            buf->release();
        }

        reactor.stop();
    });

    // Write some data to trigger the event
    const char* msg = "Hello sophisticated kqueue!";
    write(pipe_fds[1], msg, 27);

    std::println("[Main] Polling...");
    while (reactor.is_running()) {
        reactor.poll(100);
    }

    close(pipe_fds[0]);
    close(pipe_fds[1]);

    // 2. Demonstrate Batching with multiple events.
    // NOTE: poll() returns the number of *kevent* (fd) events dispatched; timers
    // fire through the internal TimerWheel and are NOT included in that count, so
    // count actual fires via the timer callbacks (single-threaded: callbacks run
    // inside poll() on this thread, so a plain int is safe).
    std::println("\n[Main] Demonstrating batching with timers...");
    int timers_fired = 0;
    for (int i = 0; i < 10; ++i) {
        reactor.register_timer(10 * (i + 1), [i, &timers_fired](int id) {
            std::println("[Timer] Timer {} (id {}) fired", i, id);
            ++timers_fired;
        });
    }

    while (timers_fired < 10) {
        reactor.poll(100);
    }

    std::println("--- Demo completed ---");

    return 0;
}
