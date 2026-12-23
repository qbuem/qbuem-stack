#pragma once

/**
 * @file qbuem/middleware/body_encoder.hpp
 * @brief Compresses responses with an algorithm that you bring along.
 * @ingroup qbuem_middleware
 *
 * qbuem-stack needs no other libraries, so it has no gzip of its own. Write a class around the
 * library of your choice:
 *
 * @code
 * class Gzip : public IBodyEncoder {
 *   bool encode(std::string_view src, std::string &dst) noexcept override; // with zlib
 *   std::string_view encoding_name() const noexcept override { return "gzip"; }
 *   std::string_view accept_token() const noexcept override { return "gzip"; }
 * };
 *
 * Gzip gzip;
 * app.use_async(compress(gzip));
 * @endcode
 *
 * Compressing takes time on the thread that serves the other connections as well: tens of
 * microseconds for 10 KB with gzip. It pays on slow networks. A proxy in front can do it instead.
 *
 * @warning Do not compress pages that have both a secret and text from the request in them: the
 *          length then tells the secret, letter by letter (BREACH).
 */

#include <string>
#include <string_view>
#include <utility>

#include <qbuem/core/task.hpp>
#include <qbuem/http/request.hpp>
#include <qbuem/http/response.hpp>
#include <qbuem/http/router.hpp>
#include <qbuem/middleware/header_list.hpp>

namespace qbuem::middleware {

/** @brief A compression algorithm. Is used by several threads at the same time. */
class IBodyEncoder {
public:
  IBodyEncoder() = default;
  IBodyEncoder(const IBodyEncoder &) = default;
  IBodyEncoder(IBodyEncoder &&) = default;
  IBodyEncoder &operator=(const IBodyEncoder &) = default;
  IBodyEncoder &operator=(IBodyEncoder &&) = default;
  virtual ~IBodyEncoder() = default;

  /** @brief Put @p src into @p dst. If it returns false, the response stays as it is. */
  virtual bool encode(std::string_view src, std::string &dst) noexcept = 0;

  /** @brief For `Content-Encoding`: "gzip", "br", "zstd", ... */
  virtual std::string_view encoding_name() const noexcept = 0;

  /** @brief What to look for in `Accept-Encoding`; usually the same. */
  virtual std::string_view accept_token() const noexcept = 0;
};

/** @brief Is it worth trying to compress a body of this `Content-Type`? */
[[nodiscard]] inline bool is_compressible(std::string_view content_type) noexcept {
  const std::string_view type = media_type(content_type);
  const auto starts = [type](std::string_view s) {
    return type.size() >= s.size() && ascii_iequals(type.substr(0, s.size()), s);
  };
  const auto ends = [type](std::string_view s) {
    return type.size() >= s.size() && ascii_iequals(type.substr(type.size() - s.size()), s);
  };
  if (starts("text/"))
    return !ascii_iequals(type, "text/event-stream");
  return ends("+json") || ends("+xml") || ascii_iequals(type, "application/json") ||
         ascii_iequals(type, "application/xml") || ascii_iequals(type, "application/javascript") ||
         ascii_iequals(type, "application/wasm");
}

/**
 * @brief Compress the body of a finished response, if the client can read that and it pays.
 *
 * It is left alone if it is shorter than @p min_size, does not get shorter, is not text, is
 * encoded already, is a file or in chunks, is a part of something (206), or says `no-transform`.
 */
inline void compress_response(IBodyEncoder &encoder, const Request &req, Response &res,
                              size_t min_size = 256) {
  const std::string_view body = res.get_body();
  if (body.size() < min_size || res.is_chunked() || res.is_streamed() || res.has_sendfile() ||
      !res.may_have_body() || res.status_code() == 206 ||
      !res.get_header("Content-Encoding").empty() ||
      !is_compressible(res.get_header("Content-Type")) ||
      header_has_token(res.get_header("Cache-Control"), "no-transform"))
    return;
  add_vary(res, "Accept-Encoding"); // others would get another body
  if (!accepts_encoding(req.header("Accept-Encoding"), encoder.accept_token()))
    return;

  // Changes places with the body, so there are always two strings that have the memory already.
  static thread_local std::string spare;
  std::string encoded = std::exchange(spare, {}); // the encoder might come here as well
  encoded.clear();
  const bool is_better = encoder.encode(body, encoded) && encoded.size() < body.size();
  if (is_better) {
    // A strong tag promises the same bytes, and these are others.
    if (const std::string_view tag = res.get_header("ETag"); !tag.empty() && !tag.starts_with("W/"))
      res.header("ETag", "W/" + std::string(tag));
    res.header("Content-Encoding", encoder.encoding_name()).swap_body(encoded);
  }
  if (encoded.capacity() <= size_t{64} * 1024) spare = std::move(encoded);
}

/**
 * @brief Middleware that compresses what the handlers answer, see `compress_response()`.
 *
 * For `App::use_async()`: it has to come back after the handler.
 *
 * @param encoder  Must live longer than the App.
 * @param min_size Shorter bodies are left alone.
 */
[[nodiscard]] inline AsyncMiddleware compress(IBodyEncoder &encoder, size_t min_size = 256) {
  return [&encoder, min_size](const Request &req, Response &res, NextFn next) -> Step<bool> {
    auto rest = next();
    if (!rest.start())
      return [](Step<void> r, IBodyEncoder &e, const Request &rq, Response &rs, size_t least) -> Task<bool> {
        co_await r;
        compress_response(e, rq, rs, least);
        co_return true;
      }(std::move(rest), encoder, req, res, min_size);
    rest.await_resume();
    compress_response(encoder, req, res, min_size);
    return true;
  };
}

} // namespace qbuem::middleware
