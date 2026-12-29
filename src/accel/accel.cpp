#include "backends.hpp"

#include <qbuem/core/reactor.hpp>

#include <algorithm>
#include <atomic>
#include <coroutine>
#include <cstdlib>
#include <mutex>
#include <new>
#include <thread>
#include <unistd.h>
#include <utility>

namespace qbuem::accel {
namespace detail {

/// Of a job, for all its runs, so that a run allocates nothing here.
struct RunState {
  // One word, so that the end of a run is one step: who sees the result can begin the next run.
  enum : uint32_t {
    Over = 1,    ///< The device does not use the memory.
    Awaited = 2, ///< `waiter` is there, and has not been told.
    User = 4,    ///< Somebody wants the result.
    Bits = 7,
    Run = 8, ///< The rest is the number of the run. What comes late from one before does nothing.
  };
  std::atomic<uint32_t> word{Over};
  std::error_code error;
  // Written before `Awaited` is set, read after that and before `Over`.
  std::coroutine_handle<> waiter;
  decltype(std::declval<Reactor &>().link()) reactor;
  /// To resume it when there is no memory to post that.
  struct Wake : Reactor::Soon {
    explicit Wake(RunState *s) noexcept;
    RunState *state;
    std::atomic<uint32_t> run{0}; ///< Plus one. 0: it is free.
    std::coroutine_handle<> waiter;
    std::shared_ptr<RunState> keep;
  } wake{this};

  [[nodiscard]] bool over() const noexcept { return (word.load(std::memory_order_acquire) & Over) != 0; }
};

namespace {

/// The bit User.
class Hold {
public:
  explicit Hold(std::shared_ptr<RunState> s) noexcept : state(std::move(s)) {}
  Hold(Hold &&) noexcept = default;
  Hold(const Hold &) = delete;
  Hold &operator=(const Hold &) = delete;
  Hold &operator=(Hold &&) = delete;
  ~Hold() { drop(); }
  void drop() noexcept {
    if (const auto s = std::exchange(state, nullptr)) s->word.fetch_and(~uint32_t{RunState::User}, std::memory_order_acq_rel);
  }
  std::shared_ptr<RunState> state;
};

struct Wait {
  Hold &mine;

  ~Wait() {
    // Destroyed while it waits: nobody is to be told, and the job is free as soon as the device is done.
    if (mine.state) mine.state->word.fetch_and(~uint32_t{RunState::Awaited}, std::memory_order_acq_rel);
  }
  [[nodiscard]] bool await_ready() const noexcept { return mine.state->over(); }
  [[nodiscard]] bool await_suspend(std::coroutine_handle<> h) const {
    RunState &s = *mine.state;
    s.waiter = h;
    s.reactor = Reactor::current() != nullptr ? Reactor::current()->link() : nullptr;
    uint32_t now = s.word.load(std::memory_order_acquire);
    while ((now & RunState::Over) == 0)
      if (s.word.compare_exchange_weak(now, now | RunState::Awaited, std::memory_order_acq_rel)) return true;
    return false;
  }
  [[nodiscard]] std::error_code await_resume() const noexcept {
    const auto error = mine.state->error;
    mine.drop();
    return error;
  }
};

/// Tells the one who waits for this run, if it still does. In its thread, so it cannot go away meanwhile.
void tell(RunState &s, uint32_t run, std::coroutine_handle<> waiter) {
  uint32_t now = s.word.load(std::memory_order_acquire);
  do {
    if (now / RunState::Run != run || (now & RunState::Awaited) == 0) return;
  } while (!s.word.compare_exchange_weak(now, now & ~uint32_t{RunState::Awaited}, std::memory_order_acq_rel));
  waiter.resume();
}

} // namespace
RunState::Wake::Wake(RunState *s) noexcept : state(s) {
  this->run_ = [](Reactor::Soon *soon) {
    Wake &me = *static_cast<Wake *>(soon);
    const auto s = std::move(me.keep);
    const auto w = me.waiter;
    tell(*s, me.run.exchange(0, std::memory_order_acq_rel) - 1, w);
  };
}
namespace {
/// False if the reactor is gone.
bool post(const std::shared_ptr<RunState> &s, Reactor::Link &reactor, uint32_t run, std::coroutine_handle<> waiter) noexcept {
  while (true) {
    try {
      return reactor.post([s, run, waiter] { tell(*s, run, waiter); });
    } catch (const std::bad_alloc &) {
      uint32_t none = 0;
      if (s->wake.run.compare_exchange_strong(none, run + 1, std::memory_order_acq_rel)) {
        s->wake.waiter = waiter;
        s->wake.keep = s;
        if (reactor.run_soon(&s->wake)) return true;
        s->wake.keep.reset();
        s->wake.run.store(0, std::memory_order_release);
        return false;
      }
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1)); // it is still on its way for a run that was given up
  }
}

Result<void> result_of(std::error_code error) {
  if (error) return std::unexpected(error);
  return {};
}
Task<Result<void>> result(Hold mine) { co_return result_of(co_await Wait{mine}); }

} // namespace
} // namespace detail

using detail::RunState;

void Done::operator()(std::error_code error) const noexcept {
  const std::shared_ptr<RunState> s = state_; // the job may go away as soon as it is over
  s->error = error;
  std::coroutine_handle<> waiter;
  decltype(s->reactor) reactor;
  uint32_t now = s->word.load(std::memory_order_acquire);
  do {
    if ((now & RunState::Awaited) != 0 && !waiter) { // afterwards they may be those of the next run
      waiter = s->waiter;
      reactor = std::move(s->reactor);
    }
  } while (!s->word.compare_exchange_weak(now, now | RunState::Over, std::memory_order_acq_rel));
  s->word.notify_all();
  if ((now & RunState::Awaited) == 0) return;

  const uint32_t run = now / RunState::Run;
  if (reactor) (void)detail::post(s, *reactor, run, waiter);
  else detail::tell(*s, run, waiter);
}

// ─── Job ──────────────────────────────────────────────────────────────────────

Job::Job(std::shared_ptr<const void> keep, std::unique_ptr<Work> work)
    : keep_(std::move(keep)), work_(std::move(work)), state_(std::make_shared<RunState>()) {}
Job &Job::operator=(Job &&other) noexcept {
  if (this != &other) {
    wait();
    work_ = std::move(other.work_);
    keep_ = std::move(other.keep_);
    state_ = std::move(other.state_);
  }
  return *this;
}
Job::~Job() {
  wait();
  work_.reset(); // before the model
}
void Job::wait() const noexcept {
  if (!state_) return;
  for (uint32_t now = state_->word.load(std::memory_order_acquire); (now & RunState::Over) == 0; now = state_->word.load(std::memory_order_acquire))
    state_->word.wait(now, std::memory_order_acquire);
}
bool Job::busy() const noexcept { return (state_->word.load(std::memory_order_acquire) & RunState::Bits) != RunState::Over; }

bool Job::begin() {
  uint32_t now = state_->word.load(std::memory_order_acquire);
  do {
    if ((now & RunState::Bits) != RunState::Over) return false;
  } while (!state_->word.compare_exchange_weak(now, (now | RunState::Bits) + 1 + RunState::User, std::memory_order_acq_rel));
  work_->start(Done(state_));
  return true;
}
Step<Result<void>> Job::run() {
  if (!begin()) return Result<void>(std::unexpected(std::make_error_code(std::errc::device_or_resource_busy)));
  detail::Hold mine(state_);
  if (state_->over()) return detail::result_of(state_->error);
  return detail::result(std::move(mine));
}
Result<void> Job::run_blocking() {
  if (!begin()) return std::unexpected(std::make_error_code(std::errc::device_or_resource_busy));
  const detail::Hold mine(state_);
  wait();
  return detail::result_of(state_->error);
}

// ─── Model, Device ────────────────────────────────────────────────────────────

Result<Job> Model::bind(std::span<const std::span<std::byte>> inputs, std::span<const std::span<std::byte>> outputs) {
  const auto fits = [](std::span<const std::span<std::byte>> given, const std::vector<Tensor> &wanted) {
    return std::ranges::equal(given, wanted, [](std::span<std::byte> g, const Tensor &t) {
      return g.size() == t.bytes() && reinterpret_cast<std::uintptr_t>(g.data()) % size_of(t.type) == 0;
    });
  };
  if (!fits(inputs, inputs_) || !fits(outputs, outputs_)) return std::unexpected(std::make_error_code(std::errc::invalid_argument));
  auto work = make_work(inputs, outputs);
  if (!work) return std::unexpected(work.error());
  return Job(shared_from_this(), std::move(*work));
}


std::string_view name_of(Kind kind) noexcept {
  switch (kind) {
  case Kind::Cpu: return "CPU";
  case Kind::Gpu: return "GPU";
  case Kind::Npu: return "NPU";
  }
  return "?";
}

bool Network::valid() const noexcept {
  std::size_t in = inputs;
  for (const Layer &l : layers) {
    if (in == 0 || l.outputs == 0 || l.weights.size() / in != l.outputs || l.weights.size() % in != 0) return false;
    if (!l.bias.empty() && l.bias.size() != l.outputs) return false;
    in = l.outputs;
  }
  return !layers.empty();
}

std::size_t Network::bytes() const noexcept {
  std::size_t n = 0;
  for (const Layer &l : layers) n += (l.weights.size() + l.bias.size()) * sizeof(float);
  return n;
}

std::size_t size_of(Type type) noexcept {
  switch (type) {
  case Type::Uint8: return 1;
  case Type::Float16: return 2;
  case Type::Float32:
  case Type::Int32: return 4;
  case Type::Int64: return 8;
  }
  return 1;
}
std::size_t Tensor::bytes() const noexcept {
  std::size_t n = size_of(type);
  for (const std::size_t s : shape) n *= s;
  return n;
}

std::size_t page_size() noexcept {
  static const auto size = static_cast<std::size_t>(::sysconf(_SC_PAGESIZE));
  return size;
}
Pages::Pages(std::size_t bytes) : size_((std::max<std::size_t>(bytes, 1) + page_size() - 1) / page_size() * page_size()) {
  data_.reset(static_cast<std::byte *>(std::aligned_alloc(page_size(), size_)));
  if (!data_) throw std::bad_alloc();
  std::ranges::fill(this->bytes(), std::byte{});
}
void Pages::Free::operator()(std::byte *p) const noexcept { std::free(p); } // NOLINT(cppcoreguidelines-no-malloc)

// ─── Which there are ──────────────────────────────────────────────────────────

namespace {
struct Backends {
  std::mutex mutex;
  std::vector<Backend> added;
  std::vector<std::pair<std::string, Loader>> loaders;
};
Backends &backends() {
  static Backends b;
  return b;
}
} // namespace

void add_backend(Backend backend) {
  const std::scoped_lock lock(backends().mutex);
  backends().added.push_back(std::move(backend));
}
void add_loader(std::string ending, Loader loader) {
  const std::scoped_lock lock(backends().mutex);
  backends().loaders.insert(backends().loaders.begin(), {std::move(ending), std::move(loader)});
}
Result<std::shared_ptr<Model>> Device::load_file(const std::string &path, const FileOptions &options) {
  Loader loader;
  {
    const std::scoped_lock lock(backends().mutex);
    for (const auto &[ending, l] : backends().loaders)
      if (!loader && path.ends_with(ending)) loader = l;
  }
  return loader ? loader(kind(), path, options) : read_file(path, options);
}
Result<std::shared_ptr<Model>> Device::read_file(const std::string & /*path*/, const FileOptions &options) {
  if (options.why != nullptr) *options.why = "nothing here reads such files; add_loader() can";
  return std::unexpected(std::make_error_code(std::errc::not_supported));
}
std::vector<std::shared_ptr<Device>> devices() {
  std::vector<Backend> added;
  {
    const std::scoped_lock lock(backends().mutex);
    added = backends().added;
  }
  std::vector<std::shared_ptr<Device>> all;
  for (const Backend &b : added) std::ranges::move(b(), std::back_inserter(all));
#ifdef __APPLE__
  all.push_back(detail::metal_device());
  all.push_back(detail::neural_engine());
#endif
  all.push_back(detail::cpu_device());
  std::erase(all, nullptr);
  return all;
}
std::shared_ptr<Device> find(Kind kind) {
  for (auto &d : devices())
    if (d->kind() == kind) return d;
  return nullptr;
}

namespace {
std::vector<Measured> compare(std::span<const std::shared_ptr<Device>> devices, std::chrono::nanoseconds pause, int runs,
                              const std::function<Result<std::shared_ptr<Model>>(Device &)> &load) {
  std::vector<Measured> all;
  for (const auto &d : devices) {
    const auto model = load(*d);
    if (!model) continue;
    std::vector<Pages> pages;
    const auto memory = [&](const std::vector<Tensor> &tensors) {
      std::vector<std::span<std::byte>> spans;
      spans.reserve(tensors.size());
      for (const Tensor &t : tensors) spans.push_back(pages.emplace_back(t.bytes()).bytes().first(t.bytes()));
      return spans;
    };
    const auto in = memory((*model)->inputs());
    const auto out = memory((*model)->outputs());
    auto job = (*model)->bind(in, out);
    if (!job || !job->run_blocking()) continue; // the first run is much slower
    std::vector<std::chrono::nanoseconds> times;
    bool ok = true;
    for (int i = 0; i < std::max(runs, 1) && ok; ++i) {
      std::this_thread::sleep_for(pause);
      const auto begin = std::chrono::steady_clock::now();
      ok = job->run_blocking().has_value();
      times.push_back(std::chrono::steady_clock::now() - begin);
    }
    if (!ok) continue;
    std::ranges::sort(times);
    all.push_back({.device = d, .model = *model, .typical = times[times.size() / 2]});
  }
  std::ranges::stable_sort(all, {}, &Measured::typical);
  return all;
}
} // namespace

std::vector<Measured> measure(const Network &network, std::span<const std::shared_ptr<Device>> devices, std::chrono::nanoseconds pause, int runs) {
  return compare(devices, pause, runs, [&](Device &d) { return d.load(network); });
}
std::vector<Measured> measure(const std::string &path, std::span<const std::shared_ptr<Device>> devices, std::chrono::nanoseconds pause, int runs, const FileOptions &options) {
  return compare(devices, pause, runs, [&](Device &d) { return d.load_file(path, options); });
}

} // namespace qbuem::accel
