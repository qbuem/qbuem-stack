/**
 * coro_json.cpp — qbuem-stack JSON example
 *
 * qbuem-stack has no JSON library: take the one you like. Here it is a small header of the examples, json.hpp.
 * req.body() is delivered as raw bytes (std::string_view); the application
 * parses it directly.
 *
 * Build:
 *   cmake -DQBUEM_BUILD_EXAMPLES=ON ..
 *   make coro_json
 *
 * Test:
 *   curl http://localhost:8080/user/42
 *   curl -X POST http://localhost:8080/echo \
 *        -H "Content-Type: application/json" \
 *        -d '{"message":"hello","name":"qbuem"}'
 */
#include "../../json.hpp"

#include <qbuem/core/awaiters.hpp>
#include <qbuem/qbuem_stack.hpp>
#include <qbuem/compat/print.hpp>

#include <string>

using namespace qbuem;

// ─── Response DTOs ───────────────────────────────────────────────────────────
struct UserResponse {
    std::string message;
    std::string status;
    std::string version;
    std::string user_id;
};
JSON_FIELDS(UserResponse, message, status, version, user_id)

struct EchoResponse {
    std::string echo_message;
    std::string echo_name;
    bool        ok = true;
};
JSON_FIELDS(EchoResponse, echo_message, echo_name, ok)

// GET /user/:id — async coroutine handler
Task<void> async_user_handler(const Request& req, Response& res) {
    std::println("[Async] GET {}", req.path());

    co_await sleep(0); // yield control to the reactor once (coroutine demo)

    res.status(200)
       .header("Content-Type", "application/json")
       .body(to_json(UserResponse{
           "Hello from qbuem-stack Async Coroutines!",
           "success",
           std::string(Version::string),
           std::string(req.param("id")),
       }));
    co_return;
}

struct EchoRequest {
    std::string message = "(no message)";
    std::string name    = "(anonymous)";
};
JSON_FIELDS(EchoRequest, message, name)

// POST /echo — what is missing in the request has the defaults above
Task<void> echo_handler(const Request& req, Response& res) {
    EchoRequest in;
    try {
        in = from_json<EchoRequest>(req.body());
    } catch (const std::exception& e) {
        res.status(400).body(e.what());
        co_return;
    }

    res.status(200)
       .header("Content-Type", "application/json")
       .body(to_json(EchoResponse{in.message, in.name, true}));
    co_return;
}

int main() {
    App app;

    app.get("/user/:id", AsyncHandler(async_user_handler));
    app.post("/echo",    AsyncHandler(echo_handler));

    app.get("/", Handler([](const Request&, Response& res) {
        res.status(200).body("Welcome to qbuem-stack!");
    }));

    std::println("coro_json example: http://0.0.0.0:8080");
    std::println("  GET  /user/42");
    std::println("  POST /echo  body: {{\"message\":\"hi\",\"name\":\"qbuem\"}}");

    if (auto r = app.listen(8080); !r) {
        std::println(stderr, "listen failed: {}", r.error().message());
        return 1;
    }
}
