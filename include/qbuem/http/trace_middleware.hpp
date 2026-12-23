#pragma once

/**
 * @file qbuem/http/trace_middleware.hpp
 * @brief A span for every request, as part of the trace of the caller.
 * @defgroup qbuem_trace_middleware HTTP Trace Middleware
 * @ingroup qbuem_http
 *
 * @code
 * PipelineTracer::global().set_exporter(exporter);
 * app.use_async(http::make_trace_middleware());
 * app.get("/orders", [](const Request &req, Response &res) -> Task<void> {
 *   auto span = PipelineTracer::global().start_span("load", "orders", "db", http::trace_context(req));
 *   …
 * });
 * @endcode
 *
 * The span is named after the method, since paths can be many: the path is the attribute
 * `url.path`. A status from 500 on or an exception marks it as failed.
 * @{
 */

#include <qbuem/http/request.hpp>
#include <qbuem/http/response.hpp>
#include <qbuem/http/router.hpp>
#include <qbuem/tracing/exporter.hpp>
#include <qbuem/tracing/sampler.hpp>
#include <qbuem/tracing/trace_context.hpp>

#include <memory>
#include <string>
#include <string_view>
#include <utility>

namespace qbuem::http {

struct TraceMiddlewareConfig {
  /// Asked before the sampler of the tracer. nullptr: only that one is asked.
  std::shared_ptr<tracing::Sampler> sampler;
  /// Tell the caller the name of the span, in the header `traceresponse`.
  bool add_traceresponse = true;
  /// Without `traceparent`, look for the headers of Zipkin: `X-B3-TraceId`, `-SpanId`, `-Sampled`.
  bool parse_b3_fallback = false;
  /// Gets the spans. nullptr: `PipelineTracer::global()`. It must outlive the server.
  tracing::Tracer *tracer = nullptr;
  /// Belong to the trace that the request names. Turn it off where strangers send requests: they
  /// could choose what is recorded and mix their spans with others.
  bool trust_caller = true;
};

/** @brief The span of the request, to start children with. Not valid without the middleware. */
[[nodiscard]] inline tracing::TraceContext trace_context(const Request &req) {
  return tracing::TraceContext::from_traceparent(req.attribute("traceparent")).value_or(tracing::TraceContext{});
}

namespace detail {
/** The context that a request comes with, not valid if there is none. */
[[nodiscard]] inline tracing::TraceContext incoming_context(const Request &req, bool b3) {
  if (auto parent = tracing::TraceContext::from_traceparent(req.header("traceparent"))) return *parent;
  if (!b3) return {};
  tracing::TraceContext ctx;
  const std::string_view trace = req.header("X-B3-TraceId");
  const std::string long_trace = trace.size() == 16 ? std::string(16, '0') + std::string(trace) : std::string(trace);
  if (!ctx.trace_id.from_hex(long_trace) || !ctx.parent_span_id.from_hex(req.header("X-B3-SpanId")) ||
      !ctx.trace_id.is_valid() || !ctx.parent_span_id.is_valid())
    return {};
  ctx.flags = req.header("X-B3-Sampled") == "1" || req.header("X-B3-Flags") == "1" ? 1 : 0;
  return ctx;
}
} // namespace detail

/** @brief The middleware, for `use_async()`. Put it first, so that the span covers the others. */
[[nodiscard]] inline AsyncMiddleware make_trace_middleware(TraceMiddlewareConfig config = {}) {
  return [cfg = std::move(config)](const Request &req, Response &res, NextFn next) -> Task<bool> {
    const std::string_view method = method_to_string(req.method());
    tracing::TraceContext parent;
    if (cfg.trust_caller) parent = detail::incoming_context(req, cfg.parse_b3_fallback);
    const bool child = parent.trace_id.is_valid();
    if (!child) parent.trace_id = tracing::TraceId::generate();
    if (cfg.sampler != nullptr) {
      const bool record = cfg.sampler->should_sample({"http", "request", method, child ? &parent : nullptr, parent.trace_id}) ==
                          tracing::SamplingDecision::RECORD_AND_SAMPLE;
      parent.flags = record ? 1 : 0;
    }

    tracing::Tracer &tracer = cfg.tracer != nullptr ? *cfg.tracer : tracing::PipelineTracer::global();
    tracing::Span span = tracer.start_span(method, "http", "request", parent);
    span.set_kind(tracing::SpanKind::Server);
    span.set_attribute("http.request.method", method);
    span.set_attribute("url.path", req.path());
    const std::string mine = span.context().to_traceparent();
    req.set_attribute("traceparent", mine);
    if (cfg.add_traceresponse) res.header("traceresponse", mine);

    try {
      co_await next();
    } catch (...) {
      span.set_status(tracing::SpanStatus::Error, "exception");
      throw;
    }
    if (span.recording()) {
      span.set_attribute("http.response.status_code", std::to_string(res.status_code()));
      if (res.status_code() >= 500) span.set_status(tracing::SpanStatus::Error);
    }
    co_return true;
  };
}

} // namespace qbuem::http

/** @} */
