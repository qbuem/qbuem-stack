// Tracing: headers from strangers, who is recorded, what arrives at exporters, and many threads at it.
#include "test.hpp"

#include <algorithm>
#include <random>
#include <qbuem/core/json_object.hpp>
#include <qbuem/http/backoff.hpp>
#include <qbuem/http/parser.hpp>
#include <qbuem/http/trace_middleware.hpp>
#include <qbuem/tracing/lifecycle_tracer.hpp>
#include <qbuem/tracing/otlp_exporter.hpp>

#include <atomic>
#include <chrono>
#include <climits>
#include <cmath>
#include <functional>
#include <memory>
#include <mutex>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include <unistd.h>

using namespace qbuem;
using namespace qbuem::tracing;
using namespace std::chrono_literals;

namespace {

constexpr std::string_view kHeader = "00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01";

class Collected final : public SpanExporter {
public:
  void export_span(const SpanData &s) override {
    const std::scoped_lock lock(mutex);
    spans.push_back(s);
  }
  std::mutex mutex;
  std::vector<SpanData> spans;
};

SamplingDecision ask(Sampler &s, const TraceContext *parent = nullptr, TraceId id = {}) {
  return s.should_sample({"p", "a", "s", parent, id});
}
bool yes(SamplingDecision d) { return d == SamplingDecision::RECORD_AND_SAMPLE; }

template <typename Fn>
void in_threads(int n, Fn fn) {
  std::vector<std::thread> threads;
  for (int i = 0; i < n; ++i) threads.emplace_back(fn, i);
  for (auto &t : threads) t.join();
}

} // namespace

// ── traceparent ─────────────────────────────────────────────────────────────

TEST(Traceparent, FollowsTheStandard) {
  const std::string good(kHeader);
  ASSERT_TRUE(TraceContext::from_traceparent(good));
  EXPECT_EQ(TraceContext::from_traceparent(good)->to_traceparent(), good);
  const auto with = [&](size_t at, char c) {
    std::string s = good;
    s[at] = c;
    return TraceContext::from_traceparent(s).has_value();
  };
  for (const size_t at : {0U, 2U, 3U, 34U, 35U, 36U, 51U, 52U, 53U, 54U}) EXPECT_FALSE(with(at, 'g')) << at;
  EXPECT_FALSE(with(4, 'B')); // capital letters are not allowed
  for (size_t n = 0; n < good.size(); ++n) EXPECT_FALSE(TraceContext::from_traceparent(good.substr(0, n)));
  // Version 00 ends here, later ones may go on.
  EXPECT_FALSE(TraceContext::from_traceparent(good + "-more"));
  EXPECT_TRUE(TraceContext::from_traceparent("01" + good.substr(2)));
  EXPECT_TRUE(TraceContext::from_traceparent("cc" + good.substr(2) + "-more"));
  EXPECT_FALSE(TraceContext::from_traceparent("cc" + good.substr(2) + "more"));
  EXPECT_FALSE(TraceContext::from_traceparent("ff" + good.substr(2)));
  // Flags without a meaning here are not passed on.
  EXPECT_EQ(TraceContext::from_traceparent(good.substr(0, 53) + "ff")->flags, 1);
  EXPECT_EQ(TraceContext::from_traceparent(good.substr(0, 53) + "fe")->flags, 0);
}

TEST(Traceparent, NamesDoNotRepeat) {
  std::mutex mutex;
  std::set<std::string> all;
  in_threads(4, [&](int) {
    std::vector<std::string> mine;
    for (int i = 0; i < 5000; ++i) mine.push_back(TraceContext::generate().to_traceparent());
    const std::scoped_lock lock(mutex);
    all.insert(mine.begin(), mine.end());
  });
  EXPECT_EQ(all.size(), 20'000U);
}

// ── Samplers ────────────────────────────────────────────────────────────────

TEST(SamplerRules, AShareOfAllTraces) {
  ProbabilitySampler tenth(0.1);
  int n = 0;
  for (int i = 0; i < 100'000; ++i) {
    const TraceId id = TraceId::generate();
    const bool first = yes(ask(tenth, nullptr, id));
    ASSERT_EQ(yes(ask(tenth, nullptr, id)), first); // the same everywhere in the trace
    n += first ? 1 : 0;
  }
  EXPECT_NEAR(n, 10'000, 600); // six standard deviations
  ProbabilitySampler none(0);
  ProbabilitySampler all(1);
  ProbabilitySampler nan(std::nan(""));
  TraceId ones;
  ones.bytes.fill(0xFF);
  EXPECT_FALSE(yes(ask(none, nullptr, ones)) || yes(ask(nan, nullptr, ones)));
  EXPECT_TRUE(yes(ask(all, nullptr, ones)));
  EXPECT_FALSE(yes(ask(none)));
  EXPECT_TRUE(yes(ask(all)));
  EXPECT_EQ(ProbabilitySampler(7).rate(), 1.0);
}

TEST(SamplerRules, SoManyPerSecond) {
  RateLimitingSampler seven(7);
  std::atomic<int> n = 0;
  in_threads(4, [&](int) {
    for (int i = 0; i < 1000; ++i) n += yes(ask(seven)) ? 1 : 0;
  });
  EXPECT_GE(n, 7);
  EXPECT_LE(n, 9); // some time passes
  RateLimitingSampler rare(0.01);
  EXPECT_TRUE(yes(ask(rare))); // less than one per second is not never
  EXPECT_FALSE(yes(ask(rare)));
  RateLimitingSampler never(0);
  RateLimitingSampler negative(-1);
  EXPECT_FALSE(yes(ask(never)) || yes(ask(negative)));
}

TEST(SamplerRules, DoesAsTheParent) {
  ParentBasedSampler s(std::make_shared<NeverSampler>());
  TraceContext parent = TraceContext::generate();
  EXPECT_TRUE(yes(ask(s, &parent)));
  parent.flags = 0;
  EXPECT_FALSE(yes(ask(s, &parent)));
  EXPECT_FALSE(yes(ask(s)));
  ParentBasedSampler standard;
  EXPECT_TRUE(yes(ask(standard)));
}

// ── Tracer and spans ────────────────────────────────────────────────────────

TEST(TracerRules, ChildrenAreTiedToTheirParents) {
  auto got = std::make_shared<Collected>();
  Tracer tracer(got);
  {
    Span outer = tracer.start_span("outer", "p", "a");
    Span inner = tracer.start_span("inner", "p", "a", outer.context());
    inner.set_kind(SpanKind::Client);
  }
  ASSERT_EQ(got->spans.size(), 2U);
  EXPECT_EQ(got->spans[0].name, "inner");
  EXPECT_EQ(got->spans[0].kind, SpanKind::Client);
  EXPECT_EQ(got->spans[0].trace_id, got->spans[1].trace_id);
  EXPECT_EQ(got->spans[0].parent_span_id, got->spans[1].span_id);
  EXPECT_FALSE(got->spans[1].parent_span_id.is_valid());
  EXPECT_GE(got->spans[1].end_time, got->spans[1].start_time);
}

TEST(TracerRules, WhatIsNotSampledIsNotExportedAndSaysSo) {
  auto got = std::make_shared<Collected>();
  Tracer tracer(got);
  tracer.set_sampler(std::make_shared<NeverSampler>());
  {
    Span s = tracer.start_span("s", "p", "a");
    EXPECT_FALSE(s.recording());
    s.set_attribute("k", "v");
    s.set_status(SpanStatus::Error, "e");
    EXPECT_TRUE(s.context().trace_id.is_valid() && s.context().parent_span_id.is_valid());
    EXPECT_FALSE(s.context().is_sampled());
    EXPECT_FALSE(tracer.start_span("child", "p", "a", s.context()).recording());
  }
  tracer.set_sampler(nullptr);
  TraceContext parent = TraceContext::generate();
  parent.flags = 0;
  EXPECT_FALSE(tracer.start_span("s", "p", "a", parent).recording());
  EXPECT_FALSE(tracer.start_span("s", "p", "a", {parent.trace_id, {}, 0}).recording());
  EXPECT_TRUE(got->spans.empty());
  EXPECT_TRUE(tracer.start_span("s", "p", "a", {parent.trace_id, {}, 1}).recording());
}

TEST(TracerRules, WithoutAnExporterTheParentIsPassedOn) {
  Tracer tracer;
  const TraceContext parent = TraceContext::generate();
  EXPECT_EQ(tracer.start_span("s", "p", "a", parent).context().to_traceparent(), parent.to_traceparent());
  EXPECT_TRUE(tracer.start_span("s", "p", "a").context().parent_span_id.is_valid());
}

TEST(TracerRules, AssigningEndsTheOldSpan) {
  auto got = std::make_shared<Collected>();
  Tracer tracer(got);
  Span s = tracer.start_span("first", "p", "a");
  s = tracer.start_span("second", "p", "a");
  ASSERT_EQ(got->spans.size(), 1U);
  EXPECT_EQ(got->spans[0].name, "first");
  const auto before = s.context().to_traceparent();
  s.end();
  s.end();
  EXPECT_EQ(got->spans.size(), 2U);
  EXPECT_EQ(s.context().to_traceparent(), before);
}

TEST(TracerRules, ExportersThatThrowDoNotEndTheProgram) {
  struct Bad final : SpanExporter {
    void export_span(const SpanData &) override { throw std::runtime_error("full"); }
  };
  Tracer tracer(std::make_shared<Bad>());
  { const Span s = tracer.start_span("s", "p", "a"); }
}

TEST(TracerRules, ExchangingWhileOthersTrace) {
  Tracer tracer;
  std::atomic<bool> stop = false;
  std::vector<std::shared_ptr<Collected>> all;
  std::atomic<size_t> made = 0;
  std::vector<std::thread> threads;
  for (int i = 0; i < 3; ++i)
    threads.emplace_back([&] {
      while (!stop) {
        const Span s = tracer.start_span("s", "p", "a");
        if (s.recording()) ++made;
      }
    });
  for (int i = 0; i < 50; ++i) {
    all.push_back(std::make_shared<Collected>());
    tracer.set_exporter(all.back());
    tracer.set_sampler(i % 2 == 0 ? std::make_shared<ProbabilitySampler>(0.5) : nullptr);
    std::this_thread::sleep_for(1ms);
  }
  stop = true;
  for (auto &t : threads) t.join();
  size_t arrived = 0;
  for (const auto &c : all) arrived += c->spans.size();
  EXPECT_EQ(arrived, made);
}

TEST(TracerRules, GlobalTracersStayForTheirSpans) {
  auto got = std::make_shared<Collected>();
  auto mine = std::make_unique<PipelineTracer>(got);
  PipelineTracer *raw = mine.get();
  PipelineTracer::set_global_tracer(std::move(mine));
  EXPECT_EQ(&PipelineTracer::global(), raw);
  {
    const Span s = PipelineTracer::global().start_span("late", "p", "a");
    PipelineTracer::set_global_tracer(nullptr);
    EXPECT_NE(&PipelineTracer::global(), raw);
  }
  EXPECT_EQ(got->spans.size(), 1U);
}

TEST(LoggingSpanExporterRules, OneSpanIsOneLine) {
  SpanData s;
  s.name = "a\n[SPAN] forged";
  s.error_message = "\x1b[2J";
  s.set_attribute("k\r", "v\n");
  const std::string line = LoggingSpanExporter::format(s);
  EXPECT_EQ(line.find('\n'), line.size() - 1);
  EXPECT_EQ(line.find('\x1b'), std::string::npos);
  EXPECT_EQ(line.find('\r'), std::string::npos);
}

// ── HTTP ────────────────────────────────────────────────────────────────────

namespace {
struct Served {
  std::string raw; // the request points into it
  Request req;
  Response res;
  bool threw = false;

  Served(const http::TraceMiddlewareConfig &cfg, const std::string &fields, std::function<void(Served &)> handler)
      : raw("GET /a?b HTTP/1.1\r\nHost: x\r\n" + fields + "\r\n") {
    HttpParser().parse(raw, req);
    const AsyncMiddleware m = http::make_trace_middleware(cfg);
    const auto next = [&]() -> Task<void> {
      handler(*this);
      co_return;
    };
    auto run = [&]() -> Task<void> {
      try {
        co_await m(req, res, next);
      } catch (const std::runtime_error &) {
        threw = true;
      }
    };
    auto task = run();
    task.handle.resume();
    EXPECT_TRUE(task.handle.done());
  }
};
const std::string kParent = "traceparent: " + std::string(kHeader) + "\r\n";
} // namespace

TEST(TraceMiddleware, TheSpanBelongsToTheTraceOfTheCaller) {
  auto got = std::make_shared<Collected>();
  Tracer tracer(got);
  TraceContext inside;
  const Served s({.tracer = &tracer}, kParent, [&](Served &r) {
    inside = http::trace_context(r.req);
    r.res.status(503);
  });
  ASSERT_EQ(got->spans.size(), 1U);
  const SpanData &span = got->spans[0];
  EXPECT_EQ(span.trace_id.to_string(), kHeader.substr(3, 32));
  EXPECT_EQ(span.parent_span_id.to_string(), kHeader.substr(36, 16));
  EXPECT_EQ(inside.trace_id, span.trace_id);
  EXPECT_EQ(inside.parent_span_id, span.span_id);
  EXPECT_EQ(s.res.get_header("traceresponse"), inside.to_traceparent());
  EXPECT_EQ(span.kind, SpanKind::Server);
  EXPECT_EQ(span.name, "GET");
  EXPECT_EQ(span.status, SpanStatus::Error);
  ASSERT_EQ(span.attributes.size(), 3U);
  EXPECT_EQ(span.attributes[1].value, "/a");
  EXPECT_EQ(span.attributes[2].value, "503");
}

TEST(TraceMiddleware, WhoDecides) {
  auto got = std::make_shared<Collected>();
  Tracer tracer(got);
  const auto spans = [&](http::TraceMiddlewareConfig cfg, const std::string &fields) {
    got->spans.clear();
    cfg.tracer = &tracer;
    const Served s(cfg, fields, [](Served &r) { EXPECT_TRUE(http::trace_context(r.req).trace_id.is_valid()); });
    return got->spans.size();
  };
  std::string off = kParent;
  off[off.size() - 3] = '0';
  EXPECT_EQ(spans({}, ""), 1U);
  EXPECT_EQ(spans({}, off), 0U);
  EXPECT_EQ(spans({.trust_caller = false}, off), 1U);
  EXPECT_NE(got->spans[0].trace_id.to_string(), kHeader.substr(3, 32));
  EXPECT_EQ(spans({.sampler = std::make_shared<NeverSampler>()}, ""), 0U);
  EXPECT_EQ(spans({.sampler = std::make_shared<NeverSampler>()}, kParent), 0U);
  EXPECT_EQ(spans({.sampler = std::make_shared<AlwaysSampler>()}, off), 1U);
}

TEST(SpanAttributes, LikeAMapThatKeepsItsOrder) {
  std::mt19937 rng(1); // NOLINT(cert-msc51-cpp)
  for (int round = 0; round < 300; ++round) {
    SpanAttributes a;
    std::vector<std::pair<std::string, std::string>> plain;
    const auto same = [&](const SpanAttributes &x) {
      size_t i = 0;
      for (const auto &[key, value] : x) {
        ASSERT_LT(i, plain.size());
        EXPECT_EQ(key, plain[i].first);
        EXPECT_EQ(value, plain[i].second);
        EXPECT_EQ(x[i].value, value);
        ++i;
      }
      EXPECT_EQ(i, plain.size());
      EXPECT_EQ(x.size(), plain.size());
      EXPECT_EQ(x.empty(), plain.empty());
    };
    for (int n = 0; n < 30; ++n) {
      const std::string key(rng() % 4, static_cast<char>('a' + rng() % 3)); // some again, one empty
      const std::string value(rng() % 5 == 0 ? rng() % 500 : rng() % 6, static_cast<char>(rng() % 256));
      const auto it = std::ranges::find(plain, key, &std::pair<std::string, std::string>::first);
      const bool known = it != plain.end();
      if (n % 3 == 0) {
        EXPECT_EQ(a.replace(key, value), known);
        if (known) it->second = value;
      } else {
        a.set(key, value);
        if (known) it->second = value;
        else plain.emplace_back(key, value);
      }
      same(a);
    }
    if (!a.empty()) { // a value of its own
      a.set("copy", a[0].value);
      a.set("copy", a[a.size() - 1].value);
      const auto known = std::ranges::find(plain, "copy", &std::pair<std::string, std::string>::first);
      ASSERT_EQ(known, plain.end());
      plain.emplace_back("copy", plain[0].second);
      same(a);
    }
    SpanAttributes copy = a;
    same(copy);
    const SpanAttributes moved = std::move(a);
    same(moved);
    EXPECT_TRUE(a.empty() && a.begin() == a.end()); // NOLINT(bugprone-use-after-move)
    copy = moved;
    same(copy);
  }
  const SpanAttributes two{{"a", "1"}, {"b", "2"}, {"a", "3"}};
  ASSERT_EQ(two.size(), 2U);
  EXPECT_EQ(two[0].value, "3");
}

TEST(TraceMiddleware, AHandlerThatWaits) {
  auto got = std::make_shared<Collected>();
  Tracer tracer(got);
  const AsyncMiddleware m = http::make_trace_middleware({.tracer = &tracer});
  for (const bool fails : {false, true}) {
    Request req;
    Response res;
    const std::string raw = "GET /a HTTP/1.1\r\nHost: t\r\n\r\n";
    HttpParser().parse(raw, req);
    std::coroutine_handle<> waiting;
    struct Wait {
      std::coroutine_handle<> *h;
      bool await_ready() const { return false; }
      void await_suspend(std::coroutine_handle<> c) const { *h = c; }
      void await_resume() const {}
    };
    Step<bool> step = m(req, res, [&]() -> Task<void> {
      return [](std::coroutine_handle<> *h, bool broken, Response &r) -> Task<void> { // the function is gone by then
        co_await Wait{h};
        if (broken) throw std::runtime_error("x");
        r.status(500);
      }(&waiting, fails, res);
    });
    EXPECT_FALSE(step.start());
    EXPECT_EQ(got->spans.size(), fails ? 1U : 0U);
    waiting.resume();
    ASSERT_TRUE(step.await_ready());
    if (fails) EXPECT_THROW((void)step.await_resume(), std::runtime_error);
    else EXPECT_TRUE(step.await_resume());
    ASSERT_EQ(got->spans.size(), fails ? 2U : 1U);
    EXPECT_EQ(got->spans.back().status, SpanStatus::Error);
    EXPECT_EQ(got->spans.back().error_message, fails ? "exception" : "");
  }
}

TEST(TraceMiddleware, ZipkinHeaders) {
  auto got = std::make_shared<Collected>();
  Tracer tracer(got);
  const std::string id(16, 'a');
  const auto run = [&](const std::string &fields) {
    got->spans.clear();
    const Served s({.parse_b3_fallback = true, .tracer = &tracer}, fields, [](Served &) {});
    return got->spans.empty() ? std::string("none") : got->spans[0].trace_id.to_string();
  };
  EXPECT_EQ(run("X-B3-TraceId: " + id + id + "\r\nX-B3-SpanId: " + id + "\r\nX-B3-Sampled: 1\r\n"), id + id);
  EXPECT_EQ(run("X-B3-TraceId: " + id + "\r\nX-B3-SpanId: " + id + "\r\nX-B3-Sampled: 1\r\n"), std::string(16, '0') + id);
  EXPECT_EQ(run("X-B3-TraceId: " + id + id + "\r\nX-B3-SpanId: " + id + "\r\nX-B3-Sampled: 0\r\n"), "none");
  const std::string wrong = run("X-B3-TraceId: " + std::string(32, 'x') + "\r\nX-B3-SpanId: " + id + "\r\n");
  EXPECT_NE(wrong, "none"); // a new trace
}

TEST(TraceMiddleware, ExceptionsPassAndAreNoted) {
  auto got = std::make_shared<Collected>();
  Tracer tracer(got);
  const Served s({.tracer = &tracer}, "", [](Served &) { throw std::runtime_error("x"); });
  EXPECT_TRUE(s.threw);
  ASSERT_EQ(got->spans.size(), 1U);
  EXPECT_EQ(got->spans[0].status, SpanStatus::Error);
}

// ── Prometheus ──────────────────────────────────────────────────────────────

TEST(Prometheus, TextThatItCanRead) {
  PrometheusTextExporter m({0.1, 1});
  m.gauge("depth", 3);
  m.gauge("depth", 0.0000125);
  m.counter("hits", 1, "a=\"1\"");
  m.counter("hits", 2, "a=\"1\"");
  m.counter("hits", 5, "a=\"2\"");
  m.counter("hits", -5, "a=\"2\"");
  for (const double v : {0.05, 0.1, 0.5, 7.0}) m.histogram("time", v, "p=\"x\"");
  const std::string expected = "# TYPE depth gauge\ndepth 1.25e-05\n"
                               "# TYPE hits_total counter\nhits_total{a=\"1\"} 3\nhits_total{a=\"2\"} 5\n"
                               "# TYPE time histogram\n"
                               "time_bucket{p=\"x\",le=\"0.1\"} 2\ntime_bucket{p=\"x\",le=\"1\"} 3\ntime_bucket{p=\"x\",le=\"+Inf\"} 4\n"
                               "time_sum{p=\"x\"} 7.65\ntime_count{p=\"x\"} 4\n";
  EXPECT_EQ(m.export_text(), expected);
  EXPECT_EQ(m.export_text(), expected); // asking changes nothing
  m.reset();
  EXPECT_EQ(m.export_text(), "");
}

TEST(Prometheus, OddNamesAndValues) {
  PrometheusTextExporter m;
  m.gauge("a b\n", INFINITY);
  m.gauge("1", std::nan(""));
  m.histogram("a b\n", 1);
  EXPECT_EQ(m.conflicts(), 1U);
  EXPECT_EQ(m.export_text(), "# TYPE _1 gauge\n_1 NaN\n# TYPE a_b_ gauge\na_b_ +Inf\n");
  EXPECT_EQ(PrometheusTextExporter::label("k-", "a\"\\\n"), "k_=\"a\\\"\\\\\\n\"");
}

TEST(Prometheus, CountsFromManyThreads) {
  PrometheusTextExporter m;
  in_threads(4, [&](int) {
    for (int i = 0; i < 2000; ++i) {
      m.counter("n", 1);
      if (i % 500 == 0) (void)m.export_text();
    }
  });
  EXPECT_EQ(m.export_text(), "# TYPE n_total counter\nn_total 8000\n");
}

// ── OTLP ────────────────────────────────────────────────────────────────────

TEST(OtlpRules, AlwaysValidJson) {
  SpanData s;
  s.name = "bad \xFF \"\\\n\x01";
  s.kind = SpanKind::Server;
  for (int i = 0; i < 20; ++i) s.set_attribute("k" + std::to_string(i), "\xC0\x80");
  EXPECT_EQ(s.dropped_attributes, 4U);
  const std::vector<SpanData> two{s, s};
  const std::string json = encode_otlp_traces_json(two, "svc\t");
  qbuem::detail::JsonScanner scan(json);
  EXPECT_TRUE(scan.value() && scan.at_end()) << json;
  EXPECT_NE(json.find("\"droppedAttributesCount\":4"), std::string::npos);
  EXPECT_NE(json.find("\"kind\":2"), std::string::npos);
}

TEST(OtlpRules, TriesAgainWhatCouldNotBeSent) {
  std::atomic<bool> up = false;
  std::atomic<int> bodies = 0;
  OtlpHttpExporter e([&](std::string_view) { up ? void(++bodies) : throw std::runtime_error("down"); },
                     {.flush_interval = 1h, .max_queue = 3, .max_batch = 2});
  for (int i = 0; i < 5; ++i) e.export_span({});
  e.flush();
  EXPECT_GE(e.failures(), 1U);
  EXPECT_EQ(e.dropped(), 2U);
  up = true;
  e.flush();
  EXPECT_EQ(bodies, 2); // two spans and one
  e.shutdown();
  e.export_span({});
  EXPECT_EQ(e.dropped(), 3U);
}

TEST(OtlpRules, AFullBatchDoesNotWait) {
  std::atomic<int> bodies = 0;
  OtlpHttpExporter e([&](std::string_view) { ++bodies; }, {.flush_interval = 1h, .max_batch = 10});
  std::this_thread::sleep_for(20ms); // the thread sleeps
  for (int i = 0; i < 10; ++i) e.export_span({});
  for (int i = 0; i < 2000 && bodies == 0; ++i) std::this_thread::sleep_for(1ms);
  EXPECT_EQ(bodies, 1);
}

TEST(OtlpRules, NothingIsLostUncounted) {
  std::atomic<size_t> sent = 0;
  const auto count = [&](std::string_view json) {
    if (json.size() % 3 == 0) throw std::runtime_error("sometimes");
    for (size_t at = json.find("traceId"); at != std::string_view::npos; at = json.find("traceId", at + 1)) ++sent;
  };
  uint64_t lost = 0;
  {
    OtlpHttpExporter e(count, {.flush_interval = 1ms, .max_queue = 200, .max_batch = 7});
    in_threads(4, [&](int t) {
      for (int i = 0; i < 1000; ++i) {
        SpanData s;
        s.name = std::string(static_cast<size_t>(i % 5), 'x');
        e.take_span(std::move(s));
        if (t == 0 && i % 100 == 0) e.flush();
      }
    });
    e.shutdown();
    lost = e.dropped();
  }
  EXPECT_EQ(sent + lost, 4000U);
}

// ── Through shared memory ───────────────────────────────────────────────────

TEST(Lifecycle, SpansOfManyThreadsArriveWhole) {
  const std::string name = "qbt.spans." + std::to_string(::getpid());
  auto tracer = LifecycleTracer::create(name, "a service with a long name", 256);
  ASSERT_TRUE(tracer) << tracer.error().message();
  auto collector = shm::SHMChannel<SpanRecord>::open(name);
  ASSERT_TRUE(collector);
  LifecycleTracer &t = **tracer;

  std::atomic<bool> done = false;
  size_t arrived = 0;
  size_t inner = 0;
  std::thread reader([&] {
    for (;;) {
      const bool last = done;
      bool any = false;
      while (auto r = (*collector)->try_recv()) {
        const SpanRecord &s = **r;
        any = true;
        ++arrived;
        EXPECT_STREQ(s.service.data(), "a service with ");
        EXPECT_TRUE(s.trace_id.is_valid() && s.span_id.is_valid());
        EXPECT_GE(s.end_ns, s.start_ns);
        const bool child = std::string_view(s.name.data()) == "inner";
        EXPECT_EQ(s.parent_span_id.is_valid(), child);
        inner += child ? 1 : 0;
      }
      if (last && !any) return;
    }
  });
  in_threads(3, [&](int) {
    for (int i = 0; i < 1000; ++i) {
      const ActiveSpan outer = t.start_lifecycle(std::string(100, 'o'));
      ActiveSpan in = t.start_span("inner", outer.context());
      ActiveSpan moved = std::move(in);
      moved.end(SpanStatus::Error);
      moved.end();
    }
  });
  done = true;
  reader.join();
  EXPECT_EQ(t.total_spans(), 6000U);
  EXPECT_EQ(arrived + t.dropped_spans(), 6000U);
  EXPECT_GT(inner, 0U);

  TraceContext off = TraceContext::generate();
  off.flags = 0;
  { const ActiveSpan s = t.start_span("not recorded", off); }
  EXPECT_EQ(t.buffered_spans(), 0U);
  (void)shm::SHMChannel<SpanRecord>::unlink(name);
}

// ── Backoff ─────────────────────────────────────────────────────────────────

TEST(Backoff, StaysWithinItsLimits) {
  const auto longest = std::chrono::milliseconds::max();
  for (const auto &fn : {backoff::linear(10ms, 100ms), backoff::exponential(10ms, 100ms), backoff::jitter(10ms, 100ms),
                         backoff::decorrelated(10ms, 100ms), backoff::decorrelated(500ms, 100ms), backoff::jitter(0ms, 0ms)})
    for (const int attempt : {-1, 0, 1, 2, 3, 61, 62, 63, INT_MAX}) {
      const auto d = fn(attempt);
      EXPECT_GE(d, 0ms);
      EXPECT_LE(d, 100ms);
    }
  for (const auto &fn : {backoff::linear(longest, longest), backoff::exponential(1ms, longest), backoff::jitter(1ms, longest),
                         backoff::decorrelated(1ms, longest)})
    for (int attempt = 0; attempt < 100; ++attempt) EXPECT_GE(fn(attempt), 0ms);
  EXPECT_EQ(backoff::exponential(10ms, 1s)(3), 80ms);
  EXPECT_EQ(backoff::linear(10ms, 1s)(3), 40ms);
}

TEST(Backoff, DecorrelatedStartsAgain) {
  const auto fn = backoff::decorrelated(10ms, 10'000ms);
  for (int round = 0; round < 200; ++round) {
    EXPECT_LE(fn(0), 30ms);
    for (int i = 1; i < 8; ++i) EXPECT_GE(fn(i), 10ms);
  }
  in_threads(4, [&](int) {
    for (int i = 0; i < 1000; ++i) (void)fn(i % 5);
  });
}
