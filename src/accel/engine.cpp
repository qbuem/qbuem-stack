#include <qbuem/accel/engine.hpp>

#include <qbuem/core/awaiters.hpp>
#include <qbuem/core/cancel.hpp>
#include <qbuem/core/reactor.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <coroutine>
#include <cstring>
#include <system_error>
#include <thread>
#include <utility>

namespace qbuem::accel {
namespace {

using Clock = std::chrono::steady_clock;

std::unexpected<std::error_code> failed(std::errc e) { return std::unexpected(std::make_error_code(e)); }

/// Memory for the tensors, each at a page of its own.
struct Memory {
  std::vector<Pages> pages;
  std::vector<std::span<std::byte>> spans;

  explicit Memory(const std::vector<Tensor> &tensors) {
    for (const Tensor &t : tensors) {
      pages.emplace_back(t.bytes());
      spans.push_back(pages.back().bytes().first(t.bytes()));
    }
  }
  /// That somebody else has made.
  explicit Memory(std::span<std::byte> one) : spans{one} {}

  static std::size_t bytes_for(const std::vector<Tensor> &tensors) {
    std::size_t n = 0;
    for (const Tensor &t : tensors) n += (std::max<std::size_t>(t.bytes(), 1) + page_size() - 1) / page_size() * page_size();
    return n;
  }
};

bool same_sizes(const std::vector<Tensor> &a, const std::vector<Tensor> &b) {
  return std::ranges::equal(a, b, [](const Tensor &x, const Tensor &y) { return x.type == y.type && x.bytes() == y.bytes(); });
}

/// The largest difference between numbers of the same place, or infinity where there is something that is no number.
float difference(const std::vector<Tensor> &tensors, const std::vector<std::span<std::byte>> &a, const std::vector<std::span<std::byte>> &b) {
  float most = 0;
  const auto look = [&]<typename T>(std::size_t i, T /*type*/, auto to_float) {
    for (std::size_t at = 0; at + sizeof(T) <= a[i].size(); at += sizeof(T)) {
      T x;
      T y;
      std::memcpy(&x, a[i].data() + at, sizeof(T));
      std::memcpy(&y, b[i].data() + at, sizeof(T));
      const float d = std::abs(to_float(x) - to_float(y));
      most = std::isfinite(d) ? std::max(most, d) : std::numeric_limits<float>::infinity();
    }
  };
  const auto half = [](uint16_t h) {
    const int exponent = h >> 10U & 0x1FU;
    const auto fraction = static_cast<float>(h & 0x3FFU);
    if (exponent == 31) return std::numeric_limits<float>::quiet_NaN();
    const float value = exponent == 0 ? std::ldexp(fraction, -24) : std::ldexp(fraction + 1024, exponent - 25);
    return (h & 0x8000U) != 0 ? -value : value;
  };
  for (std::size_t i = 0; i < tensors.size(); ++i) {
    if (tensors[i].type == Type::Float16) look(i, uint16_t{}, half);
    else if (tensors[i].type == Type::Int32) look(i, int32_t{}, [](int32_t v) { return static_cast<float>(v); });
    else if (tensors[i].type == Type::Int64) look(i, int64_t{}, [](int64_t v) { return static_cast<float>(v); });
    else if (tensors[i].type == Type::Uint8) look(i, uint8_t{}, [](uint8_t v) { return static_cast<float>(v); });
    else look(i, float{}, [](float v) { return v; });
  }
  return most;
}

std::chrono::nanoseconds median(std::vector<std::chrono::nanoseconds> v) {
  if (v.empty()) return {};
  std::ranges::nth_element(v, v.begin() + static_cast<std::ptrdiff_t>(v.size() / 2));
  return v[v.size() / 2];
}

} // namespace

bool Budget::take(std::size_t bytes) noexcept {
  std::size_t used = used_.load(std::memory_order_relaxed);
  do {
    if (bytes > limit_ || used > limit_ - bytes) return false;
  } while (!used_.compare_exchange_weak(used, used + bytes, std::memory_order_relaxed));
  return true;
}

// ─── Slots ────────────────────────────────────────────────────────────────────
//
// inject() replaces `job` while others use the slot, and has to know when nobody uses the old one any more. Who takes the
// slot says in `user` which job it has, and looks once more whether that is still the one. So either inject() sees
// the old job in `user` and waits, or the other one sees the new job. Nobody but inject() ever waits.

namespace detail {
struct alignas(64) Slot {
  Slot(Memory i, Memory o) : in(std::move(i)), out(std::move(o)) {}

  std::atomic<Job *> job{nullptr};
  std::atomic<Job *> user{nullptr}; ///< Null: free.
  std::atomic<bool> late{false};    ///< Given back, but the device still works with its memory.
  Memory in;
  Memory out;
};
} // namespace detail

using detail::Slot;

/// Somebody who has it. False if it is not free.
bool Engine::lease(Slot &slot) noexcept {
  Job *job = slot.job.load();
  Job *nobody = nullptr;
  if (!slot.user.compare_exchange_strong(nobody, job)) {
    if (!slot.late.load(std::memory_order_relaxed) || !slot.late.exchange(false)) return false;
    if (nobody == nullptr || slot.user.load()->busy()) { // now it is ours, to look
      slot.late.store(true);
      return false;
    }
    job = slot.job.load();
    slot.user.store(job);
  }
  while (true) {
    Job *const now = slot.job.load();
    if (now == job) return true;
    job = now;
    slot.user.store(job);
  }
}
void Engine::release(Slot &slot) noexcept {
  if (slot.user.load(std::memory_order_relaxed)->busy()) slot.late.store(true);
  else slot.user.store(nullptr);
}

/// Free it if it was given back late and the device is done by now. Who comes next does that as well, but somebody may ask before.
void Engine::reclaim(Slot &slot) noexcept {
  if (!slot.late.load(std::memory_order_relaxed) || !slot.late.exchange(false)) return;
  if (slot.user.load()->busy()) slot.late.store(true); // now it was ours, to look
  else slot.user.store(nullptr);
}

// ─── Engine ───────────────────────────────────────────────────────────────────

struct Engine::Sample {
  Sample(const std::vector<Tensor> &i, const std::vector<Tensor> &o) : in(i), out(o) {}
  Memory in;
  Memory out;
};

Engine::Engine(EngineOptions options, std::size_t contexts) : options_(std::move(options)) { slots_.reserve(contexts); }

Result<std::shared_ptr<Engine>> Engine::make(std::shared_ptr<Model> model, EngineOptions options) {
  const std::size_t n = options.contexts;
  if (!model || n == 0 || n > 64 || options.deadline.count() < 0) return failed(std::errc::invalid_argument);
  const bool own_inputs = options.inputs.empty();
  if (!own_inputs && (options.inputs.size() != n || model->inputs().size() != 1)) return failed(std::errc::invalid_argument);

  const std::size_t context_bytes = n * (Memory::bytes_for(model->outputs()) + (own_inputs ? Memory::bytes_for(model->inputs()) : 0));
  const std::size_t bytes = context_bytes + model->memory();
  if (options.budget && !options.budget->take(bytes)) return failed(std::errc::not_enough_memory);

  const auto budget = options.budget;
  std::shared_ptr<Engine> e;
  try {
    e.reset(new Engine(std::move(options), n)); // gives the memory back if something fails later
  } catch (...) {
    if (budget) budget->give_back(bytes);
    throw;
  }
  e->context_bytes_ = context_bytes;
  e->model_bytes_ = model->memory();
  for (std::size_t i = 0; i < n; ++i)
    e->slots_.push_back(std::make_unique<Slot>(own_inputs ? Memory(model->inputs()) : Memory(e->options_.inputs[i]), Memory(model->outputs())));
  if (auto r = e->try_out(*model); !r) return std::unexpected(r.error());
  auto jobs = e->jobs_for(*model);
  if (!jobs) return std::unexpected(jobs.error());
  for (std::size_t i = 0; i < n; ++i) e->slots_[i]->job = (*jobs)[i].release();
  e->model_ = std::move(model);
  return e;
}

Engine::~Engine() {
  for (const auto &s : slots_) delete s->job.load(); // waits for the device. NOLINT(cppcoreguidelines-owning-memory)
  model_.reset();
  if (options_.budget) options_.budget->give_back(context_bytes_ + model_bytes_);
}

/// With memory of its own. The first runs take much longer than the later ones, and should be over before it counts.
Result<void> Engine::try_out(Model &model) const {
  const Memory in(model.inputs());
  const Memory out(model.outputs());
  auto job = model.bind(in.spans, out.spans);
  if (!job) return std::unexpected(job.error());
  for (int i = 0; i < 3; ++i)
    if (auto r = job->run_blocking(); !r) return r;
  return {};
}

Result<std::vector<std::unique_ptr<Job>>> Engine::jobs_for(Model &model) const {
  std::vector<std::unique_ptr<Job>> jobs;
  for (const auto &s : slots_) {
    auto job = model.bind(s->in.spans, s->out.spans);
    if (!job) return std::unexpected(job.error());
    jobs.push_back(std::make_unique<Job>(std::move(*job)));
  }
  return jobs;
}

std::optional<Context> Engine::try_acquire() noexcept {
  const std::size_t first = next_.fetch_add(1, std::memory_order_relaxed);
  for (std::size_t i = 0; i < slots_.size(); ++i) {
    const std::size_t at = (first + i) % slots_.size();
    if (lease(*slots_[at])) return Context(shared_from_this(), at);
  }
  refused_.fetch_add(1, std::memory_order_relaxed);
  return std::nullopt;
}
std::optional<Context> Engine::try_acquire(std::size_t index) noexcept {
  if (index < slots_.size() && lease(*slots_[index])) return Context(shared_from_this(), index);
  refused_.fetch_add(1, std::memory_order_relaxed);
  return std::nullopt;
}

Result<void> Engine::inject(std::shared_ptr<Model> model) {
  if (!model) return failed(std::errc::invalid_argument);
  const std::scoped_lock one(changing_);
  const auto old = this->model();
  if (!same_sizes(model->inputs(), old->inputs()) || !same_sizes(model->outputs(), old->outputs())) return failed(std::errc::invalid_argument);
  const std::size_t bytes = model->memory();
  if (options_.budget && !options_.budget->take(bytes)) return failed(std::errc::not_enough_memory);
  std::vector<std::unique_ptr<Job>> before;
  auto jobs = [&]() -> Result<std::vector<std::unique_ptr<Job>>> {
    try {
      before.reserve(slots_.size());
      if (auto r = try_out(*model); !r) return std::unexpected(r.error());
      return jobs_for(*model);
    } catch (const std::bad_alloc &) {
      return failed(std::errc::not_enough_memory);
    }
  }();
  if (!jobs) {
    if (options_.budget) options_.budget->give_back(bytes);
    return std::unexpected(jobs.error());
  }

  // From here on nothing can fail.
  for (std::size_t i = 0; i < slots_.size(); ++i) before.emplace_back(slots_[i]->job.exchange((*jobs)[i].release()));
  std::size_t old_bytes = 0;
  {
    const std::scoped_lock lock(model_mutex_);
    model_ = std::move(model);
    old_bytes = std::exchange(model_bytes_, bytes);
  }
  injected_.fetch_add(1, std::memory_order_relaxed);
  for (std::size_t i = 0; i < slots_.size(); ++i) {
    Slot &s = *slots_[i];
    while (s.user.load() == before[i].get()) {
      reclaim(s); // after a deadline nobody may come for it any more
      std::this_thread::sleep_for(std::chrono::microseconds(100));
    }
  }
  before.clear();
  if (options_.budget) options_.budget->give_back(old_bytes);
  return {};
}

std::shared_ptr<Model> Engine::model() const {
  const std::scoped_lock lock(model_mutex_);
  return model_;
}

// ─── Competition ──────────────────────────────────────────────────────────────

void Engine::sample(const Slot &slot) noexcept {
  if (wanted_.load(std::memory_order_relaxed) == nullptr) return;
  Sample *const s = wanted_.exchange(nullptr, std::memory_order_acquire);
  if (s == nullptr) return;
  for (std::size_t i = 0; i < s->in.spans.size(); ++i) std::ranges::copy(slot.in.spans[i], s->in.spans[i].begin());
  for (std::size_t i = 0; i < s->out.spans.size(); ++i) std::ranges::copy(slot.out.spans[i], s->out.spans[i].begin());
  filled_.store(s, std::memory_order_release);
}

Result<Verdict> Engine::compete(const std::shared_ptr<Model> &challenger, const CompeteOptions &options) {
  const std::unique_lock one(competing_, std::try_to_lock);
  if (!one) return failed(std::errc::device_or_resource_busy);
  const auto champion = model();
  if (!challenger || !same_sizes(challenger->inputs(), champion->inputs()) || !same_sizes(challenger->outputs(), champion->outputs()))
    return failed(std::errc::invalid_argument);
  struct Share {
    Budget *budget;
    std::size_t bytes;
    ~Share() {
      if (budget != nullptr) budget->give_back(bytes);
    }
  };
  // The new model, and memory for one input and three outputs.
  const std::size_t bytes = challenger->memory() + Memory::bytes_for(champion->inputs()) + 3 * Memory::bytes_for(champion->outputs());
  if (options_.budget && !options_.budget->take(bytes)) return failed(std::errc::not_enough_memory);
  const Share share{options_.budget.get(), bytes};
  if (auto r = try_out(*challenger); !r) return std::unexpected(r.error());

  Sample sample(champion->inputs(), champion->outputs());
  const Memory out(champion->outputs());
  const Memory again(champion->outputs());
  auto job = challenger->bind(sample.in.spans, out.spans);
  if (!job) return std::unexpected(job.error());
  auto rival = champion->bind(sample.in.spans, again.spans);
  if (!rival) return std::unexpected(rival.error());

  Verdict v;
  std::vector<std::chrono::nanoseconds> theirs;
  std::vector<std::chrono::nanoseconds> ours;
  const auto until = qbuem::detail::later(Clock::now(), options.patience);
  std::optional<std::error_code> error;
  while (v.runs < options.runs && !error) {
    wanted_.store(&sample, std::memory_order_release);
    while (filled_.load(std::memory_order_acquire) == nullptr) {
      if (Clock::now() >= until) break;
      std::this_thread::sleep_for(std::chrono::microseconds(100));
    }
    if (filled_.load(std::memory_order_acquire) == nullptr) {
      if (wanted_.exchange(nullptr, std::memory_order_acquire) != nullptr) break; // nobody has it
      while (filled_.load(std::memory_order_acquire) == nullptr) std::this_thread::yield(); // somebody is just writing
    }
    filled_.store(nullptr, std::memory_order_relaxed);
    // Both here, under the same conditions, and in turn first: the second one finds the device awake.
    const auto time = [&](Job &j, std::vector<std::chrono::nanoseconds> &to) {
      const auto begin = Clock::now();
      if (auto r = j.run_blocking(); !r) error = r.error();
      to.push_back(Clock::now() - begin);
    };
    if (v.runs % 2 == 0) time(*rival, theirs);
    time(*job, ours);
    if (v.runs % 2 != 0) time(*rival, theirs);
    if (error) break;
    v.largest_difference = std::max(v.largest_difference, difference(champion->outputs(), sample.out.spans, out.spans));
    ++v.runs;
  }
  if (error) return std::unexpected(*error);
  v.champion = median(std::move(theirs));
  v.challenger = median(std::move(ours));
  v.same = v.runs > 0 && v.largest_difference <= options.max_difference;
  return v;
}

// ─── Statistics: eight steps for each power of two ─────────────────────────────

std::size_t Engine::bucket(uint64_t ns) noexcept {
  if (ns < 8) return ns;
  const auto power = static_cast<std::size_t>(std::bit_width(ns)) - 4;
  return std::min(power * 8 + static_cast<std::size_t>(ns >> power), kBuckets - 1);
}
uint64_t Engine::upper_end(std::size_t b) noexcept {
  if (b < 16) return b;
  const std::size_t power = b / 8 - 1;
  return ((b % 8 + 9) << power) - 1;
}

void Engine::account(const Slot &slot, const Result<void> &result, std::chrono::nanoseconds took) noexcept {
  if (result) {
    times_[bucket(static_cast<uint64_t>(std::max<int64_t>(took.count(), 0)))].fetch_add(1, std::memory_order_relaxed);
    sample(slot);
  } else if (result.error() == std::errc::timed_out) {
    late_.fetch_add(1, std::memory_order_relaxed);
  } else {
    failed_.fetch_add(1, std::memory_order_relaxed);
  }
}

EngineStats Engine::stats() const noexcept {
  EngineStats s{.late = late_.load(std::memory_order_relaxed),
                .failed = failed_.load(std::memory_order_relaxed),
                .refused = refused_.load(std::memory_order_relaxed),
                .injected = injected_.load(std::memory_order_relaxed)};
  std::array<uint64_t, kBuckets> times{};
  for (std::size_t i = 0; i < kBuckets; ++i) s.runs += times[i] = times_[i].load(std::memory_order_relaxed);
  const auto at = [&](uint64_t rank) {
    uint64_t seen = 0;
    for (std::size_t i = 0; i < kBuckets; ++i)
      if ((seen += times[i]) > rank) return std::chrono::nanoseconds(upper_end(i));
    return std::chrono::nanoseconds(0);
  };
  s.p50 = at(s.runs / 2);
  s.p99 = at(s.runs * 99 / 100);
  for (const auto &slot : slots_) {
    reclaim(*slot);
    s.in_use += slot->user.load(std::memory_order_relaxed) != nullptr ? 1 : 0;
  }
  const std::scoped_lock lock(model_mutex_);
  s.bytes = context_bytes_ + model_bytes_;
  return s;
}

// ─── Context ──────────────────────────────────────────────────────────────────

Context::~Context() {
  if (engine_) Engine::release(*engine_->slots_[index_]);
}
std::span<std::byte> Context::bytes(bool input, std::size_t i) const noexcept {
  const Slot &s = *engine_->slots_[index_];
  return input ? s.in.spans[i] : s.out.spans[i];
}
Step<Result<void>> Context::run() {
  Slot &slot = *engine_->slots_[index_];
  const auto begin = Clock::now();
  auto step = slot.user.load(std::memory_order_relaxed)->run();
  if (!step.await_ready()) return Engine::finish(engine_, slot, std::move(step), begin);
  const auto result = step.await_resume();
  engine_->account(slot, result, Clock::now() - begin);
  return result;
}
Result<void> Context::run_blocking() {
  Slot &slot = *engine_->slots_[index_];
  const auto begin = Clock::now();
  const auto result = slot.user.load(std::memory_order_relaxed)->run_blocking();
  engine_->account(slot, result, Clock::now() - begin);
  return result;
}
Task<Result<void>> Engine::finish(std::shared_ptr<Engine> self, Slot &slot, Step<Result<void>> step, Clock::time_point begin) {
  // The time counts from run(), not from when somebody waits.
  const auto left = self->options_.deadline - (Clock::now() - begin);
  Result<void> result;
  if (self->options_.deadline.count() == 0) result = co_await std::move(step);
  else result = co_await with_timeout(std::move(step), std::max(left, std::chrono::nanoseconds(1)));
  self->account(slot, result, Clock::now() - begin);
  co_return result;
}

// ─── Race ─────────────────────────────────────────────────────────────────────

namespace {

struct Race : Reactor::Soon {
  Race() noexcept {
    this->run_ = [](Reactor::Soon *s) {
      if (const auto w = std::exchange(static_cast<Race *>(s)->waiter, nullptr)) w.resume();
    };
  }
  std::optional<std::size_t> winner;
  std::error_code error;
  std::size_t left = 0;
  std::coroutine_handle<> waiter;
  bool told = false;

  [[nodiscard]] bool decided() const noexcept { return winner.has_value() || left == 0; }
};

Task<void> runner(Context &context, std::size_t i, std::chrono::nanoseconds delay, std::shared_ptr<Race> race) {
  Result<void> r;
  try {
    if (delay.count() > 0) co_await sleep(delay);
    r = co_await context.run();
  } catch (...) { // the others may still win
    r = std::unexpected(qbuem::detail::error_of(std::current_exception()));
  }
  --race->left;
  if (r && !race->winner) race->winner = i;
  if (!r) race->error = r.error();
  if (!race->decided() || !race->waiter || std::exchange(race->told, true)) co_return;
  // Not from here: the one who waits destroys this coroutine.
  Reactor::current()->run_soon(race.get()); // needs no memory
}

struct Decision {
  Race &race;
  ~Decision() {
    if (race.waiter && race.told) Reactor::current()->cancel_soon(&race);
    race.waiter = nullptr;
  }
  [[nodiscard]] bool await_ready() const noexcept { return race.decided(); }
  void await_suspend(std::coroutine_handle<> h) const noexcept { race.waiter = h; }
  void await_resume() const noexcept {}
};

} // namespace

Task<Result<std::size_t>> race(std::span<Context> contexts, std::chrono::nanoseconds stagger) {
  std::array<std::optional<Task<void>>, 4> runners;
  if (contexts.empty() || contexts.size() > runners.size()) co_return failed(std::errc::invalid_argument);
  if (Reactor::current() == nullptr) co_return failed(std::errc::operation_not_permitted);
  const auto state = std::make_shared<Race>();
  state->left = contexts.size();
  for (std::size_t i = 0; i < contexts.size() && !state->winner; ++i) {
    runners[i].emplace(runner(contexts[i], i, stagger * static_cast<int64_t>(i), state));
    runners[i]->start();
  }
  co_await Decision{*state};
  if (!state->winner) co_return std::unexpected(state->error);
  co_return *state->winner;
}

} // namespace qbuem::accel
