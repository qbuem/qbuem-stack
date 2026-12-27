#pragma once

/**
 * @file qbuem/pipeline/stream.hpp
 * @brief The receiving end of a channel, and operators that transform it.
 * @defgroup qbuem_stream Stream
 * @ingroup qbuem_pipeline
 *
 * @code
 * auto [numbers, channel] = make_stream<int>();
 * auto result = std::move(numbers)
 *     | stream_filter([](int x) { return x > 5; })
 *     | stream_map([](int x) -> Task<Result<int>> { co_return x * 2; })
 *     | stream_chunk(10);
 * while (auto chunk = co_await result.next()) { ... }
 * @endcode
 *
 * Every operator is a coroutine on the current reactor with a channel of its own for its
 * results. It runs ahead until that channel is full. For work that could be done in one function
 * a loop is much faster than a chain of operators.
 *
 * When the last copy of a Stream is gone its channel is closed: whoever sends to it gets an error,
 * and an operator that has nobody left to work for lets go of its own input.
 * @{
 */

#include <qbuem/common.hpp>
#include <qbuem/core/reactor.hpp>
#include <qbuem/core/task.hpp>
#include <qbuem/pipeline/async_channel.hpp>
#include <qbuem/pipeline/concepts.hpp>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <memory>
#include <optional>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace qbuem {

/// `T` for `Result<T>`, and for `T`.
template <typename R>
struct unwrap_result_impl {
  /// The type.
  using type = R;
};
/// The type in a `Result`.
template <typename T>
struct unwrap_result_impl<Result<T>> {
  /// The type.
  using type = T;
};
/// `T` for `Result<T>`, and for `T`.
template <typename R>
using unwrap_result_t = typename unwrap_result_impl<R>::type;

/// For code that wants to have the end of a stream as an item.
struct StreamEnd {};
/// An item, or the end.
template <typename T>
using StreamItem = std::variant<T, StreamEnd>;

/// Copies share the channel: each item goes to one of them. For all items twice see tee().
template <typename T>
class Stream {
public:
  using value_type = T;

  /// @param channel Where the items come from.
  explicit Stream(std::shared_ptr<AsyncChannel<T>> channel) : receiver_(std::make_shared<Receiver>(std::move(channel))) {}

  /// `co_await` gives `std::optional<T>`: nothing at the end.
  [[nodiscard]] auto next() { return receiver_->channel->recv(); }

  /// Two streams that both get all items. The slower one determines the speed.
  [[nodiscard]] std::pair<Stream, Stream> tee(size_t cap = 128) &&;

  /// The channel behind it.
  [[nodiscard]] std::shared_ptr<AsyncChannel<T>> channel() const { return receiver_->channel; }

private:
  struct Receiver {
    explicit Receiver(std::shared_ptr<AsyncChannel<T>> c) : channel(std::move(c)) {}
    Receiver(const Receiver &) = delete;
    Receiver &operator=(const Receiver &) = delete;
    ~Receiver() { channel->close(); }
    std::shared_ptr<AsyncChannel<T>> channel;
  };
  std::shared_ptr<Receiver> receiver_;
};

/// A stream, and the channel to send its items to. Close the channel at the end.
template <typename T>
auto make_stream(size_t cap = 256) {
  auto channel = std::make_shared<AsyncChannel<T>>(cap);
  return std::pair{Stream<T>(channel), channel};
}

namespace detail {

/// Start a coroutine on the current reactor. Without one it runs at once until it has to wait.
inline void start_here(Task<void> task) {
  const auto h = task.handle;
  if (Reactor *r = Reactor::current()) r->post([h] { h.resume(); }); // may throw, and then `task` still has it
  task.detach();
  if (Reactor::current() == nullptr) h.resume();
}

/**
 * The stream of what `body(input, channel)` sends to the channel. It ends when the body ends, or
 * with an exception.
 */
template <typename U, typename Input, typename Body>
Stream<U> transformed(Input input, Body body, size_t cap = 256) {
  auto [out, channel] = make_stream<U>(cap);
  start_here([](Input in, std::shared_ptr<AsyncChannel<U>> to, Body run) -> Task<void> {
    try {
      co_await run(in, *to);
    } catch (...) { // the end, like any other, but somebody should know
      report_exception();
    }
    to->close();
  }(std::move(input), std::move(channel), std::move(body)));
  return std::move(out);
}

} // namespace detail

/// Made by stream_map().
template <typename Fn>
struct StreamMapOp {
  /// The function.
  Fn fn;
};
/**
 * Transform every item with `fn(T)`, which gives `U`, `Result<U>` or `Task<Result<U>>`. The first
 * error ends the stream. A function that does not wait should be no coroutine: that saves an
 * allocation for every item.
 */
template <typename Fn>
auto stream_map(Fn fn) {
  return StreamMapOp<Fn>{std::move(fn)};
}
template <typename T, typename Fn>
auto operator|(Stream<T> stream, StreamMapOp<Fn> op) {
  using U = typename detail::StageOut<std::invoke_result_t<Fn &, T>>::type;
  return detail::transformed<U>(std::move(stream), [fn = std::move(op.fn)](Stream<T> &in, AsyncChannel<U> &out) mutable -> Task<void> {
    while (auto item = co_await in.next()) {
      auto result = co_await detail::step_of<U>(fn, std::move(*item));
      if (!result || !co_await out.send(std::move(*result))) co_return;
    }
  });
}

/// Made by stream_filter().
template <typename Fn>
struct StreamFilterOp {
  /// The condition.
  Fn fn;
};
/// Only the items for which `bool fn(const T &)` is true.
template <typename Fn>
auto stream_filter(Fn fn) {
  return StreamFilterOp<Fn>{std::move(fn)};
}
template <typename T, typename Fn>
Stream<T> operator|(Stream<T> stream, StreamFilterOp<Fn> op) {
  return detail::transformed<T>(std::move(stream), [fn = std::move(op.fn)](Stream<T> &in, AsyncChannel<T> &out) mutable -> Task<void> {
    while (auto item = co_await in.next())
      if (fn(std::as_const(*item)) && !co_await out.send(std::move(*item))) co_return;
  });
}

/// Made by stream_chunk().
struct StreamChunkOp {
  /// Items in a chunk.
  size_t n;
};
/// Vectors of `n` items; the last may be shorter.
inline StreamChunkOp stream_chunk(size_t n) { return {std::max<size_t>(n, 1)}; }
template <typename T>
Stream<std::vector<T>> operator|(Stream<T> stream, StreamChunkOp op) {
  using Chunk = std::vector<T>;
  return detail::transformed<Chunk>(std::move(stream), [n = op.n](Stream<T> &in, AsyncChannel<Chunk> &out) -> Task<void> {
    Chunk chunk;
    while (auto item = co_await in.next()) {
      if (chunk.empty()) chunk.reserve(n);
      chunk.push_back(std::move(*item));
      if (chunk.size() == n && !co_await out.send(std::exchange(chunk, {}))) co_return;
    }
    if (!chunk.empty()) (void)co_await out.send(std::move(chunk));
  });
}

/// Made by stream_take_while().
template <typename Fn>
struct StreamTakeWhileOp {
  /// The condition.
  Fn fn;
};
/// Ends with the first item for which `bool fn(const T &)` is false.
template <typename Fn>
auto stream_take_while(Fn fn) {
  return StreamTakeWhileOp<Fn>{std::move(fn)};
}
template <typename T, typename Fn>
Stream<T> operator|(Stream<T> stream, StreamTakeWhileOp<Fn> op) {
  return detail::transformed<T>(std::move(stream), [fn = std::move(op.fn)](Stream<T> &in, AsyncChannel<T> &out) mutable -> Task<void> {
    while (auto item = co_await in.next())
      if (!fn(std::as_const(*item)) || !co_await out.send(std::move(*item))) co_return;
  });
}

/// Made by stream_scan().
template <typename State, typename Fn>
struct StreamScanOp {
  /// The state at first.
  State init;
  /// The function.
  Fn fn;
};
/// Every item becomes `fn(state, item)`; `State &state` is kept from one to the next.
template <typename State, typename Fn>
auto stream_scan(State init, Fn fn) {
  return StreamScanOp<State, Fn>{std::move(init), std::move(fn)};
}
template <typename T, typename State, typename Fn>
auto operator|(Stream<T> stream, StreamScanOp<State, Fn> op) {
  using U = std::invoke_result_t<Fn &, State &, T>;
  return detail::transformed<U>(std::move(stream), [state = std::move(op.init), fn = std::move(op.fn)](
                                                       Stream<T> &in, AsyncChannel<U> &out) mutable -> Task<void> {
    while (auto item = co_await in.next())
      if (!co_await out.send(fn(state, std::move(*item)))) co_return;
  });
}

/// Made by stream_map_filter().
template <typename MapFn, typename FilterFn>
struct StreamMapFilterOp {
  /// The function.
  MapFn map_fn;
  /// The condition for its results.
  FilterFn pred;
};
/// stream_map() and then stream_filter(), with one coroutine instead of two.
template <typename MapFn, typename FilterFn>
auto stream_map_filter(MapFn map_fn, FilterFn pred) {
  return StreamMapFilterOp<MapFn, FilterFn>{std::move(map_fn), std::move(pred)};
}
template <typename T, typename MapFn, typename FilterFn>
auto operator|(Stream<T> stream, StreamMapFilterOp<MapFn, FilterFn> op) {
  using U = typename detail::StageOut<std::invoke_result_t<MapFn &, T>>::type;
  return detail::transformed<U>(std::move(stream), [map = std::move(op.map_fn), pred = std::move(op.pred)](
                                                       Stream<T> &in, AsyncChannel<U> &out) mutable -> Task<void> {
    while (auto item = co_await in.next()) {
      auto result = co_await detail::step_of<U>(map, std::move(*item));
      if (!result) co_return;
      if (pred(std::as_const(*result)) && !co_await out.send(std::move(*result))) co_return;
    }
  });
}

/// Made by stream_flat_map().
template <typename Fn>
struct StreamFlatMapOp {
  /// The function.
  Fn fn;
};
/// Every item becomes a stream, `Stream<U> fn(T)`; their items follow each other.
template <typename Fn>
auto stream_flat_map(Fn fn) {
  return StreamFlatMapOp<Fn>{std::move(fn)};
}
template <typename T, typename Fn>
auto operator|(Stream<T> stream, StreamFlatMapOp<Fn> op) {
  using U = typename std::invoke_result_t<Fn &, T>::value_type;
  return detail::transformed<U>(std::move(stream), [fn = std::move(op.fn)](Stream<T> &in, AsyncChannel<U> &out) mutable -> Task<void> {
    while (auto item = co_await in.next()) {
      auto inner = fn(std::move(*item));
      while (auto i = co_await inner.next())
        if (!co_await out.send(std::move(*i))) co_return;
    }
  });
}

/// The first item of both, the second of both, … Ends with the shorter one.
template <typename T, typename U>
Stream<std::pair<T, U>> stream_zip(Stream<T> a, Stream<U> b, size_t cap = 256) {
  using Both = std::pair<T, U>;
  return detail::transformed<Both>(std::pair{std::move(a), std::move(b)}, [](std::pair<Stream<T>, Stream<U>> &in, AsyncChannel<Both> &out) -> Task<void> {
    while (auto first = co_await in.first.next()) {
      auto second = co_await in.second.next();
      if (!second || !co_await out.send(Both{std::move(*first), std::move(*second)})) co_return;
    }
  }, cap);
}

/// The items of all streams as they come. Ends when all have ended.
template <typename T>
Stream<T> stream_merge(std::vector<Stream<T>> streams, size_t cap = 256) {
  auto [out, channel] = make_stream<T>(cap);
  if (streams.empty()) channel->close();
  auto left = std::make_shared<std::atomic<size_t>>(streams.size());
  for (auto &s : streams)
    detail::start_here([](Stream<T> in, std::shared_ptr<AsyncChannel<T>> to, std::shared_ptr<std::atomic<size_t>> n) -> Task<void> {
      try {
        while (auto item = co_await in.next())
          if (!co_await to->send(std::move(*item))) break;
      } catch (...) { // the others go on
        detail::report_exception();
      }
      if (n->fetch_sub(1, std::memory_order_acq_rel) == 1) to->close();
    }(std::move(s), channel, left));
  return std::move(out);
}

template <typename T>
std::pair<Stream<T>, Stream<T>> Stream<T>::tee(size_t cap) && {
  auto [a, to_a] = make_stream<T>(cap);
  auto [b, to_b] = make_stream<T>(cap);
  detail::start_here([](Stream<T> in, std::shared_ptr<AsyncChannel<T>> x, std::shared_ptr<AsyncChannel<T>> y) -> Task<void> {
    try {
      while (auto item = co_await in.next()) {
        // One of them may be gone, the other goes on.
        const Result<void> first = co_await x->send(*item);
        const Result<void> second = co_await y->send(std::move(*item));
        if (!first && !second) break;
      }
    } catch (...) { // the copy, for example
      detail::report_exception();
    }
    x->close();
    y->close();
  }(std::move(*this), std::move(to_a), std::move(to_b)));
  return {std::move(a), std::move(b)};
}

} // namespace qbuem

/** @} */
