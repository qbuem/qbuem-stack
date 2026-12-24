/**
 * @file examples/tcp_echo_server.cpp
 * @brief TcpListener + TcpStream — asynchronous TCP echo server example.
 */
#include <qbuem/core/cancel.hpp>
#include <qbuem/core/dispatcher.hpp>
#include <qbuem/core/task.hpp>
#include <qbuem/net/socket_addr.hpp>
#include <qbuem/net/tcp_listener.hpp>
#include <qbuem/net/tcp_stream.hpp>

#include <atomic>
#include <array>
#include <chrono>
#include <cstring>
#include <stop_token>
#include <thread>
#include <qbuem/compat/print.hpp>

using namespace qbuem;
using namespace std::chrono_literals;
using std::println;
using std::print;

static std::atomic<size_t> g_connections{0};
static std::atomic<size_t> g_echo_bytes{0};

// ─── Echo handler coroutine ───────────────────────────────────────────────────

Task<Result<void>> handle_connection(TcpStream stream, std::stop_token stop) {
    g_connections.fetch_add(1, std::memory_order_relaxed);

    std::array<std::byte, 1024> buf{};

    while (true) {
        // Async read (co_await from the Reactor event loop)
        auto n = co_await with_stop(stream.read(buf), stop);
        if (!n || *n == 0) break;  // connection closed, or the server stops

        // Echo: send back the received data
        std::span<const std::byte> view{buf.data(), *n};
        auto sent = co_await stream.write(view);
        if (!sent) break;

        g_echo_bytes.fetch_add(*n, std::memory_order_relaxed);
    }
    co_return {};
}

// ─── Accept loop coroutine ────────────────────────────────────────────────────

Task<Result<void>> accept_loop(TcpListener& listener, Dispatcher& dispatcher, std::stop_token stop) {
    while (true) {
        auto stream = co_await with_stop(listener.accept(), stop);
        if (!stream) break;  // the server stops

        println("[tcp] New connection accepted");

        // Spawn the connection handler as a separate coroutine
        dispatcher.spawn(handle_connection(std::move(*stream), stop));
    }
    co_return {};
}

// ─── main ─────────────────────────────────────────────────────────────────────

int main() {
    println("=== TCP Echo Server (port 18080) ===");

    // Bind TcpListener
    auto addr = SocketAddr::from_ipv4("127.0.0.1", 18080);
    if (!addr) {
        println(stderr, "[tcp] Invalid address");
        return 1;
    }

    auto listener = TcpListener::bind(*addr);
    if (!listener) {
        println(stderr, "[tcp] bind failed");
        return 1;
    }

    println("[tcp] Listening on 127.0.0.1:18080");
    println("[tcp] (Connect with: nc 127.0.0.1 18080)");
    println("[tcp] Running for 5 seconds then shutting down...");

    Dispatcher dispatcher(1);
    std::jthread run_th([&] { dispatcher.run(); });

    // Spawn accept loop
    std::stop_source stop;
    dispatcher.spawn(accept_loop(*listener, dispatcher, stop.get_token()));

    // Auto-shutdown after 5 seconds (example only)
    std::this_thread::sleep_for(5s);

    stop.request_stop();
    dispatcher.drain();  // until the coroutines have ended
    dispatcher.stop();
    run_th.join();

    println("[tcp] Stats: connections={} echo_bytes={}",
            g_connections.load(), g_echo_bytes.load());
    return 0;
}
