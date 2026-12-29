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

#include <array>
#include <charconv>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

namespace qbuem::http {

/// Settings of the tracing middleware.
struct TraceMiddlewareConfig {
  /// Asked before the sampler of the tracer. nullptr: only that one is asked.
  std::shared_ptr<tracing::Sampler> sampler{};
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

inline tracing::Span begin_span(const TraceMiddlewareConfig &cfg, const Request &req, Response &res) {
  const std::string_view method = method_to_string(req.method());
  tracing::TraceContext parent;
  if (cfg.trust_caller) parent = incoming_context(req, cfg.parse_b3_fallback);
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
  std::array<char, tracing::TraceContext::kTraceparentSize> buffer; // NOLINT(cppcoreguidelines-pro-type-member-init)
  const std::string_view mine = span.context().to_traceparent(buffer);
  req.set_attribute("traceparent", mine);
  if (cfg.add_traceresponse) res.header("traceresponse", mine);
  return span;
}
inline void end_span(tracing::Span &span, const Response &res) {
  if (!span.recording()) return;
  std::array<char, 12> text; // NOLINT(cppcoreguidelines-pro-type-member-init)
  const auto end = std::to_chars(text.data(), text.data() + text.size(), res.status_code()).ptr;
  span.set_attribute("http.response.status_code", {text.data(), end});
  if (res.status_code() >= 500) span.set_status(tracing::SpanStatus::Error);
}
inline Task<bool> end_later(tracing::Span begun, Step<void> rest, const Response &res) {
  tracing::Span span = std::move(begun); // ends with co_return, a parameter only with the coroutine
  try {
    co_await rest;
  } catch (...) {
    span.set_status(tracing::SpanStatus::Error, "exception");
    throw;
  }
  end_span(span, res);
  co_return true;
}
} // namespace detail

/** @brief The middleware, for `use_async()`. Put it first, so that the span covers the others. */
[[nodiscard]] inline AsyncMiddleware make_trace_middleware(TraceMiddlewareConfig config = {}) {
  return [cfg = std::move(config)](const Request &req, Response &res, NextFn next) -> Step<bool> {
    tracing::Span span = detail::begin_span(cfg, req, res);
    try {
      auto rest = next();
      if (!rest.start()) return detail::end_later(std::move(span), std::move(rest), res);
      rest.await_resume();
    } catch (...) {
      span.set_status(tracing::SpanStatus::Error, "exception");
      throw;
    }
    detail::end_span(span, res);
    return true;
  };
}

} // namespace qbuem::http

/** @} */
