#pragma once

/**
 * @file qbuem/http/response_parser.hpp
 * @brief Responses of HTTP/1.x servers: what they consist of, and how to read them.
 * @ingroup qbuem_http
 */

#include <qbuem/common.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace qbuem {

/** @brief The response to a request made with `fetch()`. */
class FetchResponse {
public:
  /// Such as 200.
  [[nodiscard]] int status() const noexcept { return status_; }
  /** @brief Whether the status is 2xx. */
  [[nodiscard]] bool ok() const noexcept { return status_ >= 200 && status_ < 300; }

  /** @brief The first field with that name, in any case; empty if there is none. Valid as long as this object. */
  [[nodiscard]] std::string_view header(std::string_view name) const noexcept;
  /** @brief All fields as `{name, value}`, in their order. There may be several `Set-Cookie`. */
  [[nodiscard]] std::vector<std::pair<std::string_view, std::string_view>> headers() const;

  /// The body. Valid as long as this object.
  [[nodiscard]] std::string_view body() const noexcept { return rest(where_.body); }
  /** @brief The body as a string of its own. The fields are gone then. */
  [[nodiscard]] std::string take_body() && noexcept {
    text_.erase(0, std::exchange(where_, {}).body);
    more_.clear();
    return std::move(text_);
  }

private:
  friend class ResponseParser;
  struct Field {
    uint32_t name, name_size, value, value_size; // in text_
  };
  /// Positions in text_. Empty after a move, like that.
  struct Positions {
    Positions() = default;
    Positions(const Positions &) = default;
    Positions(Positions &&o) noexcept : body(std::exchange(o.body, 0)), count(std::exchange(o.count, 0)), first(o.first) {}
    Positions &operator=(const Positions &) = default;
    Positions &operator=(Positions &&o) noexcept {
      *this = std::as_const(o);
      if (&o != this) o.body = o.count = 0;
      return *this;
    }
    ~Positions() = default;

    size_t body = 0;  // where it starts
    size_t count = 0; // of fields
    std::array<Field, 16> first; // the others are in more_
  };
  [[nodiscard]] std::string_view rest(size_t at) const noexcept { return {text_.data() + at, text_.size() - at}; }
  [[nodiscard]] std::string_view name(const Field &f) const noexcept { return {text_.data() + f.name, f.name_size}; }
  [[nodiscard]] std::string_view value(const Field &f) const noexcept { return {text_.data() + f.value, f.value_size}; }
  [[nodiscard]] const Field &field(size_t i) const noexcept {
    return i < where_.first.size() ? where_.first[i] : more_[i - where_.first.size()];
  }
  void add(const Field &f) {
    if (where_.count < where_.first.size()) where_.first[where_.count] = f;
    else more_.push_back(f);
    ++where_.count;
  }

  int status_ = 0;
  std::string text_; // the header, and right behind it the body: one piece of memory
  Positions where_;
  std::vector<Field> more_;
};

/**
 * @brief Reads one response from pieces of any size, each only once.
 *
 * As strict as `HttpParser`: a response whose end could be seen differently is an error, and so is
 * one that ends too early.
 */
class ResponseParser {
public:
  /** @brief Limit of the header: 64 KiB. Also of informational responses (1xx) and trailers. */
  static constexpr size_t kMaxHead = 64 * 1024;

  /**
   * @param into Filled in. Must outlive this object.
   * @param to_head The request was HEAD: there is no body, whatever the header says.
   */
  ResponseParser(FetchResponse &into, bool to_head, size_t max_body) noexcept
      : out_(&into), to_head_(to_head), max_body_(max_body) {}

  /** @brief More has arrived. `errc::protocol_error`, or `errc::message_size` if it is too large. */
  std::error_code feed(std::string_view data);
  /** @brief The server has closed the connection. `errc::connection_reset` if something is missing. */
  std::error_code end() noexcept;

  /// Has anything arrived?
  [[nodiscard]] bool started() const noexcept { return started_; }
  /// Is the whole response there?
  [[nodiscard]] bool complete() const noexcept { return state_ == State::Complete; }
  /** @brief When complete: whether the connection can be used for another request. */
  [[nodiscard]] bool reusable() const noexcept { return complete() && reusable_; }

private:
  enum class State : uint8_t { Head, Body, ToTheEnd, ChunkSize, Chunk, ChunkEnd, Trailer, Complete };

  std::error_code head(std::string_view &data);
  std::error_code read_head(std::string_view h, size_t behind);
  std::error_code append(std::string_view &data);
  std::error_code line(std::string_view &data);

  FetchResponse *out_;
  bool to_head_;
  bool started_ = false;
  bool reusable_ = false;
  State state_ = State::Head;
  size_t max_body_;
  size_t head_bytes_ = 0; // of this and of informational responses, and of trailers
  size_t left_ = 0;       // of the body or the chunk
  std::string line_;      // of a chunked body, while it is not complete
};

} // namespace qbuem
