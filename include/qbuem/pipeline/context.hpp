#pragma once

/**
 * @file qbuem/pipeline/context.hpp
 * @brief Pipeline item context — immutable persistent linked-list
 * @defgroup qbuem_pipeline_context Context
 * @ingroup qbuem_pipeline
 *
 * Context is an immutable type that carries metadata for pipeline items.
 * It is stored in coroutine frames and remains valid across co_await boundaries.
 *
 * ## Key properties
 * - **Immutable**: `put()` returns a new Context; the original is unchanged
 * - **O(1) copy**: only the shared_ptr head is copied
 * - **put()**: one allocation; get() goes through the list from the newest entry
 * - **Coroutine-safe**: stored in the frame rather than thread_local, so valid after thread switches
 *
 * ## Usage example
 * @code
 * Context ctx;
 * ctx = ctx.put(TraceCtx{...});
 * ctx = ctx.put(RequestId{"abc-123"});
 *
 * auto trace = ctx.get<TraceCtx>();  // std::optional<TraceCtx>
 * auto rid   = ctx.get_ptr<RequestId>(); // const RequestId* (no copy)
 * @endcode
 * @{
 */

#include <chrono>
#include <memory>
#include <optional>
#include <string>
#include <typeinfo>
#include <utility>
#include <vector>

namespace qbuem {

// ---------------------------------------------------------------------------
// Built-in Context slot type declarations (defined in pipeline/trace_context.hpp)
// ---------------------------------------------------------------------------
struct TraceCtx;      ///< W3C TraceContext (trace_id, span_id, flags)
struct RequestId;     ///< Unique HTTP request ID
struct AuthSubject;   ///< Authenticated user identifier
struct AuthRoles;     ///< Authenticated user role list
struct Deadline;      ///< Request processing deadline timestamp
struct ActiveSpan;    ///< Currently active tracing Span
struct EventTime;     ///< Original event occurrence timestamp (for windowing)
struct SagaId;        ///< Saga distributed transaction ID
struct IdempotencyKey; ///< Idempotency key

/**
 * @brief Values that travel with an item, found by their type.
 *
 * put() gives a new Context and leaves this one as it is, so copies can be given to other
 * threads. Copying costs one reference count, a lookup goes through the values put last first.
 */
class Context {
public:
  Context() noexcept = default;

  /// This context plus `value`. An earlier value of the same type is hidden.
  template <typename T>
  [[nodiscard]] Context put(T value) const {
    return Context(std::make_shared<const Holder<T>>(head_, std::move(value)));
  }

  /// The value of type `T`, if there is one.
  template <typename T>
  [[nodiscard]] std::optional<T> get() const {
    const T *p = get_ptr<T>();
    return p != nullptr ? std::optional<T>(*p) : std::nullopt;
  }

  /// Null if there is none. Valid for as long as this context or a copy exists.
  template <typename T>
  [[nodiscard]] const T *get_ptr() const noexcept {
    for (const Node *n = head_.get(); n != nullptr; n = n->next.get())
      if (n->type == typeid(T)) return &static_cast<const Holder<T> *>(n)->value;
    return nullptr;
  }

  /// Is there nothing in it?
  [[nodiscard]] bool empty() const noexcept { return !head_; }

private:
  struct Node {
    const std::type_info &type;
    std::shared_ptr<const Node> next;
  };
  template <typename T>
  struct Holder : Node {
    T value;
    Holder(std::shared_ptr<const Node> n, T v) : Node{typeid(T), std::move(n)}, value(std::move(v)) {}
  };

  explicit Context(std::shared_ptr<const Node> head) noexcept : head_(std::move(head)) {}

  std::shared_ptr<const Node> head_;
};

/** @brief W3C Trace Context (W3C traceparent standard). */
struct TraceCtx {
  std::array<uint8_t, 16> trace_id{};  ///< 128-bit trace identifier
  std::array<uint8_t, 8> span_id{};    ///< 64-bit span identifier
  uint8_t flags = 0;                   ///< trace-flags (bit 0 = sampled)
};

/** @brief Unique HTTP request ID (UUID v4 format recommended). */
struct RequestId {
  /// The id.
  std::string value;
};

/** @brief Authenticated user identifier. */
struct AuthSubject {
  /// The user.
  std::string value;
};

/** @brief Authenticated user role list. */
struct AuthRoles {
  /// The roles.
  std::vector<std::string> values;
};

/** @brief Processing deadline. A cancellation signal is sent via stop_token when exceeded. */
struct Deadline {
  /// The time.
  std::chrono::steady_clock::time_point at;
};

/** @brief Active tracing Span ID (used for creating child spans). */
struct ActiveSpan {
  /// The id.
  std::array<uint8_t, 8> span_id{};
};

/** @brief Original event occurrence timestamp (used for windowing and watermarking). */
struct EventTime {
  /// When it happened.
  std::chrono::system_clock::time_point at;
};

/** @brief Saga distributed transaction identifier. */
struct SagaId {
  /// The id.
  std::string value;
};

/** @brief Idempotency key — used to prevent duplicate processing. */
struct IdempotencyKey {
  /// The key.
  std::string value;
};

} // namespace qbuem

/** @} */
