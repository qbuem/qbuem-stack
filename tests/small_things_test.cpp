// Helpers that others are built of, and small classes: each against the plain way to do the same.

#include <gtest/gtest.h>
#include <qbuem/buf/grid_bitset.hpp>
#include <qbuem/buf/simd_erasure.hpp>
#include <qbuem/core/dispatcher.hpp>
#include <qbuem/core/exact_sleep.hpp>
#include <qbuem/core/numa.hpp>
#include <qbuem/crypto/hkdf.hpp>
#include <qbuem/crypto/jwt.hpp>
#include <qbuem/crypto/random_pool.hpp>
#include <qbuem/http/backoff.hpp>
#include <qbuem/io/socket_opts.hpp>
#include <qbuem/net/acceptor.hpp>
#include <qbuem/pipeline/health.hpp>
#include <qbuem/pipeline/observability.hpp>
#include <qbuem/pipeline/slo.hpp>

#include <cstdio>
#include <deque>
#include <fstream>
#include <future>
#include <random>
#include <set>
#include <thread>

using namespace qbuem;
using namespace std::chrono_literals;

namespace {

// ─── Grids ───────────────────────────────────────────────────────────────────

TEST(GridHelpers, MortonCodesInterleaveTheBits) {
  std::mt19937 rng(1);
  for (int round = 0; round < 10'000; ++round) {
    const uint32_t x = rng() & 0xFFFFU;
    const uint32_t y = rng() & 0xFFFFU;
    uint32_t code = 0;
    for (unsigned i = 0; i < 16; ++i) code |= (x >> i & 1U) << (2 * i) | (y >> i & 1U) << (2 * i + 1);
    ASSERT_EQ(detail::morton2d(x, y), code);
    uint32_t a = 0;
    uint32_t b = 0;
    detail::morton2d_decode(code, a, b);
    ASSERT_EQ(a, x);
    ASSERT_EQ(b, y);
  }
}

TEST(GridHelpers, Masks) {
  for (uint32_t from = 0; from < 64; ++from)
    for (uint32_t to = from; to < 64; ++to) {
      uint64_t m = 0;
      for (uint32_t i = from; i <= to; ++i) m |= uint64_t{1} << i;
      ASSERT_EQ(detail::layer_range_mask(from, to), m) << from << " " << to;
    }
}

TEST(GridHelpers, RowsOfEveryLengthAndPlace) {
  std::mt19937_64 rng(2);
  std::array<std::atomic<uint64_t>, 40> cells{};
  for (int round = 0; round < 20'000; ++round) {
    for (auto &c : cells) c = rng() % 4 == 0 ? rng() & rng() & rng() : 0;
    const auto from = static_cast<uint32_t>(rng() % 8);
    const auto n = static_cast<uint32_t>(rng() % 33);
    const uint64_t mask = rng() & rng() & rng() & rng();
    uint32_t count = 0;
    for (uint32_t i = from; i < from + n; ++i) count += (cells.at(i) & mask) != 0 ? 1 : 0;
    ASSERT_EQ(detail::scan_row_count(cells.data() + from, n, mask), count);
    ASSERT_EQ(detail::scan_row_any(cells.data() + from, n, mask), count != 0);
  }
}

TEST(GridHelpers, RowsOfCircles) {
  for (uint32_t size : {1U, 7U, 40U})
    for (uint32_t c = 0; c < size; ++c)
      for (uint64_t r = 0; r < 50; ++r)
        for (uint64_t dy = 0; dy <= r; ++dy) {
          const auto [from, to] = detail::circle_row(c, r, dy, size);
          for (uint32_t x = 0; x < size; ++x) {
            const uint64_t dx = x > c ? x - c : c - x;
            ASSERT_EQ(x >= from && x <= to, dx * dx + dy * dy <= r * r);
          }
        }
}

// ─── Erasure coding ──────────────────────────────────────────────────────────

TEST(ErasureHelpers, TablesMultiplyLikeTheField) {
  std::mt19937 rng(3);
  for (unsigned c = 0; c < 256; ++c) {
    const detail::GfTable table(static_cast<uint8_t>(c));
    const size_t n = rng() % 200;
    const size_t skip = rng() % 32;
    std::vector<std::byte> in(n + skip);
    std::vector<std::byte> out(n + skip + 1, std::byte{0x5A});
    for (auto &b : in) b = static_cast<std::byte>(rng());
    auto expected = out;
    for (size_t i = skip; i < n + skip; ++i)
      expected[i] ^= static_cast<std::byte>(gf256::fast_mul(static_cast<uint8_t>(c), static_cast<uint8_t>(in[i])));
    detail::gf_mul_add(table, in.data() + skip, out.data() + skip, n);
    ASSERT_EQ(out, expected) << c;
  }
}

// ─── Cryptography ────────────────────────────────────────────────────────────

TEST(CryptoHelpers, HkdfInTwoStepsIsHkdf) {
  std::mt19937 rng(4);
  for (int round = 0; round < 300; ++round) {
    std::vector<uint8_t> ikm(rng() % 200);
    std::vector<uint8_t> salt(rng() % 200);
    std::vector<uint8_t> info(rng() % 100);
    for (auto *v : {&ikm, &salt, &info})
      for (auto &b : *v) b = static_cast<uint8_t>(rng());
    std::vector<uint8_t> once(rng() % 400);
    std::vector<uint8_t> twice(once.size());
    ASSERT_TRUE(crypto::hkdf_sha512(ikm, salt, info, once));
    ASSERT_TRUE(crypto::hkdf_expand_sha512(crypto::hkdf_extract_sha512(salt, ikm), info, twice));
    ASSERT_EQ(once, twice);
    ASSERT_TRUE(crypto::hkdf_sha256(ikm, salt, info, once));
    ASSERT_TRUE(crypto::hkdf_expand_sha256(crypto::hkdf_extract_sha256(salt, ikm), info, twice));
    ASSERT_EQ(once, twice);
  }
  std::vector<uint8_t> out(255 * 64);
  EXPECT_TRUE(crypto::hkdf_expand_sha512({}, {}, out));
  out.push_back(0);
  EXPECT_FALSE(crypto::hkdf_expand_sha512({}, {}, out));
}

TEST(CryptoHelpers, RandomNumbersOfThreadsAreTheirOwn) {
  std::mutex mu;
  std::set<uint64_t> all;
  {
    std::vector<std::jthread> threads;
    for (int t = 0; t < 4; ++t)
      threads.emplace_back([&] {
        std::vector<uint64_t> mine(2000);
        for (auto &v : mine) v = crypto::pooled_random_u64();
        const std::lock_guard lock(mu);
        all.insert(mine.begin(), mine.end());
      });
  }
  EXPECT_EQ(all.size(), 8000U);
  for (const size_t n : {0U, 1U, 511U, 512U, 513U, 5000U}) { // more than there is in the pool, too
    std::vector<uint8_t> bytes(n + 1, 0xAB);
    crypto::pooled_random(std::span(bytes).first(n));
    EXPECT_EQ(bytes.back(), 0xAB);
    if (n > 500) { EXPECT_GT(std::set(bytes.begin(), bytes.end()).size(), 150U); }
  }
  std::array<int, 7> seen{};
  for (int i = 0; i < 7000; ++i) ++seen.at(crypto::pooled_random_up_to(6));
  for (const int n : seen) EXPECT_NEAR(n, 1000, 250);
  EXPECT_EQ(crypto::pooled_random_up_to(0), 0U);
  (void)crypto::pooled_random_up_to(UINT64_MAX);
}

TEST(CryptoHelpers, PartsOfTokens) {
  const auto p = crypto::split_jwt("aa.b.cc");
  ASSERT_TRUE(p);
  EXPECT_EQ(p->header, "aa");
  EXPECT_EQ(p->payload, "b");
  EXPECT_EQ(p->signature, "cc");
  EXPECT_EQ(p->signing_input, "aa.b");
  EXPECT_TRUE(crypto::split_jwt(".."));
  for (const auto *bad : {"", "a", "a.b", "a.b.c.d", "..."}) EXPECT_FALSE(crypto::split_jwt(bad)) << bad;

  const auto header = [](std::string_view json) { return crypto::read_jwt_header(crypto::base64url_encode(json)); };
  EXPECT_EQ(header(R"({"alg":"RS256","kid":"k\u0031","typ":"JWT"})")->kid, "k1");
  EXPECT_EQ(header(R"({"typ":{"alg":"no"},"alg":"HS256"})")->alg, "HS256");
  for (const auto *bad : {"", "{}", "[]", R"({"alg":1})", R"({"alg":"a","alg":"b"})", R"({"alg":"a","kid":"1","kid":"2"})",
                          R"({"alg":"a","crit":["x"]})", R"({"alg":"a"} x)", R"({"alg":"a")"})
    EXPECT_FALSE(header(bad)) << bad;
  EXPECT_FALSE(crypto::read_jwt_header("*"));
}

// ─── The system ──────────────────────────────────────────────────────────────

TEST(SystemHelpers, CpuLists) {
  using V = std::vector<int>;
  EXPECT_EQ(detail::parse_cpu_list("0-3,8,10-11\n"), (V{0, 1, 2, 3, 8, 10, 11}));
  EXPECT_EQ(detail::parse_cpu_list(",x,-1,3-1,5-,6-x,99999999,7"), (V{7}));
  EXPECT_TRUE(detail::read_cpu_list("/no/such/file").empty());
#ifdef __linux__
  EXPECT_FALSE(detail::read_cpu_list("/sys/devices/system/cpu/online").empty());
#endif
}

TEST(SystemHelpers, SleepsAreNeverShort) {
  const ExactSleep pause;
  pause(0ns);
  pause(-1s);
  for (const auto t : {1ns, 1000ns, 100'000ns, 3'000'000ns}) {
    const auto start = std::chrono::steady_clock::now();
    pause(t);
    EXPECT_GE(std::chrono::steady_clock::now() - start, t);
  }
}

TEST(SystemHelpers, SocketOptions) {
  const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  const auto is_on = [&](int name) {
    int v = 0;
    socklen_t n = sizeof(v);
    return ::getsockopt(fd, SOL_SOCKET, name, &v, &n) == 0 && v != 0;
  };
  EXPECT_TRUE(io::set_reuseaddr(fd));
  EXPECT_TRUE(is_on(SO_REUSEADDR));
  EXPECT_TRUE(io::set_reuseport(fd));
  EXPECT_TRUE(is_on(SO_REUSEPORT));
#ifdef __linux__
  EXPECT_TRUE(io::set_incoming_cpu(fd, 0));
  EXPECT_TRUE(io::set_zerocopy(fd));
  EXPECT_TRUE(is_on(SO_ZEROCOPY));
  EXPECT_TRUE(io::set_tcp_fastopen(fd));
  EXPECT_EQ(io::set_reuseport_cbpf(fd, 0).error(), std::errc::invalid_argument);
  EXPECT_TRUE(io::set_reuseport_cbpf(fd, 2));
#else
  for (const auto &r : {io::set_incoming_cpu(fd, 0), io::set_zerocopy(fd), io::set_tcp_fastopen(fd), io::set_reuseport_cbpf(fd, 2)})
    EXPECT_EQ(r.error(), std::errc::not_supported);
#endif
  ::close(fd);
  EXPECT_EQ(io::set_reuseaddr(fd).error(), std::errc::bad_file_descriptor);
}

// ─── Coroutines ──────────────────────────────────────────────────────────────

class OnADispatcher : public testing::Test {
protected:
  Dispatcher dispatcher{1};
  std::thread thread{[this] { dispatcher.run(); }};
  ~OnADispatcher() override {
    dispatcher.stop();
    thread.join();
  }
};

TEST_F(OnADispatcher, AcceptorHandsOverEveryConnectionUntilItIsStopped) {
  for (int round = 0; round < 3; ++round) {
    Acceptor acceptor;
    std::atomic<int> accepted{0};
    std::promise<Result<void>> ended;
    dispatcher.spawn([](Acceptor &a, std::atomic<int> &n, std::promise<Result<void>> &p) -> Task<void> {
      auto r = co_await a.run(*SocketAddr::from_ipv4("127.0.0.1", 0), [&n](int fd, SocketAddr remote) {
        EXPECT_NE(remote.port(), 0);
        ++n;
        ::close(fd);
      });
      p.set_value(r);
    }(acceptor, accepted, ended));
    for (int i = 0; i < 5000 && acceptor.port() == 0; ++i) std::this_thread::sleep_for(1ms);
    ASSERT_NE(acceptor.port(), 0);
    sockaddr_storage to{};
    socklen_t size = sizeof(to);
    SocketAddr::from_ipv4("127.0.0.1", acceptor.port())->to_sockaddr(to, size);
    std::vector<std::jthread> clients;
    for (int t = 0; t < 4; ++t)
      clients.emplace_back([&] {
        for (int i = 0; i < 25; ++i) {
          const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
          EXPECT_EQ(::connect(fd, reinterpret_cast<const sockaddr *>(&to), size), 0);
          char c = 0;
          EXPECT_LE(::recv(fd, &c, 1, 0), 0); // closed by the other side
          ::close(fd);
        }
      });
    clients.clear();
    EXPECT_EQ(accepted, 100);
    acceptor.stop();
    acceptor.stop();
    auto end = ended.get_future();
    ASSERT_EQ(end.wait_for(10s), std::future_status::ready);
    EXPECT_TRUE(end.get().has_value());
  }
}

TEST_F(OnADispatcher, PausesBetweenTries) {
  std::promise<std::chrono::nanoseconds> took;
  dispatcher.spawn([](std::promise<std::chrono::nanoseconds> &p) -> Task<void> {
    const auto start = std::chrono::steady_clock::now();
    co_await backoff::async_sleep(0ms);
    co_await backoff::async_sleep(-5ms);
    co_await backoff::async_sleep(5ms);
    p.set_value(std::chrono::steady_clock::now() - start);
  }(took));
  EXPECT_GE(took.get_future().get(), 5ms);
  auto here = backoff::async_sleep(2ms); // without a reactor
  EXPECT_TRUE(here.start());
}

// ─── Watching pipelines ──────────────────────────────────────────────────────

TEST(Watching, PercentilesOfTheLastThousand) {
  std::mt19937 rng(5);
  LatencyHistogram h;
  EXPECT_EQ(h.p99(), 0us);
  std::deque<int64_t> last;
  std::array<uint64_t, 4> buckets{};
  for (int i = 0; i < 5000; ++i) {
    const auto us = static_cast<int64_t>(rng() % (rng() % 10 == 0 ? 300'000 : 3000));
    h.record(std::chrono::microseconds(us));
    ++buckets.at(us < 1000 ? 0 : us < 10'000 ? 1 : us < 100'000 ? 2 : 3);
    last.push_back(us);
    if (last.size() > LatencyHistogram::kWindow) last.pop_front();
    if (i % 97 != 0) continue;
    auto sorted = last;
    std::ranges::sort(sorted);
    const auto at = [&](size_t per_mille) { return sorted[(sorted.size() * per_mille + 999) / 1000 - 1]; };
    ASSERT_EQ(h.p99().count(), at(990));
    ASSERT_EQ(h.p999().count(), at(999));
  }
  EXPECT_EQ(h.bucket_counts(), buckets);
  h.reset();
  EXPECT_EQ(h.p999(), 0us);
}

TEST(Watching, ErrorBudgets) {
  std::vector<std::string> missed;
  ErrorBudgetTracker t({.p99_target = 100us, .p999_target = 1000us, .error_budget = 0.1,
                        .on_violation = [&](std::string_view n) { missed.emplace_back(n); }}, "a");
  std::mt19937 rng(6);
  std::deque<bool> last;
  uint64_t errors = 0;
  for (int i = 0; i < 6000; ++i) {
    const bool bad = rng() % 100 < (i / 1500 % 2 == 0 ? 2U : 30U);
    bad ? t.record_error() : t.record_success(50us);
    errors += bad ? 1 : 0;
    last.push_back(bad);
    if (last.size() > ErrorBudgetTracker::kRollingWindow) last.pop_front();
    const double rate = static_cast<double>(std::ranges::count(last, true)) / static_cast<double>(last.size());
    ASSERT_DOUBLE_EQ(t.error_rate(), rate);
    missed.clear();
    t.check_slo();
    ASSERT_EQ(missed.size(), rate > 0.1 ? 1U : 0U);
  }
  EXPECT_EQ(t.total_count(), 6000U);
  EXPECT_EQ(t.error_count(), errors);
  t.reset();
  EXPECT_EQ(t.error_rate(), 0);
  t.record_success(5000us);
  missed.clear();
  t.check_slo();
  EXPECT_EQ(missed, std::vector<std::string>{"a"}) << "too slow";
}

TEST(Watching, HealthOfPipelines) {
  HealthRegistry all;
  PipelineHealth h{.name = "a \"b\"", .status = {}, .actions = {{.name = "x"}, {.name = "y"}}};
  const auto expect = [&](std::string_view x, std::string_view y, HealthStatus s) {
    h.actions[0].circuit_state = x;
    h.actions[1].circuit_state = y;
    h.recompute();
    EXPECT_EQ(h.status, s);
  };
  expect("OPEN", "OPEN", HealthStatus::UNHEALTHY);
  expect("CLOSED", "HALF_OPEN", HealthStatus::HEALTHY);
  expect("OPEN", "CLOSED", HealthStatus::DEGRADED);
  EXPECT_EQ(all.all_json(), "[]");
  all.update(h);
  EXPECT_EQ(all.get("a \"b\"")->status, HealthStatus::DEGRADED);
  EXPECT_FALSE(all.get("b"));
  EXPECT_EQ(all.all_json(), "[" + h.to_json() + "]");
  EXPECT_TRUE(h.to_json().starts_with(R"({"name":"a \"b\"","status":"DEGRADED","actions":[{"name":"x","circuit_state":"OPEN",)")) << h.to_json();

  PipelineVersionRegistry versions;
  versions.set_version("p", {1, 2, 3});
  EXPECT_EQ(versions.get("p")->to_string(), "1.2.3");
  EXPECT_TRUE(versions.compatible_with("p", {1, 9, 0}));
  EXPECT_FALSE(versions.compatible_with("p", {2, 2, 3}));
  EXPECT_FALSE(versions.compatible_with("q", {1, 2, 3}));
  EXPECT_LT((PipelineVersion{1, 2, 3}), (PipelineVersion{1, 10, 0}));

  // Read while others write.
  std::vector<std::jthread> threads;
  for (int t = 0; t < 4; ++t)
    threads.emplace_back([&, t] {
      for (int i = 0; i < 300; ++i) {
        PipelineHealth mine{.name = std::to_string(i % 10), .status = {}, .actions = {}};
        if (t % 2 == 0) all.update(mine);
        else (void)all.get(mine.name);
        if (i % 50 == 0) { EXPECT_TRUE(all.all_json().ends_with("]")); }
        versions.set_version(mine.name, {static_cast<uint32_t>(i), 0, 0});
        (void)versions.get("p");
      }
    });
}

TEST(Watching, BucketsEndWithTheirBound) {
  HistogramMetrics h({10, 100});
  for (const uint64_t v : {0U, 10U, 11U, 100U, 101U, 1'000'000U}) h.observe(v);
  EXPECT_EQ(h.bucket_counts(), (std::vector<uint64_t>{2, 2, 2}));
  std::array<uint64_t, 2> some{};
  EXPECT_EQ(h.fill_bucket_counts(some.data(), some.size()), 2U);
  EXPECT_EQ(some[1], 2U);
  h.reset();
  EXPECT_EQ(h.bucket_counts(), (std::vector<uint64_t>{0, 0, 0}));
}

TEST(Watching, ObserversWriteALineForEachEvent) {
  testing::internal::CaptureStderr();
  LoggingObserver log;
  NoopObserver nothing;
  const auto io = std::make_error_code(std::errc::io_error);
  for (PipelineObserver *const o : std::initializer_list<PipelineObserver *>{&log, &nothing}) {
    o->on_item_start("a", 1);
    o->on_item_done("a", 1, 2);
    o->on_error("a", io);
    o->on_scale_event("a", 1, 2);
    o->on_state_change("p", "x", "y");
    o->on_dlq_item("a", io);
    o->on_circuit_open("a");
    o->on_circuit_close("a");
  }
  const std::string text = testing::internal::GetCapturedStderr();
  EXPECT_NE(text.find("item_done: action=a id=1 latency=2us\n"), std::string::npos);
  EXPECT_NE(text.find("scale: action=a 1 -> 2 workers\n"), std::string::npos);
  EXPECT_NE(text.find("state: pipeline=p x -> y\n"), std::string::npos);
}

} // namespace
