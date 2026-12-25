/**
 * @file bench/bench_basics.cpp
 * @brief One call of the small things that everything else is made of: buffers, timers, text, tokens, random numbers.
 */
#include "bench_loop.hpp"

#include <qbuem/buf/intrusive_list.hpp>
#include <qbuem/buf/spatial_grid.hpp>
#include <qbuem/core/huge_pages.hpp>
#include <qbuem/core/json_object.hpp>
#include <qbuem/core/perf_counters.hpp>
#include <qbuem/core/slab.hpp>
#include <qbuem/core/text.hpp>
#include <qbuem/core/timer_wheel.hpp>
#include <qbuem/core/unique_function.hpp>
#include <qbuem/crypto.hpp>
#include <qbuem/crypto/hkdf.hpp>
#include <qbuem/crypto/jwt.hpp>
#include <qbuem/crypto/pbkdf2.hpp>
#include <qbuem/crypto/random_pool.hpp>
#include <qbuem/crypto/secretbox.hpp>
#include <qbuem/crypto/sha512.hpp>
#include <qbuem/crypto/siphash.hpp>
#include <qbuem/entity/entity_router.hpp>
#include <qbuem/http/parser.hpp>
#include <qbuem/io/read_buf.hpp>
#include <qbuem/io/scattered_span.hpp>
#include <qbuem/io/write_buf.hpp>
#include <qbuem/middleware/body_encoder.hpp>
#include <qbuem/middleware/content_type.hpp>
#include <qbuem/middleware/quota.hpp>
#include <qbuem/middleware/rs256_verifier.hpp>
#include <qbuem/pipeline/backpressure_monitor.hpp>
#include <qbuem/pipeline/health.hpp>
#include <qbuem/pipeline/observability.hpp>
#include <qbuem/tracing/otlp_exporter.hpp>
#include <qbuem/url.hpp>

#include <cstring>
#include <string>

struct BenchMonster {
  std::string id;
  int hp = 0;
  std::vector<std::string> drops;
};
/// Lengths before what is of any length: the time is that of the router and of the strings, not of a format.
struct BenchFormat {
  static void write(std::string &out, uint32_t v) { out.append(reinterpret_cast<const char *>(&v), sizeof v); }
  static void write(std::string &out, const std::string &v) {
    write(out, static_cast<uint32_t>(v.size()));
    out += v;
  }
  static void write(std::string &out, const BenchMonster &m) {
    write(out, m.id);
    write(out, static_cast<uint32_t>(m.hp));
    write(out, static_cast<uint32_t>(m.drops.size()));
    for (const std::string &d : m.drops) write(out, d);
  }
  static bool take(std::string_view &in, uint32_t &v) {
    if (in.size() < sizeof v) return false;
    std::memcpy(&v, in.data(), sizeof v);
    in.remove_prefix(sizeof v);
    return true;
  }
  static bool take(std::string_view &in, std::string &v) {
    uint32_t n = 0;
    if (!take(in, n) || in.size() < n) return false;
    v = in.substr(0, n);
    in.remove_prefix(n);
    return true;
  }
  static bool read(std::string_view in, BenchMonster &m) {
    uint32_t hp = 0;
    uint32_t n = 0;
    if (!take(in, m.id) || !take(in, hp) || !take(in, n)) return false;
    m.hp = static_cast<int>(hp);
    for (; n > 0; --n)
      if (!take(in, m.drops.emplace_back())) return false;
    return in.empty();
  }
};

using namespace qbuem;

namespace {

// Made for the tests of the verifier; the private key does not exist any more.
constexpr std::string_view kJwt =
    "eyJhbGciOiJSUzI1NiIsInR5cCI6IkpXVCIsImtpZCI6InRlc3Qta2V5LTEifQ."
    "eyJzdWIiOiJ1c2VyLTQyIiwiaXNzIjoiaHR0cHM6Ly9pZHAuZXhhbXBsZS5jb20iLCJhdWQiOiJxYnVlbSIsImV4cCI6NDEwMjQ0NDgwMH0."
    "MKU0bwlJwIx8sqWD0qM0T4JJRhjpiew8Vcj282NDkiv91D68QJ44dlJ4J80LIXhfwkunZdLpZ1ILWDlHPVLhGxbagHb0SERTpzf7sqFaDQC3ATPyIK9mvr11CqkWUbRnn0_uTIx1txzB13M9p8AwpLlSe95YdIpdBNzMToMGs-AH549hZTOZHqfNmAsNh2qKUhzm_gJBy-50xEsgFqioZwjQ-DRLRSI4AbCUEUAR2T-kUEct5qkyJ7cAipJwwluE995lTVairPoVHZwjl_wDQ5maaigGv0PlRwfnAhew7pcGnLf7RnECteuChcSNDPF6EserxYsOeMfCY906eoBTDQ";

constexpr std::string_view kJwks =
    "{\"keys\":[{\"kty\":\"RSA\",\"kid\":\"test-key-1\",\"alg\":\"RS256\",\"use\":\"sig\","
    "\"n\":\"vPHlEZq3UPoPKBTaoH0sC5kEYfi8eMvUWHT5ONWj2qSLVBV7K7EtS1T-tR3IbNGghSMtUOh1nMyFv38p8PsNn52zyGAhVM7D7l5hBDvWRfDcmI-dwyPoVp7DOc6mxT-R4Ot-yS5eMl3DRsZ9sxhfpPZpNupK2J8YKst_EUKp8AmxbOjj6Z2e-mT0iK86pTTBPJi1OCha6Ged7Dzvvz7DWceNnaefkH78vSr-i_hP2EBbbnKt780uDGjJLTCsMIYkCEl5vSp8eP-kZWFcY9i_P3W1PFlUs2QYiMsv_qImIn06hIOAlZFohVc-KYaKSii7UG3OIWZ5nSiHVVcHFiQkww\","
    "\"e\":\"AQAB\"}]}";


template <typename F>
void each(const char *name, F f, int n = 300'000) {
  for (int i = 0; i < n / 10; ++i) f(i);
  const uint64_t a = g_allocations.load();
  const uint64_t t = bench::now_ns();
  for (int i = 0; i < n; ++i) f(i);
  const uint64_t ns = bench::now_ns() - t;
  std::println("  {:<56} {:9.1f} ns  {:5.2f} allocations", name, static_cast<double>(ns) / n,
               static_cast<double>(g_allocations.load() - a) / n);
}

std::span<const uint8_t> bytes(std::string_view s) { return {reinterpret_cast<const uint8_t *>(s.data()), s.size()}; }

struct Unit : IntrusiveNode {
  uint32_t x = 0;
};

void buffers() {
  bench::section("Buffers and structures");
  auto in = std::make_unique<ReadBuf<4096>>();
  const std::string message(64, 'x');
  each("ReadBuf: commit, readable, consume, 64 bytes", [&](int) {
    if (in->writable_size() < message.size()) in->compact();
    std::memcpy(in->write_head(), message.data(), message.size());
    in->commit(message.size());
    bench::do_not_optimize(in->readable());
    in->consume(message.size());
  });
  WriteBuf out;
  each("WriteBuf: append 3 pieces and as_iovec", [&](int) {
    out.clear();
    out.append(std::string_view(message));
    out.append(std::string_view("\r\n"));
    out.append(std::string_view(message));
    bench::do_not_optimize(out.as_iovec());
  });
  auto huge = std::make_unique<HugeBufferPool<4096, 64>>();
  each("HugeBufferPool: acquire and release", [&](int) { huge->release(huge->acquire()); });
  std::vector<Unit> units(1000);
  IntrusiveList<Unit> list;
  for (auto &u : units) list.push_back(&u);
  each("IntrusiveList: from the front to the back", [&](int) {
    Unit *u = list.front();
    list.remove(u);
    list.push_back(u);
  });
  list.clear();
  auto grid = std::make_unique<SpatialGrid<Unit, 1024, 1024>>();
  const auto place = [&] {
    grid->clear();
    for (size_t i = 0; i < units.size(); ++i)
      grid->insert(static_cast<uint32_t>(i * 7919 % 1024), static_cast<uint32_t>(i * 104729 % 1024), 0, &units[i]);
  };
  each("SpatialGrid: clear and insert 1000", [&](int) { place(); }, 3'000);
  each("SpatialGrid: all of 1000 within 16 cells", [&](int i) {
    uint64_t sum = 0;
    grid->for_each_in_radius(static_cast<uint32_t>(i) & 1023, static_cast<uint32_t>(i / 7) & 1023, 0, 16, [&](Unit *u) { sum += u->x; });
    bench::do_not_optimize(sum);
  });
  TimerWheel wheel;
  each("TimerWheel: schedule and cancel", [&](int i) { wheel.cancel(wheel.schedule(static_cast<uint64_t>(i & 4095) + 1, [] {})); });
  for (int i = 0; i < 10'000; ++i) (void)wheel.schedule(1'000'000 + static_cast<uint64_t>(i), [] {});
  each("TimerWheel: schedule and expire, 10000 others", [&](int) {
    (void)wheel.schedule(1, [] {});
    wheel.tick(1);
  });
  each("UniqueFunction: make, move, call", [&](int i) {
    bench::do_not_optimize(i);
    UniqueFunction<int(int)> f([i, &units](int x) { return x + i + static_cast<int>(units.size()); });
    bench::do_not_optimize(f);
    auto g = std::move(f);
    bench::do_not_optimize(g);
    bench::do_not_optimize(g(1));
  });
}

void text() {
  bench::section("Text");
  const std::string query = "name=J%C3%BCrgen+M%C3%BCller&city=K%C3%B6ln&q=hello+world";
  const std::string plain = "J\xc3\xbcrgen M\xc3\xbcller, Hauptstr. 1/2, K\xc3\xb6ln & more words that need nothing";
  each("url_decode, 56 characters", [&](int) { bench::do_not_optimize(url_decode(query)); });
  each("url_encode, 68 bytes", [&](int) { bench::do_not_optimize(url_encode(plain)); });
  const std::string long_text = [&] { std::string s; while (s.size() < 4096) s += "all work and no play makes Jack a dull boy. "; return s; }();
  each("valid_utf8, 4 KB of ASCII", [&](int) { bench::do_not_optimize(qbuem::detail::valid_utf8(long_text)); }, 30'000);
  std::string out;
  each("append_json, 68 bytes", [&](int) {
    out.clear();
    qbuem::detail::append_json(out, plain);
  });
  const std::string claims = R"({"sub":"user-42","iss":"https://id.example","aud":"api","exp":4102444800,"iat":1700000000})";
  each("json_member, the last of 5", [&](int) { bench::do_not_optimize(qbuem::detail::json_member(claims, "iat")); });
  entity::EntityRouter<BenchFormat> router;
  int hp = 0;
  router.on<BenchMonster>("monster", [&](const BenchMonster &m) { hp += m.hp; });
  const BenchMonster monster{"goblin", 30, {"gold", "sword"}};
  const std::string wire = router.encode(monster);
  each("EntityRouter::encode", [&](int) { bench::do_not_optimize(router.encode(monster)); });
  each("EntityRouter::dispatch", [&](int) { bench::do_not_optimize(router.dispatch(wire)); });
}

void crypto_() {
  bench::section("Crypto");
  using namespace qbuem::crypto;
  const std::string small(64, 'x');
  const std::string kilo(1024, 'x');
  std::array<uint8_t, 16> id{};
  each("random_bytes<16>, from the system", [&](int) { bench::do_not_optimize(random_bytes<16>()); });
  each("pooled_random, 16 bytes", [&](int) {
    pooled_random(id);
    bench::do_not_optimize(id);
  });
  each("csrf_token", [&](int) { bench::do_not_optimize(csrf_token()); });
  each("constant_time_equal, 64 bytes", [&, other = small](int) mutable {
    other.back() ^= 1;
    bench::do_not_optimize(constant_time_equal(small, other));
  });
  each("siphash, 64 bytes", [&](int i) { bench::do_not_optimize(siphash(SipKey{static_cast<uint64_t>(i), 2}, std::string_view(small))); });
  each("sha512, 1 KB", [&](int) { bench::do_not_optimize(sha512(bytes(kilo))); }, 30'000);
  each("hkdf_sha256<32>", [&](int) { bench::do_not_optimize(hkdf_sha256<32>(small, "salt", "info")); }, 100'000);
  each("pbkdf2_hmac_sha256<32>, 1000 rounds", [&](int) { bench::do_not_optimize(pbkdf2_hmac_sha256<32>("password", "salt", 1000)); }, 300);
  AeadKey key{};
  const auto sealed = seal_easy(key, small);
  each("seal_easy, 64 bytes", [&](int) { bench::do_not_optimize(seal_easy(key, small)); }, 100'000);
  each("open_easy, 64 bytes", [&](int) { bench::do_not_optimize(open_easy(key, *sealed)); }, 100'000);
  const std::string token = encode_jwt_hs256(R"({"sub":"user-42","exp":4102444800})", "a secret of thirty-two characters");
  const HmacSha256 mac("a secret of thirty-two characters");
  each("encode_jwt_hs256", [&](int) { bench::do_not_optimize(encode_jwt_hs256(R"({"sub":"user-42","exp":4102444800})", "a secret of thirty-two characters")); }, 100'000);
  each("verify_jwt_hs256", [&](int) { bench::do_not_optimize(verify_jwt_hs256(token, mac)); }, 100'000);
  auto verifier = middleware::Rs256JwtVerifier::from_jwks(kJwks);
  bool good = true;
  each("Rs256JwtVerifier::verify, 2048 bits", [&](int) { good &= verifier.verify(kJwt).has_value(); }, 5'000);
  if (!good) std::println("    (refused)");
}

/// Leaves out every other byte: what a real one costs is not the question.
struct Halve final : middleware::IBodyEncoder {
  bool encode(std::string_view src, std::string &dst) noexcept override {
    dst.assign(src.substr(0, src.size() / 2));
    return true;
  }
  [[nodiscard]] std::string_view encoding_name() const noexcept override { return "gzip"; }
  [[nodiscard]] std::string_view accept_token() const noexcept override { return "gzip"; }
};

void service() {
  bench::section("In a service");
  const std::string raw = "POST /orders HTTP/1.1\r\nHost: api.example\r\nContent-Type: application/json; charset=utf-8\r\n"
                          "Accept-Encoding: gzip, deflate, br\r\nContent-Length: 0\r\n\r\n";
  Request req;
  (void)HttpParser().parse(raw, req);
  req.set_remote_addr("192.0.2.7");
  Response res;
  const auto json = middleware::require_json();
  each("require_json()", [&](int) { bench::do_not_optimize(json(req, res)); });
  const auto quota = middleware::quota({.limit = 1'000'000'000});
  each("quota()", [&](int) {
    res.clear();
    bench::do_not_optimize(quota(req, res));
  });
  Halve encoder;
  const std::string body(1024, 'x');
  each("compress_response() without the encoder's work, 1 KB", [&](int) {
    res.clear();
    res.header("Content-Type", "application/json").body(body);
    middleware::compress_response(encoder, req, res);
  });
  BackpressureMonitor monitor;
  monitor.register_stage("parse");
  auto &stage = monitor.stage("parse");
  each("StageMetrics: enqueue and dequeue", [&](int i) {
    stage.record_enqueue();
    stage.record_dequeue(static_cast<uint64_t>(i & 1023) * 100);
  });
  each("BackpressureMonitor::snapshot", [&](int) { bench::do_not_optimize(monitor.snapshot("parse")); });
  HistogramMetrics histogram({10, 100, 1000, 10000});
  each("HistogramMetrics::observe", [&](int i) { histogram.observe(static_cast<uint64_t>(i & 16383)); });
  HealthRegistry health;
  health.update({.name = "orders", .actions = {{.name = "parse"}, {.name = "store"}}});
  each("HealthRegistry::all_json", [&](int) { bench::do_not_optimize(health.all_json()); });
  std::vector<tracing::SpanData> spans(512);
  for (auto &s : spans) {
    s.trace_id = tracing::TraceId::generate();
    s.span_id = tracing::SpanId::generate();
    s.name = "GET /orders";
    s.attributes = {{"http.request.method", "GET"}, {"url.path", "/orders/42"}};
  }
  each("encode_otlp_traces_json, a batch of 512 spans", [&](int) { bench::do_not_optimize(tracing::encode_otlp_traces_json(spans, "bench")); }, 300);
}

} // namespace

int main() {
  buffers();
  text();
  crypto_();
  service();
}
