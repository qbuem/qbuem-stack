/**
 * @file tests/http/grpc_test.cpp
 * @brief gRPC services spoken to over a real HTTP/2 connection.
 */

#include "http2_client.hpp"

#include <qbuem/grpc/grpc.hpp>

#include <chrono>
#include <thread>

using namespace h2test;
using namespace std::chrono_literals;
namespace grpc = qbuem::grpc;

namespace {

/// A message with a codec of its own, which can refuse.
struct Number {
  int value = 0;
};

std::string message(std::string_view payload, char flag = 0) {
  return flag + u32(static_cast<uint32_t>(payload.size())) + std::string(payload);
}

} // namespace

template <>
struct qbuem::grpc::Codec<Number> {
  static bool encode(const Number &n, std::string &out) {
    out += std::to_string(n.value);
    return n.value != 66666;
  }
  static bool decode(std::string_view in, Number &n) {
    return std::from_chars(in.data(), in.data() + in.size(), n.value).ptr == in.data() + in.size();
  }
};

namespace {

using grpc::Code;
using grpc::Outcome;
using grpc::Status;

class Grpc : public testing::TestWithParam<std::pair<std::string, ReactorKind>> {
protected:
  Grpc() : app(1, GetParam().second) {
    app.set_signal_handling(false);
    grpc::Service(app, "test.Maths", {.max_message = 1000})
        .unary<Number, Number>("Double", [](const Number &n, grpc::Call &call) -> Task<Outcome<Number>> {
          if (n.value < 0) co_return std::unexpected(Status(Code::InvalidArgument, "negative: 100% wrong\n\xc3\xa4"));
          if (n.value == 13) throw std::runtime_error("secret");
          if (n.value == 14) co_return std::unexpected(Status{}); // nonsense
          if (n.value == 99) co_await sleep(60);
          call.add_metadata("x-seen", call.metadata("x-sent"));
          call.add_trailer("x-end", "1");
          co_return Number{n.value * 2};
        })
        .unary<Number, Number>("DoubleNow", [this](const Number &n, grpc::Call &call) -> Outcome<Number> {
          ++calls;
          if (n.value < 0) return std::unexpected(Status(Code::InvalidArgument, "negative"));
          if (n.value == 13) throw std::runtime_error("secret");
          if (n.value == 14) return std::unexpected(Status{});
          if (n.value == 15) throw 42; // NOLINT(hicpp-exception-baseclass)
          if (n.value == 99) std::this_thread::sleep_for(60ms);
          call.add_metadata("x-seen", call.metadata("x-sent"));
          return Number{n.value * 2};
        })
        .unary<Number, Number>("Left", [](const Number &, grpc::Call &call) -> Outcome<Number> { // ms, and what was sent
          const auto until = call.deadline();
          if (!until) return Number{-1};
          EXPECT_EQ(call.request().header("te"), "trailers");
          return Number{static_cast<int>(std::chrono::ceil<std::chrono::seconds>(*until - std::chrono::steady_clock::now()).count())};
        })
        .server_stream<Number, Number>("First", [](const Number &n, grpc::Writer<Number> &out) -> Step<Status> {
          if (n.value == 0) return Status(Code::NotFound);
          return [](Number first, grpc::Writer<Number> &to) -> Task<Status> {
            (void)co_await to.write(first);
            co_return Status{};
          }(n, out);
        })
        .server_stream<Number, Number>("Count", [](const Number &n, grpc::Writer<Number> &out) -> Task<Status> {
          for (int i = 1; i <= n.value; ++i)
            if (!co_await out.write(Number{i})) co_return Status(Code::Cancelled);
          co_return Status{};
        })
        .client_stream<Number, Number>("Sum", [](grpc::Reader<Number> &in) -> Task<Outcome<Number>> {
          Number sum;
          while (const auto n = co_await in.read()) sum.value += n->value;
          co_return sum;
        })
        .bidi<std::string, std::string>("Echo", [this](grpc::Reader<std::string> &in, grpc::Writer<std::string> &out) -> Task<Status> {
          while (const auto s = co_await in.read())
            if (!co_await out.write("<" + *s + ">")) break;
          if (in.call().is_cancelled()) ++cancelled;
          co_return Status(Code::Ok);
        });
    thread = std::thread([this] { EXPECT_TRUE(app.listen(0)); });
    while (app.port() == 0) std::this_thread::sleep_for(1ms);
  }
  ~Grpc() override {
    app.stop();
    thread.join();
    EXPECT_EQ(app.snapshot_metrics().active_connections, 0U);
  }

  static Fields head(const std::string &method, const Fields &more = {}) {
    return with(with(get("/test.Maths/" + method, "POST"), {{"content-type", "application/grpc"}, {"te", "trailers"}}), more);
  }
  /// "status message|body"
  static std::string result(const Answer &a) {
    const auto of = [&](const char *name) {
      for (const auto &[n, v] : a.trailers)
        if (n == name) return v;
      return std::string();
    };
    return of("grpc-status") + " " + of("grpc-message") + "|" + a.body;
  }
  std::string call(const std::string &method, const std::string &body, const Fields &more = {}) {
    Client c(app.port());
    const Answer a = c.ask(head(method, more), body);
    EXPECT_EQ(a[":status"], "200");
    EXPECT_EQ(a["content-type"], "application/grpc");
    return result(a);
  }

  std::atomic<int> cancelled{0};
  std::atomic<int> calls{0};
  App app;
  std::thread thread;
};

} // namespace

INSTANTIATE_TEST_SUITE_P(Reactors, Grpc, testing::ValuesIn(kinds()), [](const auto &i) { return i.param.first; });

TEST_P(Grpc, Unary) {
  Client c(app.port());
  const Answer a = c.ask(head("Double", {{"x-sent", "me"}}), message("21"));
  EXPECT_EQ(result(a), "0 |" + message("42"));
  EXPECT_EQ(a["x-seen"], "me");
  EXPECT_EQ(a.trailers.front(), (std::pair<std::string, std::string>("x-end", "1")));
  EXPECT_EQ(call("Double", message("-1")), "3 negative: 100%25 wrong%0A%C3%A4|");
  EXPECT_EQ(call("Double", message("13")), "2 the method has failed|"); // and nothing about the exception
  EXPECT_EQ(call("Double", message("14")), "2 the method has failed|");
  EXPECT_EQ(c.ask(head("Nothing"), message("1"))[":status"], "404"); // UNIMPLEMENTED for clients
}

TEST_P(Grpc, BadMessages) {
  EXPECT_EQ(call("DoubleNow", message("15")), "2 the method has failed|");
  EXPECT_EQ(call("Double", message("x")), "13 message cannot be decoded|");
  EXPECT_EQ(call("Double", message("33333")), "13 message cannot be encoded|");
  EXPECT_EQ(call("Double", message("1") + message("2")), "13 more than one request message|");
  EXPECT_EQ(call("Double", message("1").substr(0, 5)), "13 the last message is incomplete|");
  EXPECT_EQ(call("Double", "abc"), "13 the last message is incomplete|");
  EXPECT_EQ(call("Double", message("1", 1)), "12 compressed messages are not supported|");
  EXPECT_EQ(call("Double", message(std::string(1001, '1'))), "8 message is too large|");
  EXPECT_EQ(call("Sum", message("1") + message("x")), "13 message cannot be decoded|"); // not a sum of 1
  EXPECT_EQ(call("Echo", message(std::string(999, 'x'))), "8 message is too large|");   // with < and >
  Client c(app.port());
  EXPECT_EQ(result(c.wait(c.send(head("Double")))), "13 no request message|");
  EXPECT_EQ(c.ask(get("/test.Maths/Double", "POST"), "{}")[":status"], "415");
}

// The same, whether the method can wait or not, and whether its message comes at once or in pieces.
TEST_P(Grpc, MethodsThatNeverWait) {
  Client c(app.port());
  const Answer a = c.ask(head("DoubleNow", {{"x-sent", "me"}}), message("21"));
  EXPECT_EQ(result(a), "0 |" + message("42"));
  EXPECT_EQ(a["x-seen"], "me");
  EXPECT_EQ(call("DoubleNow", message("-1")), "3 negative|");
  EXPECT_EQ(call("DoubleNow", message("13")), "2 the method has failed|");
  EXPECT_EQ(call("DoubleNow", message("14")), "2 the method has failed|");
  EXPECT_EQ(call("DoubleNow", message("33333")), "13 message cannot be encoded|");
  EXPECT_EQ(call("DoubleNow", message("99"), {{"grpc-timeout", "20m"}}), "4 the method took too long|");
  const int before = calls;
  EXPECT_EQ(call("DoubleNow", message("x")), "13 message cannot be decoded|");
  EXPECT_EQ(call("DoubleNow", message("1") + message("2")), "13 more than one request message|");
  EXPECT_EQ(call("DoubleNow", "abc"), "13 the last message is incomplete|");
  EXPECT_EQ(call("DoubleNow", message("1", 1)), "12 compressed messages are not supported|");
  EXPECT_EQ(result(c.wait(c.send(head("DoubleNow")))), "13 no request message|");
  EXPECT_EQ(calls, before);

  const std::string body = message("1234");
  for (size_t at = 0; at <= body.size(); ++at) {
    const uint32_t id = c.send(head("DoubleNow"), false);
    c.put(frame(kData, 0, id, std::string_view(body).substr(0, at)));
    std::this_thread::sleep_for(1ms);
    c.put(frame(kData, kEnd, id, std::string_view(body).substr(at)));
    EXPECT_EQ(result(c.wait(id)), "0 |" + message("2468")) << at;
  }
  EXPECT_EQ(call("First", message("5")), "0 |" + message("5"));
  EXPECT_EQ(call("First", message("0")), "5 |");
}

// The stream is over before the method has begun.
TEST_P(Grpc, TakenBackAtOnce) {
  Client c(app.port());
  for (int i = 0; i < 100; ++i) {
    std::string all; // in one piece
    uint32_t id = 0;
    for (int k = 0; k < 10; ++k) {
      all += c.request(head(k % 2 == 0 ? "DoubleNow" : "Echo"), id);
      all += frame(kReset, 0, id, u32(8));
    }
    c.put(all);
    ASSERT_EQ(result(c.ask(head("DoubleNow"), message("1"))), "0 |" + message("2"));
  }
}

// So many at once that the thread would like to do something else in between. But what has arrived is not waited for.
TEST_P(Grpc, ManyAtOnce) {
  Client c(app.port());
  std::string all;
  std::vector<uint32_t> ids;
  for (int k = 0; k < 100; ++k) {
    uint32_t id = 0;
    all += c.request(head("DoubleNow"), id);
    all += frame(kData, kEnd, id, message(std::to_string(k)));
    ids.push_back(id);
  }
  c.put(all);
  for (size_t k = 0; k < ids.size(); ++k) EXPECT_EQ(result(c.wait(ids[k])), k >= 13 && k <= 15 ? "2 the method has failed|" : "0 |" + message(std::to_string(2 * k)));
}

TEST_P(Grpc, Streams) {
  EXPECT_EQ(call("Count", message("3")), "0 |" + message("1") + message("2") + message("3"));
  EXPECT_EQ(call("Count", message("0")), "0 |");
  std::string all;
  for (int i = 1; i <= 1000; ++i) all += message(std::to_string(i));
  EXPECT_EQ(call("Sum", all), "0 |" + message("500500"));
  // More than any window. Every message arrives, in order.
  std::string expected;
  for (int i = 1; i <= 30'000; ++i) expected += message(std::to_string(i));
  const std::string got = call("Count", message("30000"));
  EXPECT_EQ(got.size(), expected.size() + 3);
  EXPECT_EQ(std::ranges::mismatch(got, "0 |" + expected).in1 - got.begin(), static_cast<ptrdiff_t>(got.size()));
}

TEST_P(Grpc, MessagesCutAnywhere) {
  const std::string body = message("ab") + message("") + message(std::string(300, 'c'));
  const std::string expected = message("<ab>") + message("<>") + message("<" + std::string(300, 'c') + ">");
  Client c(app.port());
  for (size_t cut = 1; cut < 40; ++cut) {
    const uint32_t id = c.send(head("Echo"), false);
    for (size_t at = 0; at < body.size(); at += cut) {
      c.put(frame(kData, 0, id, std::string_view(body).substr(at, cut)));
      if (at / cut % 7 == 0) c.put(frame(kWindow, 0, 0, u32(1))); // also separate reads for the server
    }
    c.put(frame(kData, kEnd, id));
    EXPECT_EQ(result(c.wait(id)), "0 |" + expected) << cut;
  }
}

TEST_P(Grpc, BothSidesTalkInTurns) {
  Client c(app.port());
  const uint32_t id = c.send(head("Echo"), false);
  std::string expected;
  for (int i = 0; i < 50; ++i) {
    c.put(frame(kData, 0, id, message(std::to_string(i))));
    expected += message("<" + std::to_string(i) + ">");
    while (c.answers[id].body.size() < expected.size() && c.step()) {}
    ASSERT_EQ(c.answers[id].body, expected);
  }
  // Taken back in the middle.
  c.put(frame(kReset, 0, id, u32(8)));
  for (int i = 0; i < 200 && cancelled == 0; ++i) std::this_thread::sleep_for(5ms);
  EXPECT_EQ(cancelled, 1);
}

TEST_P(Grpc, Deadline) {
  EXPECT_EQ(call("Double", message("99"), {{"grpc-timeout", "20m"}}), "4 the method took too long|");
  EXPECT_EQ(call("Double", message("99"), {{"grpc-timeout", "20S"}}), "0 |" + message("198"));
  using T = grpc::Call;
  EXPECT_EQ(T::parse_timeout("1H"), 1h);
  EXPECT_EQ(T::parse_timeout("99999999n"), 99999999ns);
  EXPECT_GT(T::parse_timeout("99999999H"), 24h * 365);
  for (const char *bad : {"", "5", "m", "123456789m", "-1m", "1x", "1 m"}) EXPECT_FALSE(T::parse_timeout(bad)) << bad;
}

TEST_P(Grpc, WhatAMethodKnowsOfItsCall) {
  EXPECT_EQ(call("Left", message("1")), "0 |" + message("-1"));
  EXPECT_EQ(call("Left", message("1"), {{"grpc-timeout", "50S"}}), "0 |" + message("50"));
}

TEST_P(Grpc, OnlyWithHttp2) {
  const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  sockaddr_in a{};
  a.sin_family = AF_INET;
  a.sin_port = htons(app.port());
  a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  ASSERT_EQ(::connect(fd, reinterpret_cast<sockaddr *>(&a), sizeof(a)), 0);
  constexpr std::string_view ask = "POST /test.Maths/Double HTTP/1.1\r\nHost: x\r\nContent-Type: application/grpc\r\n"
                                   "Content-Length: 0\r\nConnection: close\r\n\r\n";
  ASSERT_EQ(::send(fd, ask.data(), ask.size(), 0), static_cast<ssize_t>(ask.size()));
  std::string got;
  std::array<char, 512> part{};
  for (ssize_t n = 0; (n = ::read(fd, part.data(), part.size())) > 0;) got.append(part.data(), static_cast<size_t>(n));
  ::close(fd);
  EXPECT_TRUE(got.starts_with("HTTP/1.1 505 ")) << got;
}
