#pragma once

/**
 * @file qbuem/shm/shm_call.hpp
 * @brief Ask another process, and wait for its answer.
 * @defgroup qbuem_shm_call SHMServer, SHMClient
 * @ingroup qbuem_shm
 *
 * @code
 * // One process
 * auto server = SHMServer::create("prices");
 * co_await (*server)->serve([&](std::string_view symbol) -> Result<Price> { return find(symbol); });
 *
 * // Any number of others
 * auto client = SHMClient::open("prices");
 * Result<Price> price = co_await (*client)->call<Price>("QBM");
 * @endcode
 *
 * Any of them may be killed at any moment. A question is answered at most once: if the server ends while it works
 * on one, the client is told `connection_reset`, and nobody does it again.
 * @{
 */

#include <qbuem/common.hpp>
#include <qbuem/core/task.hpp>
#include <qbuem/pipeline/task_group.hpp>
#include <qbuem/shm/process_id.hpp>
#include <qbuem/shm/shm_segment.hpp>
#include <qbuem/shm/shm_wait.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cassert>
#include <chrono>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>
#include <vector>

namespace qbuem::shm {

/// First bytes of the memory, "QBUEMRC1". Another layout has another number.
inline constexpr uint64_t kSHMCallMagic = 0x3143524D45554251; // "QBUEMRC1": changes with the layout

/** @brief What `SHMServer::create()` makes. The memory has room for all of it. */
struct SHMCallOptions {
  size_t calls = 64;          ///< So many can be on their way at the same time, from all clients. At most 448.
  size_t max_request = 1008;  ///< Bytes.
  size_t max_response = 4064; ///< Bytes.
};

namespace detail {

/// Bytes, or a value that can be copied like them.
template <typename T>
concept CallText = std::convertible_to<const T &, std::string_view>;
template <typename T>
concept CallBytes = !CallText<T> && std::convertible_to<const T &, std::span<const std::byte>>;
template <typename T>
concept CallValue = !CallText<T> && !CallBytes<T> && std::is_trivially_copyable_v<T> && !std::is_pointer_v<T> && alignof(T) <= 16;

template <typename T>
  requires CallText<T> || CallBytes<T> || CallValue<T>
std::span<const std::byte> call_bytes(const T &v) noexcept {
  if constexpr (CallText<T>) return std::as_bytes(std::span(std::string_view(v)));
  else if constexpr (CallBytes<T>) return v;
  else return std::as_bytes(std::span(&v, 1));
}

/// Written by the client, except for `state`.
struct CallRequest {
  std::atomic<uint64_t> state; ///< Number of the call, and below that a CallStage.
  uint32_t size;
  uint32_t unused;
  // The bytes follow: with up to 48 they come with the same cache line.
};
/// Written by the server, except for `waits`.
struct CallResponse {
  std::atomic<uint64_t> done; ///< Number of the last call that was answered.
  uint32_t size;
  int32_t error;
  std::atomic<uint32_t> waits; ///< The client sleeps, and no byte has been sent for it yet.
  std::array<uint32_t, 3> unused;
  // The bytes follow.
};
static_assert(sizeof(CallRequest) == 16 && sizeof(CallResponse) == 32);

enum class CallStage : uint8_t {
  Free,
  Requested,
  Running,
  Done,
  Abandoned ///< Running, but nobody waits for the answer. The server makes it free.
};

struct CallHeader {
  static constexpr size_t kWords = 7;
  std::atomic<uint64_t> magic; ///< Written last.
  uint64_t calls;
  uint64_t max_request;
  uint64_t max_response;
  alignas(kCacheLineSize) User server;
  alignas(kCacheLineSize) std::array<std::atomic<uint64_t>, kWords> requested; ///< A bit for each place.
  std::atomic<uint32_t> server_waits;
};

/// The memory: a header, who has which place, and the places.
class CallMemory {
public:
  static constexpr size_t kMaxCalls = CallHeader::kWords * 64;
  static constexpr size_t kMaxBytes = size_t{1} << 30U;

  CallHeader *header = nullptr;
  size_t calls = 0;
  size_t max_request = 0;
  size_t max_response = 0;

  static Result<CallMemory> open(std::string_view name) {
    auto seg = SHMSegment::open(name);
    if (!seg) return std::unexpected(seg.error());
    // Another process has written this: believe nothing.
    if (seg->size() < sizeof(CallHeader)) return bad(std::errc::invalid_argument);
    const auto *h = static_cast<const CallHeader *>(seg->base());
    const uint64_t magic = h->magic.load(std::memory_order_acquire);
    if (magic == 0) return bad(std::errc::resource_unavailable_try_again); // being made
    const SHMCallOptions o{.calls = h->calls, .max_request = h->max_request, .max_response = h->max_response};
    if (magic != kSHMCallMagic || !is_valid(o) || size_of(o) > seg->size()) return bad(std::errc::invalid_argument);
    return CallMemory(std::move(*seg), o);
  }
  static Result<CallMemory> create(std::string_view name, const SHMCallOptions &o) {
    auto seg = SHMSegment::create(name, size_of(o));
    if (!seg) return std::unexpected(seg.error());
    CallMemory m(std::move(*seg), o);
    m.header->calls = o.calls;
    m.header->max_request = o.max_request;
    m.header->max_response = o.max_response;
    m.header->magic.store(kSHMCallMagic, std::memory_order_release);
    return m;
  }
  static bool is_valid(const SHMCallOptions &o) noexcept {
    return o.calls > 0 && o.calls <= kMaxCalls && o.max_request <= kMaxBytes && o.max_response <= kMaxBytes;
  }

  [[nodiscard]] User &owner(size_t i) const noexcept { return reinterpret_cast<User *>(base() + kOwners)[i]; }
  [[nodiscard]] CallRequest &request(size_t i) const noexcept { return *reinterpret_cast<CallRequest *>(place(i)); }
  [[nodiscard]] CallResponse &response(size_t i) const noexcept { return *reinterpret_cast<CallResponse *>(place(i) + request_room_); }
  [[nodiscard]] std::byte *request_bytes(size_t i) const noexcept { return place(i) + sizeof(CallRequest); }
  [[nodiscard]] std::byte *response_bytes(size_t i) const noexcept { return place(i) + request_room_ + sizeof(CallResponse); }

  static uint64_t state(uint64_t number, CallStage s) noexcept { return number << 3U | static_cast<uint64_t>(s); }
  /// Go from one stage to another, if nobody else has.
  bool change(size_t i, uint64_t number, CallStage from, CallStage to) const noexcept { // NOLINT(modernize-use-nodiscard)
    uint64_t expected = state(number, from);
    return request(i).state.compare_exchange_strong(expected, state(number, to));
  }

private:
  static constexpr size_t kOwners = sizeof(CallHeader);
  static size_t lines(size_t n) noexcept { return (n + kCacheLineSize - 1) / kCacheLineSize * kCacheLineSize; }
  static size_t owners_room(size_t calls) noexcept { return lines(calls * sizeof(User)); }
  static size_t size_of(const SHMCallOptions &o) noexcept {
    return kOwners + owners_room(o.calls) +
           o.calls * (lines(sizeof(CallRequest) + o.max_request) + lines(sizeof(CallResponse) + o.max_response));
  }
  static std::unexpected<std::error_code> bad(std::errc e) { return std::unexpected(std::make_error_code(e)); }

  CallMemory(SHMSegment seg, const SHMCallOptions &o) noexcept
      : calls(o.calls), max_request(o.max_request), max_response(o.max_response), seg_(std::move(seg)),
        places_(kOwners + owners_room(o.calls)), request_room_(lines(sizeof(CallRequest) + o.max_request)),
        place_room_(request_room_ + lines(sizeof(CallResponse) + o.max_response)) {
    header = static_cast<CallHeader *>(seg_.base());
    // Map all pages now, and not when the first calls come.
    const auto page = static_cast<size_t>(::sysconf(_SC_PAGESIZE));
    for (size_t at = 0; at < size_of(o); at += page) (void)static_cast<const volatile char *>(seg_.base())[at];
  }
  [[nodiscard]] std::byte *base() const noexcept { return static_cast<std::byte *>(seg_.base()); }
  [[nodiscard]] std::byte *place(size_t i) const noexcept { return base() + places_ + i * place_room_; }

  SHMSegment seg_;
  size_t places_;
  size_t request_room_;
  size_t place_room_;
};

inline std::string call_fifo(std::string_view name, size_t place) { return fifo_path(name, "c" + std::to_string(place)); }

/// The error that a client gets, as a number that means the same in both processes.
inline int32_t call_error(std::error_code e) noexcept {
  if (e.value() > 0 && (e.category() == std::generic_category() || e.category() == std::system_category())) return e.value();
  return static_cast<int32_t>(std::errc::io_error);
}

template <typename T>
struct CallResult { // what a handler returns, without Task and Result
  using type = T;
  static constexpr bool is_task = false;
};
template <typename T>
struct CallResult<Task<T>> {
  using type = T;
  static constexpr bool is_task = true;
};

} // namespace detail

// ─── SHMServer ────────────────────────────────────────────────────────────────

/** @brief The one that answers. For one thread, except for `stop()`. */
class SHMServer : public Waitable {
public:
  /// How create() gives it.
  using Ptr = std::unique_ptr<SHMServer>;
  /// Its settings.
  using Options = SHMCallOptions;

  /**
   * @brief Become the server of that name.
   *
   * Fails with `address_in_use` if there is one that still runs. If one was killed, this goes on in the same memory:
   * clients stay connected, what had not been begun is done now, and what had been begun fails. But if its memory
   * does not have the size for these options, there is a new one, and clients have to open it again.
   *
   * @param name At most 30 characters on macOS, no '/'.
   */
  static Result<Ptr> create(std::string_view name, const Options &options = {}) {
    if (!detail::CallMemory::is_valid(options)) return std::unexpected(std::make_error_code(std::errc::invalid_argument));
    for (int i = 0;; ++i) {
      auto m = detail::CallMemory::open(name);
      if (!m && m.error() == std::errc::no_such_file_or_directory) m = detail::CallMemory::create(name, options);
      if (m) {
        Ptr s(new SHMServer(std::move(*m), name));
        if (!detail::become_user(s->memory_.header->server)) return std::unexpected(std::make_error_code(std::errc::address_in_use));
        s->is_server_ = true;
        if (auto r = s->requests_.open(detail::fifo_path(name, "q"), true); !r) return std::unexpected(r.error());
        s->take_over();
        const auto &has = s->memory_;
        if (has.calls == options.calls && has.max_request == options.max_request && has.max_response == options.max_response) return s;
        (void)SHMSegment::unlink(name); // `s` answers those that wait there
      } else if (m.error() != std::errc::file_exists && m.error() != std::errc::resource_unavailable_try_again &&
                 m.error() != std::errc::invalid_argument) {
        return std::unexpected(m.error());
      } else {
        ::usleep(500); // another process is making it
      }
      if (i == 200) return std::unexpected(std::make_error_code(std::errc::file_exists)); // half made, or something else
    }
  }
  /** @brief Remove the name. Those who have it open can go on. */
  static Result<void> unlink(std::string_view name) noexcept {
    try {
      if (const auto m = detail::CallMemory::open(name))
        for (size_t i = 0; i < m->calls; ++i) ::unlink(detail::call_fifo(name, i).c_str());
      ::unlink(detail::fifo_path(name, "q").c_str());
      return SHMSegment::unlink(name);
    } catch (const std::bad_alloc &) {
      return std::unexpected(std::make_error_code(std::errc::not_enough_memory));
    }
  }

  SHMServer(const SHMServer &) = delete;
  SHMServer &operator=(const SHMServer &) = delete;
  /** @brief Those who wait get `connection_refused`. */
  ~SHMServer() {
    if (!is_server_) return;
    detail::leave_user(memory_.header->server); // first: whoever asks after this sees that nobody is there
    for (size_t i = 0; i < memory_.calls; ++i) {
      const uint64_t s = memory_.request(i).state.load();
      if (stage(s) == Stage::Requested && memory_.change(i, s >> 3U, Stage::Requested, Stage::Running))
        finish({.place = i, .number = s >> 3U}, 0, static_cast<int32_t>(std::errc::connection_refused));
    }
  }

  /**
   * @brief Answer every call with what `f` returns, until `stop()`. `co_await` it.
   *
   * `f` gets the bytes of the request where they lie: as `std::string_view` or as `std::span<const std::byte>`. It
   * returns text, bytes, a value that can be copied byte by byte, or nothing. Or a `Result` of these, and the client
   * gets the error; or a `Task` of these, and the next calls are served while it waits. What it throws is
   * `io_error` for the client, and an answer that is too long is `message_size`.
   *
   * To write the answer where it will lie, `f` takes a second argument, `std::span<std::byte>`, and returns the size.
   *
   * The object must stay until all that `f` has begun has ended, which is when this returns.
   */
  template <typename F>
  Task<void> serve(F f) {
    if constexpr (is_handler<F, std::string_view>) return run<std::string_view>(std::make_shared<F>(std::move(f)));
    else return run<std::span<const std::byte>>(std::make_shared<F>(std::move(f)));
  }
  /**
   * @brief The same for requests that are a value: `serve<Order>([](const Order &o) { ... })`.
   *
   * One of another size is `bad_message` for the client, and `f` is not called.
   */
  template <detail::CallValue Req, typename F>
  Task<void> serve(F f) {
    return run<Req>(std::make_shared<F>(std::move(f)));
  }

private:
  template <typename Channel, typename Op>
  friend class detail::ShmWait;
  using Stage = detail::CallStage;

  struct Call {
    size_t place;
    uint64_t number;
  };
  struct Taking {
    std::optional<Call> result{};
    bool attempt(SHMServer &c) noexcept {
      if (c.stopped_.load()) return true;
      result = c.next();
      return result.has_value();
    }
    void announce(SHMServer &c) noexcept { c.memory_.header->server_waits.store(1); }
    void retract(SHMServer &c) noexcept { c.memory_.header->server_waits.store(0); }
    detail::WakeFifo &fifo(SHMServer &c) noexcept { return c.requests_; }
    std::optional<Call> take() noexcept { return result; }
  };

  template <typename F, typename Arg>
  static constexpr bool is_handler = std::is_invocable_v<F &, Arg> || std::is_invocable_v<F &, Arg, std::span<std::byte>>;
  static Stage stage(uint64_t state) noexcept { return static_cast<Stage>(state & 7U); }

  bool is_server_ = false; ///< Not if there was another.
  SHMServer(detail::CallMemory m, std::string_view name) : memory_(std::move(m)), name_(name), answers_(memory_.calls) {}

  /// What another server has left behind.
  void take_over() noexcept {
    for (size_t i = 0; i < memory_.calls; ++i) {
      const uint64_t s = memory_.request(i).state.load();
      if (stage(s) == Stage::Requested) mine_[i / 64] |= uint64_t{1} << (i % 64);
      if (stage(s) == Stage::Running || stage(s) == Stage::Abandoned)
        finish({.place = i, .number = s >> 3U}, 0, static_cast<int32_t>(std::errc::connection_reset));
    }
  }

  std::optional<Call> next() noexcept {
    for (;;) {
      // Those that were there when it looked last come first, so that nobody is left out.
      if (mine_[word_] == 0) {
        size_t looked = 0;
        do {
          if (++word_ * 64 >= memory_.calls) word_ = 0;
          auto &there = memory_.header->requested[word_];
          if (there.load() != 0) mine_[word_] |= there.exchange(0);
        } while (mine_[word_] == 0 && ++looked * 64 < memory_.calls);
        if (mine_[word_] == 0) return std::nullopt;
      }
      const size_t i = word_ * 64 + static_cast<size_t>(std::countr_zero(mine_[word_]));
      mine_[word_] &= mine_[word_] - 1;
      if (i >= memory_.calls) continue;
      const uint64_t s = memory_.request(i).state.load(std::memory_order_relaxed);
      // Not if the client has given up.
      if (stage(s) == Stage::Requested && memory_.change(i, s >> 3U, Stage::Requested, Stage::Running))
        return Call{.place = i, .number = s >> 3U};
    }
  }

  void finish(Call c, size_t size, int32_t error) noexcept {
    detail::CallResponse &r = memory_.response(c.place);
    r.size = static_cast<uint32_t>(size);
    r.error = error;
    r.done.store(c.number);
    if (!memory_.change(c.place, c.number, Stage::Running, Stage::Done)) // it may be in use again
      (void)memory_.change(c.place, c.number, Stage::Abandoned, Stage::Free);
    if (r.waits.load() != 0 && r.waits.exchange(0) != 0) wake(c.place);
  }
  void wake(size_t place) noexcept {
    try {
      auto &fifo = answers_[place];
      if (!fifo) {
        auto f = std::make_unique<detail::WakeFifo>();
        if (!f->open(detail::call_fifo(name_, place), false)) return; // it looks by itself after a while
        fifo = std::move(f);
      }
      fifo->wake();
    } catch (...) { // no memory: the same
    }
  }

  template <typename T>
  void answer(Call c, const T &value) noexcept {
    const auto bytes = detail::call_bytes(value);
    if (bytes.size() > memory_.max_response) return finish(c, 0, static_cast<int32_t>(std::errc::message_size));
    if (!bytes.empty()) std::memcpy(memory_.response_bytes(c.place), bytes.data(), bytes.size());
    finish(c, bytes.size(), 0);
  }
  template <typename T>
  void answer(Call c, const Result<T> &r) noexcept {
    if (!r) finish(c, 0, detail::call_error(r.error()));
    else if constexpr (std::is_void_v<T>) finish(c, 0, 0);
    else answer(c, *r);
  }
  /// For handlers that have written it themselves.
  void answer_in_place(Call c, size_t size) noexcept {
    if (size > memory_.max_response) finish(c, 0, static_cast<int32_t>(std::errc::message_size));
    else finish(c, size, 0);
  }
  void answer_in_place(Call c, const Result<size_t> &r) noexcept {
    if (!r) finish(c, 0, detail::call_error(r.error()));
    else answer_in_place(c, *r);
  }

  template <typename Arg, typename F>
  static constexpr bool in_place = !std::is_invocable_v<F &, const Arg &>;
  template <typename Arg, typename F>
  decltype(auto) invoke(F &f, const Arg &arg, [[maybe_unused]] Call c) {
    if constexpr (in_place<Arg, F>) return f(arg, std::span(memory_.response_bytes(c.place), memory_.max_response));
    else return f(arg);
  }
  template <typename Arg>
  using Held = std::conditional_t<detail::CallValue<Arg>, const Arg &, Arg>;
  template <typename Arg>
  [[nodiscard]] Held<Arg> argument(Call c, size_t size) const noexcept {
    const std::byte *at = memory_.request_bytes(c.place);
    if constexpr (detail::CallValue<Arg>) return *std::launder(reinterpret_cast<const Arg *>(at));
    else if constexpr (std::is_same_v<Arg, std::string_view>) return {reinterpret_cast<const char *>(at), size};
    else return {at, size};
  }

  template <typename Arg, typename F>
  Task<Result<void>> run_task(std::shared_ptr<F> f, Call c, size_t size) {
    using R = typename detail::CallResult<decltype(invoke<Arg>(*f, argument<Arg>(c, size), c))>::type;
    try {
      Held<Arg> arg = argument<Arg>(c, size);
      if constexpr (std::is_void_v<R>) {
        co_await invoke<Arg>(*f, arg, c);
        finish(c, 0, 0);
      } else if constexpr (in_place<Arg, F>) {
        answer_in_place(c, co_await invoke<Arg>(*f, arg, c));
      } else {
        answer(c, co_await invoke<Arg>(*f, arg, c));
      }
    } catch (...) {
      finish(c, 0, static_cast<int32_t>(std::errc::io_error));
    }
    co_return Result<void>{};
  }

  template <typename Arg, typename F>
  Task<void> run(std::shared_ptr<F> f) {
    static_assert(is_handler<F, const Arg &>, "the handler has to take the request, and maybe std::span<std::byte> for the answer");
    using Returned = decltype(invoke<Arg>(*f, std::declval<const Arg &>(), std::declval<Call>()));
    using R = typename detail::CallResult<Returned>::type;
    TaskGroup running;
    while (const std::optional<Call> c = co_await detail::ShmWait<SHMServer, Taking>(*this, Taking{})) {
      const size_t size = std::min<size_t>(memory_.request(c->place).size, memory_.max_request);
      if constexpr (detail::CallValue<Arg>) {
        if (size != sizeof(Arg)) {
          finish(*c, 0, static_cast<int32_t>(std::errc::bad_message));
          continue;
        }
      }
      if constexpr (detail::CallResult<Returned>::is_task) {
        try {
          running.spawn(run_task<Arg>(f, *c, size));
        } catch (const std::bad_alloc &) { // it has not begun, and the next one may
          finish(*c, 0, static_cast<int32_t>(std::errc::not_enough_memory));
        }
      } else {
        try {
          Held<Arg> arg = argument<Arg>(*c, size);
          if constexpr (std::is_void_v<R>) {
            invoke<Arg>(*f, arg, *c);
            finish(*c, 0, 0);
          } else if constexpr (in_place<Arg, F>) {
            answer_in_place(*c, invoke<Arg>(*f, arg, *c));
          } else {
            answer(*c, invoke<Arg>(*f, arg, *c));
          }
        } catch (...) {
          finish(*c, 0, static_cast<int32_t>(std::errc::io_error));
        }
      }
    }
    co_await running.wait(); // needs no memory
  }

  void look_for_ended() noexcept {} // a client that has ended waits for nothing

  detail::CallMemory memory_;
  std::string name_;
  std::array<uint64_t, detail::CallHeader::kWords> mine_{}; ///< Taken out of `requested`, but not begun.
  size_t word_ = 0;
  detail::WakeFifo requests_;
  std::vector<std::unique_ptr<detail::WakeFifo>> answers_; ///< Opened when a client sleeps for the first time.
};

// ─── SHMClient ────────────────────────────────────────────────────────────────

/** @brief One that asks. For one thread, except for `stop()`, but for any number of coroutines at the same time. */
class SHMClient : public Waitable {
public:
  /// How open() gives it.
  using Ptr = std::unique_ptr<SHMClient>;

  /** @brief An answer where it lies. It must be gone before the client is, and occupies one of the `calls` until then. */
  class Answer {
  public:
    Answer(Answer &&o) noexcept : from_(std::exchange(o.from_, nullptr)), place_(o.place_), bytes_(o.bytes_) {}
    Answer &operator=(Answer &&o) noexcept {
      Answer other(std::move(o));
      std::swap(from_, other.from_);
      std::swap(place_, other.place_);
      std::swap(bytes_, other.bytes_);
      return *this;
    }
    Answer(const Answer &) = delete;
    Answer &operator=(const Answer &) = delete;
    ~Answer() {
      if (from_ != nullptr) from_->give_back(place_);
    }
    /// The bytes. Valid until this is destroyed.
    [[nodiscard]] std::span<const std::byte> bytes() const noexcept { return bytes_; }
    /// The bytes as a text.
    [[nodiscard]] std::string_view text() const noexcept { return {reinterpret_cast<const char *>(bytes_.data()), bytes_.size()}; }
    /// How many bytes.
    [[nodiscard]] size_t size() const noexcept { return bytes_.size(); }

  private:
    friend class SHMClient;
    Answer(SHMClient *from, size_t place, std::span<const std::byte> bytes) noexcept : from_(from), place_(place), bytes_(bytes) {}
    SHMClient *from_;
    size_t place_;
    std::span<const std::byte> bytes_;
  };

  /** @brief `no_such_file_or_directory` if there has been no server yet. */
  static Result<Ptr> open(std::string_view name) {
    auto m = detail::CallMemory::open(name);
    if (!m) return std::unexpected(m.error());
    Ptr c(new SHMClient(std::move(*m), name));
    if (auto r = c->to_server_.open(detail::fifo_path(name, "q"), true); !r) return std::unexpected(r.error());
    return c;
  }
  SHMClient(const SHMClient &) = delete;
  SHMClient &operator=(const SHMClient &) = delete;
  ~SHMClient() {
    for (const Place &p : kept_) leave(p);
  }

  /** @brief The longest request there can be. */
  [[nodiscard]] size_t max_request() const noexcept { return memory_.max_request; }

private:
  template <typename Channel, typename Op>
  friend class detail::ShmWait;
  using Stage = detail::CallStage;

  struct Place {
    size_t index;
    uint64_t number; ///< Of the last call.
  };

  template <typename Req, typename Res>
  struct Calling {
    SHMClient *client;
    Req request;
    std::optional<Place> place{};
    std::error_code error{};
    bool is_done = false;
    size_t waits_at = 0; ///< Also when the place is no longer ours.

    Calling(SHMClient *c, Req r) noexcept : client(c), request(std::move(r)) {}
    Calling(Calling &&o) noexcept
        : client(o.client), request(std::move(o.request)), place(std::exchange(o.place, std::nullopt)), error(o.error), is_done(o.is_done),
          waits_at(o.waits_at) {}
    Calling &operator=(Calling &&) = delete;
    ~Calling() { // the coroutine was destroyed while it waited
      if (place) is_done ? client->keep(*place) : (void)client->give_up(*place);
    }

    bool attempt(SHMClient &c) noexcept {
      if (is_done || error) return true;
      if (!place) {
        const auto p = c.ask(detail::call_bytes(request));
        if (!p) {
          error = p.error();
          return true;
        }
        place = *p;
        waits_at = p->index;
      }
      is_done = c.memory_.response(place->index).done.load() == place->number;
      if (is_done) return true;
      const bool stopped = c.stopped_.load();
      if (!stopped && !c.server_is_gone_) return false;
      const bool begun = !c.give_up(*std::exchange(place, std::nullopt));
      error = std::make_error_code(stopped ? std::errc::operation_canceled : begun ? std::errc::connection_reset : std::errc::connection_refused);
      return true;
    }
    void announce(SHMClient &c) noexcept {
      if (place) c.memory_.response(place->index).waits.store(1);
    }
    void retract(SHMClient &c) noexcept {
      if (place) c.memory_.response(place->index).waits.store(0);
    }
    detail::WakeFifo &fifo(SHMClient &c) noexcept { return c.answer_fifo(waits_at); }

    Result<Res> take() noexcept {
      if (error) return std::unexpected(error);
      const Place p = *std::exchange(place, std::nullopt);
      SHMClient &c = *client;
      c.places_[p.index].number = p.number;
      const detail::CallResponse &r = c.memory_.response(p.index);
      const size_t size = std::min<size_t>(r.size, c.memory_.max_response);
      if (const int32_t e = r.error; e != 0) {
        c.keep(p);
        return std::unexpected(std::error_code(e, std::generic_category()));
      }
      const std::byte *at = c.memory_.response_bytes(p.index);
      if constexpr (std::is_same_v<Res, Answer>) {
        return Answer(&c, p.index, {at, size});
      } else if constexpr (std::is_void_v<Res>) {
        c.keep(p);
        return {};
      } else {
        std::array<std::byte, sizeof(Res)> copy; // NOLINT(cppcoreguidelines-pro-type-member-init)
        if (size == sizeof(Res)) std::memcpy(copy.data(), at, sizeof(Res));
        c.keep(p);
        if (size != sizeof(Res)) return std::unexpected(std::make_error_code(std::errc::bad_message));
        return std::bit_cast<Res>(copy);
      }
    }
  };
  /// Bytes stay where they are, a value is copied.
  template <typename Req>
  using Kept = std::conditional_t<detail::CallText<Req>, std::string_view,
                                  std::conditional_t<detail::CallBytes<Req>, std::span<const std::byte>, Req>>;

public:
  /**
   * @brief Ask. `co_await` it: `Result<Res>`.
   *
   * @tparam Res What the answer is: an `Answer` where it lies, a value that can be copied byte by byte, or void.
   * @param request Text, bytes, which must stay until then, or a value that can be copied byte by byte.
   *
   * Besides what the handler returns there can be these errors:
   * - `connection_refused`: there is no server. It has not been done.
   * - `connection_reset`: the server has ended while it worked on it. Noticed after a second at most.
   * - `resource_unavailable_try_again`: all `calls` are in use.
   * - `message_size`: the request or the answer is too long. `bad_message`: a value of another size.
   *
   * If the coroutine is destroyed, also by `with_timeout()`, a call that has not begun is taken back, and otherwise
   * its answer is thrown away.
   */
  template <typename Res = Answer, typename Req>
    requires(detail::CallText<Req> || detail::CallBytes<Req> || detail::CallValue<Req>) &&
            (std::is_void_v<Res> || std::is_same_v<Res, Answer> || detail::CallValue<Res>)
  auto call(const Req &request) noexcept {
    using Op = Calling<Kept<Req>, Res>;
    return detail::ShmWait<SHMClient, Op>(*this, Op(this, Kept<Req>(request)));
  }

private:
  struct Known {
    uint64_t number = 0;
    std::unique_ptr<detail::WakeFifo> fifo; ///< Made when it sleeps there for the first time.
  };
  static constexpr size_t kKeep = 8;

  SHMClient(detail::CallMemory m, std::string_view name) : memory_(std::move(m)), name_(name), places_(memory_.calls) {
    kept_.reserve(memory_.calls);
  }

  Result<Place> ask(std::span<const std::byte> bytes) noexcept {
    if (bytes.size() > memory_.max_request) return std::unexpected(std::make_error_code(std::errc::message_size));
    detail::CallHeader &h = *memory_.header;
    if (server_is_gone_) { // is there another one?
      look_at_ = {};
      look_for_ended();
    }
    if (server_is_gone_ || h.server.who.load(std::memory_order_relaxed) == 0)
      return std::unexpected(std::make_error_code(std::errc::connection_refused));
    std::optional<Place> p;
    if (!kept_.empty()) {
      p = kept_.back();
      kept_.pop_back();
    } else if (p = find_place(); !p) {
      return std::unexpected(std::make_error_code(std::errc::resource_unavailable_try_again));
    }
    ++p->number;
    detail::CallRequest &r = memory_.request(p->index);
    r.size = static_cast<uint32_t>(bytes.size());
    if (!bytes.empty()) std::memcpy(memory_.request_bytes(p->index), bytes.data(), bytes.size());
    r.state.store(detail::CallMemory::state(p->number, Stage::Requested), std::memory_order_release);
    h.requested[p->index / 64].fetch_or(uint64_t{1} << (p->index % 64));
    if (h.server_waits.load() != 0 && h.server_waits.exchange(0) != 0) to_server_.wake();
    if (h.server.who.load() == 0) server_is_gone_ = true; // it may have looked through all just before
    return *p;
  }

  /// One that nobody has, or whose client has ended.
  std::optional<Place> find_place() noexcept {
    for (size_t n = 0; n < memory_.calls; ++n) {
      const size_t i = first_look_ = (first_look_ + 1) % memory_.calls;
      if (!detail::become_user(memory_.owner(i))) continue;
      const uint64_t s = memory_.request(i).state.load();
      const uint64_t number = s >> 3U;
      const auto stage = static_cast<Stage>(s & 7U);
      if (stage == Stage::Free || stage == Stage::Done || memory_.change(i, number, Stage::Requested, Stage::Free))
        return Place{.index = i, .number = number};
      (void)memory_.change(i, number, Stage::Running, Stage::Abandoned); // the server makes it free
      detail::leave_user(memory_.owner(i));
    }
    return std::nullopt;
  }

  /// @returns Whether it had not begun.
  bool give_up(Place p) noexcept {
    const bool taken_back = memory_.change(p.index, p.number, Stage::Requested, Stage::Free);
    if (!taken_back && memory_.change(p.index, p.number, Stage::Running, Stage::Abandoned)) detail::leave_user(memory_.owner(p.index));
    else keep(p);
    return taken_back;
  }
  void give_back(size_t place) noexcept { keep({.index = place, .number = places_[place].number}); }
  void keep(Place p) noexcept {
    if (kept_.size() < kKeep) kept_.push_back(p);
    else leave(p);
  }
  void leave(Place p) noexcept {
    // The server may be on its way from telling us to changing this.
    (void)memory_.change(p.index, p.number, Stage::Running, Stage::Done);
    detail::leave_user(memory_.owner(p.index));
  }

  detail::WakeFifo &answer_fifo(size_t place) noexcept {
    try {
      auto &fifo = places_[place].fifo;
      if (!fifo) {
        auto f = std::make_unique<detail::WakeFifo>();
        if (!f->open(detail::call_fifo(name_, place), true)) return none_;
        fifo = std::move(f);
      }
      return *fifo;
    } catch (...) {
      return none_; // looks again and again instead
    }
  }

  void look_for_ended() noexcept {
    // The server is asked after once in a while, because that takes long.
    const auto now = std::chrono::steady_clock::now();
    if (memory_.header->server.who.load() != 0 && now < look_at_) return;
    look_at_ = now + std::chrono::milliseconds(500);
    server_is_gone_ = memory_.header->server.who.load() == 0 || detail::user_has_ended(memory_.header->server);
  }

  detail::CallMemory memory_;
  std::string name_;
  detail::WakeFifo to_server_;
  detail::WakeFifo none_;
  std::vector<Known> places_;
  std::vector<Place> kept_; ///< Ours, and not in use.
  size_t first_look_ = 0;
  bool server_is_gone_ = false;
  std::chrono::steady_clock::time_point look_at_{};
};

} // namespace qbuem::shm

/** @} */
