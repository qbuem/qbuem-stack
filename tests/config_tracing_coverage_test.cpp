// config_tracing_coverage_test.cpp
//
// Coverage tests for:
//   - include/qbuem/config/config_manager.hpp
//       Secret<T>, ConfigValue, ConfigManager
//   - include/qbuem/tracing/trace_context.hpp
//       TraceId, SpanId, TraceContext (W3C traceparent parse/format/roundtrip)
//   - include/qbuem/tracing/span.hpp        (SpanData, Span RAII)
//   - include/qbuem/tracing/sampler.hpp     (all built-in samplers)
//   - include/qbuem/tracing/exporter.hpp    (NoopSpanExporter, LoggingSpanExporter,
//                                            Tracer, PipelineTracer)
//   - include/qbuem/tracing/trace_logger.hpp (level_str)
//
// All errors are std::expected (Result<T>) — value and error paths are tested.
// Deterministic, single-process, no real network / no servers.

#include "test.hpp"

#include <qbuem/config/config_manager.hpp>
#include <qbuem/tracing/trace_context.hpp>
#include <qbuem/tracing/span.hpp>
#include <qbuem/tracing/sampler.hpp>
#include <qbuem/tracing/exporter.hpp>
#include <qbuem/tracing/trace_logger.hpp>

#include <array>
#include <cstdio>
#include <cstdlib>
#include <format>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace cfg = qbuem::config;
namespace tr  = qbuem::tracing;

// ============================================================================
// Secret<T>
// ============================================================================

TEST(Secret, DefaultIsEmpty) {
    cfg::Secret<std::string> s;
    EXPECT_FALSE(s.has_value());
    EXPECT_TRUE(s.reveal().empty());
}

TEST(Secret, RevealReturnsValue) {
    cfg::Secret<std::string> s{std::string{"s3cr3t-api-key"}};
    EXPECT_TRUE(s.has_value());
    EXPECT_EQ(s.reveal(), "s3cr3t-api-key");
}

TEST(Secret, FormatAlwaysRedacted) {
    cfg::Secret<std::string> s{std::string{"super-secret"}};
    std::string out = std::format("{}", s);
    EXPECT_EQ(out, "[REDACTED]");
    // Plaintext must never leak via formatting.
    EXPECT_EQ(out.find("super-secret"), std::string::npos);
}

TEST(Secret, MoveTransfersOwnershipAndWipesSource) {
    cfg::Secret<std::string> a{std::string{"abc123"}};
    cfg::Secret<std::string> b{std::move(a)};
    EXPECT_TRUE(b.has_value());
    EXPECT_EQ(b.reveal(), "abc123");
    // Source was wiped after move.
    EXPECT_FALSE(a.has_value());  // NOLINT(bugprone-use-after-move)
}

TEST(Secret, MoveAssignWipesSource) {
    cfg::Secret<std::string> a{std::string{"value-A"}};
    cfg::Secret<std::string> b{std::string{"value-B"}};
    b = std::move(a);
    EXPECT_EQ(b.reveal(), "value-A");
    EXPECT_FALSE(a.has_value());  // NOLINT(bugprone-use-after-move)
}

TEST(Secret, EmptyStringHasNoValue) {
    cfg::Secret<std::string> s{std::string{""}};
    EXPECT_FALSE(s.has_value());
}

// ============================================================================
// ConfigValue
// ============================================================================

TEST(ConfigValue, UnsetByDefault) {
    cfg::ConfigValue v;
    EXPECT_EQ(v.type(), cfg::ConfigValue::Type::Unset);
    EXPECT_FALSE(v.is_set());
    EXPECT_EQ(v.as_int(), 0);
    EXPECT_EQ(v.as_double(), 0.0);
    EXPECT_FALSE(v.as_bool());
    EXPECT_TRUE(v.as_string().empty());
}

TEST(ConfigValue, IntStoresAndReads) {
    cfg::ConfigValue v{int64_t{8080}};
    EXPECT_EQ(v.type(), cfg::ConfigValue::Type::Int);
    EXPECT_TRUE(v.is_set());
    EXPECT_EQ(v.as_int(), 8080);
    // Wrong-type access returns safe defaults.
    EXPECT_EQ(v.as_double(), 0.0);
    EXPECT_FALSE(v.as_bool());
    EXPECT_TRUE(v.as_string().empty());
}

TEST(ConfigValue, DoubleStoresAndReads) {
    cfg::ConfigValue v{3.14};
    EXPECT_EQ(v.type(), cfg::ConfigValue::Type::Double);
    EXPECT_DOUBLE_EQ(v.as_double(), 3.14);
    EXPECT_EQ(v.as_int(), 0);
}

TEST(ConfigValue, BoolStoresAndReads) {
    cfg::ConfigValue vt{true};
    cfg::ConfigValue vf{false};
    EXPECT_EQ(vt.type(), cfg::ConfigValue::Type::Bool);
    EXPECT_TRUE(vt.as_bool());
    EXPECT_FALSE(vf.as_bool());
}

TEST(ConfigValue, StringStoresAndReads) {
    cfg::ConfigValue v{std::string_view{"hello"}};
    EXPECT_EQ(v.type(), cfg::ConfigValue::Type::String);
    EXPECT_EQ(v.as_string(), "hello");
    EXPECT_EQ(v.as_int(), 0);
}

TEST(ConfigValue, EmptyStringIsSet) {
    cfg::ConfigValue v{std::string_view{""}};
    EXPECT_EQ(v.type(), cfg::ConfigValue::Type::String);
    EXPECT_TRUE(v.is_set());
    EXPECT_TRUE(v.as_string().empty());
}

// ============================================================================
// ConfigManager — set/get/defaults/contains/erase
// ============================================================================

TEST(ConfigManager, GetOrReturnsDefaultWhenAbsent) {
    cfg::ConfigManager cm;
    EXPECT_EQ(cm.get_or<int64_t>("missing.key", int64_t{42}), 42);
    EXPECT_FALSE(cm.contains("missing.key"));
}

TEST(ConfigManager, SetThenGetTyped) {
    cfg::ConfigManager cm;
    cm.set("server.port", cfg::ConfigValue{int64_t{9090}});
    EXPECT_TRUE(cm.contains("server.port"));
    EXPECT_EQ(cm.get_or<int64_t>("server.port", int64_t{0}), 9090);
}

TEST(ConfigManager, SetDefaultDoesNotOverwriteExisting) {
    cfg::ConfigManager cm;
    cm.set("a.b", cfg::ConfigValue{int64_t{1}});  // explicit set (highest priority)
    cm.set_default("a.b", cfg::ConfigValue{int64_t{99}});  // must not override
    EXPECT_EQ(cm.get_or<int64_t>("a.b", int64_t{0}), 1);
}

TEST(ConfigManager, SetDefaultUsedWhenAbsent) {
    cfg::ConfigManager cm;
    cm.set_default("workers", cfg::ConfigValue{int64_t{4}});
    EXPECT_EQ(cm.get_or<int64_t>("workers", int64_t{0}), 4);
}

TEST(ConfigManager, SetOverridesDefault) {
    cfg::ConfigManager cm;
    cm.set_default("x", cfg::ConfigValue{int64_t{1}});
    cm.set("x", cfg::ConfigValue{int64_t{2}});  // explicit override
    EXPECT_EQ(cm.get_or<int64_t>("x", int64_t{0}), 2);
}

TEST(ConfigManager, EraseRemovesKey) {
    cfg::ConfigManager cm;
    cm.set("k", cfg::ConfigValue{int64_t{1}});
    ASSERT_TRUE(cm.contains("k"));
    cm.erase("k");
    EXPECT_FALSE(cm.contains("k"));
}

TEST(ConfigManager, TypedDoubleAndBool) {
    cfg::ConfigManager cm;
    cm.set("ratio", cfg::ConfigValue{0.25});
    cm.set("enabled", cfg::ConfigValue{true});
    EXPECT_DOUBLE_EQ(cm.get_or<double>("ratio", 0.0), 0.25);
    EXPECT_TRUE(cm.get_or<bool>("enabled", false));
}

TEST(ConfigManager, StringViewAccessor) {
    cfg::ConfigManager cm;
    cm.set("name", cfg::ConfigValue{std::string_view{"qbuem"}});
    EXPECT_EQ(cm.get_or<std::string_view>("name", std::string_view{"default"}), "qbuem");
}

TEST(ConfigManager, StringCoercionToInt) {
    cfg::ConfigManager cm;
    // Values loaded from env/file are stored as strings; get_or<int64_t> parses.
    cm.set("port", cfg::ConfigValue{std::string_view{"8443"}});
    EXPECT_EQ(cm.get_or<int64_t>("port", int64_t{0}), 8443);
}

TEST(ConfigManager, StringCoercionToBoolVariants) {
    cfg::ConfigManager cm;
    cm.set("a", cfg::ConfigValue{std::string_view{"true"}});
    cm.set("b", cfg::ConfigValue{std::string_view{"1"}});
    cm.set("c", cfg::ConfigValue{std::string_view{"yes"}});
    cm.set("d", cfg::ConfigValue{std::string_view{"on"}});
    cm.set("e", cfg::ConfigValue{std::string_view{"false"}});
    EXPECT_TRUE(cm.get_or<bool>("a", false));
    EXPECT_TRUE(cm.get_or<bool>("b", false));
    EXPECT_TRUE(cm.get_or<bool>("c", false));
    EXPECT_TRUE(cm.get_or<bool>("d", false));
    EXPECT_FALSE(cm.get_or<bool>("e", true));
}

TEST(ConfigManager, StringCoercionToDouble) {
    cfg::ConfigManager cm;
    cm.set("rate", cfg::ConfigValue{std::string_view{"0.5"}});
    EXPECT_DOUBLE_EQ(cm.get_or<double>("rate", 0.0), 0.5);
}

TEST(ConfigManager, NonNumericStringFallsBackToDefault) {
    cfg::ConfigManager cm;
    cm.set("port", cfg::ConfigValue{std::string_view{"not-a-number"}});
    EXPECT_EQ(cm.get_or<int64_t>("port", int64_t{-1}), -1);
}

// ── get_secret — value AND error paths ─────────────────────────────────────

TEST(ConfigManager, GetSecretSuccess) {
    cfg::ConfigManager cm;
    cm.set("api.key", cfg::ConfigValue{std::string_view{"top-secret"}});
    auto r = cm.get_secret("api.key");
    ASSERT_TRUE(r);
    EXPECT_EQ(r->reveal(), "top-secret");
    // Confirm redaction behaviour passes through the wrapper.
    EXPECT_EQ(std::format("{}", *r), "[REDACTED]");
}

TEST(ConfigManager, GetSecretMissingKeyIsError) {
    cfg::ConfigManager cm;
    auto r = cm.get_secret("absent");
    ASSERT_FALSE(r);
    EXPECT_EQ(r.error(), std::make_error_code(std::errc::no_such_file_or_directory));
}

TEST(ConfigManager, GetSecretWrongTypeIsError) {
    cfg::ConfigManager cm;
    cm.set("not.a.string", cfg::ConfigValue{int64_t{123}});
    auto r = cm.get_secret("not.a.string");
    ASSERT_FALSE(r);
    EXPECT_EQ(r.error(), std::make_error_code(std::errc::invalid_argument));
}

// ── load_file — value AND error paths ──────────────────────────────────────

TEST(ConfigManager, LoadFileMissingIsError) {
    cfg::ConfigManager cm;
    auto r = cm.load_file("/tmp/this-file-does-not-exist-qbuem-12345.ini");
    ASSERT_FALSE(r);
    // Error carries an errno-based error_code.
    EXPECT_NE(r.error().value(), 0);
}

TEST(ConfigManager, LoadFileParsesKeyValue) {
    const char* path = "/tmp/qbuem_cfg_tracing_test.ini";
    {
        FILE* f = ::fopen(path, "w");
        ASSERT_NE(f, nullptr);
        std::fputs("# a comment line\n", f);
        std::fputs("\n", f);                 // blank line ignored
        std::fputs("Server.Host = example.com\n", f);  // key lowercased, ws trimmed
        std::fputs("max_conns=128\n", f);
        std::fclose(f);
    }
    cfg::ConfigManager cm;
    auto r = cm.load_file(path);
    ASSERT_TRUE(r);
    EXPECT_TRUE(cm.contains("server.host"));
    EXPECT_EQ(cm.get_or<std::string_view>("server.host", std::string_view{"?"}), "example.com");
    EXPECT_EQ(cm.get_or<int64_t>("max_conns", int64_t{0}), 128);
    ::remove(path);
}

// ============================================================================
// trace_context.hpp — TraceId / SpanId / TraceContext
// ============================================================================

TEST(TraceId, DefaultIsInvalid) {
    tr::TraceId id;  // all-zero
    EXPECT_FALSE(id.is_valid());
}

TEST(TraceId, GenerateIsValidAndToChars) {
    tr::TraceId id = tr::TraceId::generate();
    EXPECT_TRUE(id.is_valid());
    char buf[33];
    size_t n = id.to_chars(buf, sizeof(buf));
    EXPECT_EQ(n, 32u);
    EXPECT_EQ(buf[32], '\0');
}

TEST(TraceId, ToCharsBufferTooSmall) {
    tr::TraceId id = tr::TraceId::generate();
    char small[10];
    EXPECT_EQ(id.to_chars(small, sizeof(small)), 0u);
}

TEST(SpanId, DefaultIsInvalid) {
    tr::SpanId id;
    EXPECT_FALSE(id.is_valid());
}

TEST(SpanId, GenerateIsValidAndToChars) {
    tr::SpanId id = tr::SpanId::generate();
    EXPECT_TRUE(id.is_valid());
    char buf[17];
    size_t n = id.to_chars(buf, sizeof(buf));
    EXPECT_EQ(n, 16u);
    EXPECT_EQ(buf[16], '\0');
}

TEST(SpanId, ToCharsBufferTooSmall) {
    tr::SpanId id = tr::SpanId::generate();
    char small[5];
    EXPECT_EQ(id.to_chars(small, sizeof(small)), 0u);
}

TEST(TraceContext, GenerateIsSampledAndValid) {
    tr::TraceContext ctx = tr::TraceContext::generate();
    EXPECT_TRUE(ctx.trace_id.is_valid());
    EXPECT_TRUE(ctx.parent_span_id.is_valid());
    EXPECT_TRUE(ctx.is_sampled());
    EXPECT_EQ(ctx.flags, 1u);
}

TEST(TraceContext, ChildSpanKeepsTraceIdNewSpanId) {
    tr::TraceContext root = tr::TraceContext::generate();
    tr::TraceContext child = root.child_span();
    EXPECT_EQ(child.trace_id.bytes, root.trace_id.bytes);
    EXPECT_NE(child.parent_span_id.bytes, root.parent_span_id.bytes);
    EXPECT_EQ(child.flags, root.flags);
}

TEST(TraceContext, ToTraceparentFormat) {
    tr::TraceContext ctx = tr::TraceContext::generate();
    std::string hdr = ctx.to_traceparent();
    EXPECT_EQ(hdr.size(), 55u);
    EXPECT_EQ(hdr.substr(0, 3), "00-");
    EXPECT_EQ(hdr[35], '-');
    EXPECT_EQ(hdr[52], '-');
}

TEST(TraceContext, RoundtripParseAndFormat) {
    tr::TraceContext ctx = tr::TraceContext::generate();
    std::string hdr = ctx.to_traceparent();
    auto r = tr::TraceContext::from_traceparent(hdr);
    ASSERT_TRUE(r);
    EXPECT_EQ(r->trace_id.bytes, ctx.trace_id.bytes);
    EXPECT_EQ(r->parent_span_id.bytes, ctx.parent_span_id.bytes);
    EXPECT_EQ(r->flags, ctx.flags);
    // Format the parsed context again — must match exactly.
    EXPECT_EQ(r->to_traceparent(), hdr);
}

TEST(TraceContext, ParseKnownGoodVector) {
    // W3C spec example traceparent.
    std::string hdr = "00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01";
    auto r = tr::TraceContext::from_traceparent(hdr);
    ASSERT_TRUE(r);
    EXPECT_TRUE(r->is_sampled());
    EXPECT_EQ(r->to_traceparent(), hdr);
}

TEST(TraceContext, ParseTooShortIsError) {
    auto r = tr::TraceContext::from_traceparent("00-short");
    ASSERT_FALSE(r);
    EXPECT_EQ(r.error(), std::make_error_code(std::errc::invalid_argument));
}

TEST(TraceContext, ParseWrongVersionIsError) {
    // Version "ff" is not "00".
    std::string hdr = "ff-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01";
    auto r = tr::TraceContext::from_traceparent(hdr);
    ASSERT_FALSE(r);
}

TEST(TraceContext, ParseMissingDelimiterIsError) {
    // Same length (55), but delimiter at index 35 replaced by a hex char.
    std::string hdr = "00-4bf92f3577b34da6a3ce929d0e0e4736000f067aa0ba902b7-01";
    auto r = tr::TraceContext::from_traceparent(hdr);
    ASSERT_FALSE(r);
}

TEST(TraceContext, ParseInvalidHexIsError) {
    // 'z' is not a hex digit inside the trace_id field.
    std::string hdr = "00-zbf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01";
    auto r = tr::TraceContext::from_traceparent(hdr);
    ASSERT_FALSE(r);
}

TEST(TraceContext, ParseAllZeroTraceIdIsError) {
    // All-zero trace_id is invalid per W3C.
    std::string hdr = "00-00000000000000000000000000000000-00f067aa0ba902b7-01";
    auto r = tr::TraceContext::from_traceparent(hdr);
    ASSERT_FALSE(r);
}

TEST(TraceContext, NotSampledFlag) {
    std::string hdr = "00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-00";
    auto r = tr::TraceContext::from_traceparent(hdr);
    ASSERT_TRUE(r);
    EXPECT_FALSE(r->is_sampled());
    EXPECT_EQ(r->flags, 0u);
}

// ============================================================================
// span.hpp — SpanData + Span (capturing exporter)
// ============================================================================

// Custom exporter that records exported spans for inspection.
class CapturingExporter final : public tr::SpanExporter {
public:
    void export_span(const tr::SpanData& span) override {
        names.push_back(span.name);
        statuses.push_back(span.status);
        last = span;
        ++count;
    }
    std::vector<std::string>     names;
    std::vector<tr::SpanStatus>  statuses;
    tr::SpanData                 last;
    int                          count{0};
};

TEST(SpanData, SetAttributeAddsAndOverwrites) {
    tr::SpanData d;
    d.set_attribute("queue", "orders");
    EXPECT_EQ(d.attributes.size(), 1u);
    EXPECT_EQ(d.attributes[0].key, "queue");
    EXPECT_EQ(d.attributes[0].value, "orders");

    // Overwrite same key — count stays the same.
    d.set_attribute("queue", "payments");
    EXPECT_EQ(d.attributes.size(), 1u);
    EXPECT_EQ(d.attributes[0].value, "payments");
}

TEST(SpanData, SetAttributeIgnoresEmptyKey) {
    tr::SpanData d;
    d.set_attribute("", "value");
    EXPECT_EQ(d.attributes.size(), 0u);
}

TEST(SpanData, SetAttributeCapAtMax) {
    tr::SpanData d;
    for (int i = 0; i < 20; ++i) {  // kMaxAttributes = 16
        d.set_attribute(std::format("k{}", i), "v");
    }
    EXPECT_EQ(d.attributes.size(), tr::SpanData::kMaxAttributes);
}

TEST(Span, ExportsOnDestruction) {
    auto exp = std::make_shared<CapturingExporter>();
    tr::Tracer tracer{exp};
    {
        tr::Span s = tracer.start_span("op", "pipeline", "action");
        s.set_status(tr::SpanStatus::Ok);
        s.set_attribute("k", "v");
        EXPECT_EQ(s.data().action_name, "action");
    }  // destructor exports here
    ASSERT_EQ(exp->count, 1);
    EXPECT_EQ(exp->names[0], "op");
    EXPECT_EQ(exp->statuses[0], tr::SpanStatus::Ok);
    EXPECT_EQ(exp->last.pipeline_name, "pipeline");
    EXPECT_EQ(exp->last.action_name, "action");
    EXPECT_EQ(exp->last.attributes.size(), 1u);
}

TEST(Span, ErrorStatusCarriesMessage) {
    auto exp = std::make_shared<CapturingExporter>();
    tr::Tracer tracer{exp};
    {
        tr::Span s = tracer.start_span("op", "p", "a");
        s.set_status(tr::SpanStatus::Error, "boom");
    }
    ASSERT_EQ(exp->count, 1);
    EXPECT_EQ(exp->last.status, tr::SpanStatus::Error);
    EXPECT_EQ(exp->last.error_message, "boom");
}

TEST(Span, NullTracerIsNoop) {
    // Construct a Span with no tracer — destruction must not crash.
    tr::SpanData d;
    d.name = "orphan";
    {
        tr::Span s{std::move(d), nullptr};
        s.set_attribute("a", "b");
    }
    SUCCEED();
}

TEST(Span, MovePreventsDoubleExport) {
    auto exp = std::make_shared<CapturingExporter>();
    tr::Tracer tracer{exp};
    {
        tr::Span a = tracer.start_span("moved", "p", "a");
        tr::Span b = std::move(a);  // a is now "ended"
        (void)b;
    }
    // Only one export despite two Span objects in scope.
    EXPECT_EQ(exp->count, 1);
}

TEST(Span, RootSpanHasInvalidParent) {
    auto exp = std::make_shared<CapturingExporter>();
    tr::Tracer tracer{exp};
    {
        tr::Span s = tracer.start_span("root", "p", "a");  // default empty parent
        (void)s;
    }
    ASSERT_EQ(exp->count, 1);
    EXPECT_TRUE(exp->last.trace_id.is_valid());
    EXPECT_FALSE(exp->last.parent_span_id.is_valid());  // root → invalid parent
}

TEST(Span, ChildSpanInheritsTraceId) {
    auto exp = std::make_shared<CapturingExporter>();
    tr::Tracer tracer{exp};
    tr::TraceContext parent = tr::TraceContext::generate();
    {
        tr::Span s = tracer.start_span("child", "p", "a", parent);
        (void)s;
    }
    ASSERT_EQ(exp->count, 1);
    EXPECT_EQ(exp->last.trace_id.bytes, parent.trace_id.bytes);
    EXPECT_EQ(exp->last.parent_span_id.bytes, parent.parent_span_id.bytes);
}

// ============================================================================
// exporter.hpp — NoopSpanExporter, LoggingSpanExporter, Tracer, PipelineTracer
// ============================================================================

TEST(NoopSpanExporter, DiscardsSilently) {
    tr::NoopSpanExporter noop;
    tr::SpanData d;
    d.name = "ignored";
    noop.export_span(d);  // no observable effect, must not crash
    noop.flush();
    noop.shutdown();
    SUCCEED();
}

TEST(Tracer, DefaultConstructsWithNoop) {
    tr::Tracer tracer;  // default → NoopSpanExporter
    {
        tr::Span s = tracer.start_span("op", "p", "a");
        (void)s;
    }  // no exporter capture, but must not crash
    SUCCEED();
}

TEST(Tracer, SetExporterReplaces) {
    tr::Tracer tracer;
    auto exp = std::make_shared<CapturingExporter>();
    tracer.set_exporter(exp);
    {
        tr::Span s = tracer.start_span("op", "p", "a");
        (void)s;
    }
    EXPECT_EQ(exp->count, 1);
}

TEST(Tracer, SetExporterNullptrFallsBackToNoop) {
    tr::Tracer tracer;
    tracer.set_exporter(nullptr);  // must fall back to Noop, not crash
    {
        tr::Span s = tracer.start_span("op", "p", "a");
        (void)s;
    }
    SUCCEED();
}

TEST(PipelineTracer, DefaultGlobalIsNoop) {
    // Without set_global_tracer, global() returns a Noop-backed tracer.
    auto& pt = tr::PipelineTracer::global();
    {
        tr::Span s = pt.start_span("op", "p", "a");
        (void)s;
    }
    SUCCEED();
}

TEST(PipelineTracer, SetExporterCapturesSpans) {
    tr::PipelineTracer pt;
    auto exp = std::make_shared<CapturingExporter>();
    pt.set_exporter(exp);
    {
        tr::Span s = pt.start_span("op", "pipe", "act");
        s.set_status(tr::SpanStatus::Ok);
    }
    ASSERT_EQ(exp->count, 1);
    EXPECT_EQ(exp->names[0], "op");
}

TEST(PipelineTracer, EndSpanDirectExport) {
    tr::PipelineTracer pt;
    auto exp = std::make_shared<CapturingExporter>();
    pt.set_exporter(exp);
    tr::SpanData d;
    d.name = "direct";
    pt.end_span(d);  // direct push (not via RAII)
    EXPECT_EQ(exp->count, 1);
    EXPECT_EQ(exp->names[0], "direct");
}

TEST(LoggingSpanExporter, DoesNotCrash) {
    // Writes to stderr; we only verify it runs cleanly.
    tr::LoggingSpanExporter logger;
    tr::SpanData d;
    d.name = "logged";
    d.pipeline_name = "p";
    d.action_name = "a";
    d.trace_id = tr::TraceId::generate();
    d.span_id = tr::SpanId::generate();
    d.status = tr::SpanStatus::Error;
    d.error_message = "an error";
    d.set_attribute("key", "val");
    d.start_time = std::chrono::system_clock::now();
    d.end_time = d.start_time + std::chrono::milliseconds{5};
    logger.export_span(d);
    SUCCEED();
}

// ============================================================================
// trace_logger.hpp — level_str. The rest is in logger_test.cpp
// ============================================================================

TEST(LogLevel, LevelStr) {
    EXPECT_EQ(tr::level_str(tr::LogLevel::Trace), "TRACE");
    EXPECT_EQ(tr::level_str(tr::LogLevel::Debug), "DEBUG");
    EXPECT_EQ(tr::level_str(tr::LogLevel::Info),  "INFO ");
    EXPECT_EQ(tr::level_str(tr::LogLevel::Warn),  "WARN ");
    EXPECT_EQ(tr::level_str(tr::LogLevel::Error), "ERROR");
    EXPECT_EQ(tr::level_str(tr::LogLevel::Fatal), "FATAL");
}
