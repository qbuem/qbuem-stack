#pragma once

// A client for tests that speaks HTTP/2 in frames, and so can do everything wrong.

#include "test.hpp"

#include "blocking_io.hpp"
#include "reactor_kinds.hpp"

#include <qbuem/http/http2.hpp>
#include <qbuem/qbuem_stack.hpp>

#include <arpa/inet.h>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <map>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <string>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#include <utility>
#include <vector>

namespace h2test {

using namespace qbuem;

enum : uint8_t { kData = 0, kHeaders = 1, kPriority = 2, kReset = 3, kSettings = 4, kPing = 6, kGoAway = 7, kWindow = 8, kContinuation = 9 };
enum : uint8_t { kAck = 1, kEnd = 1, kEndHeaders = 4, kPadded = 8 };

inline std::string u32(uint32_t v) {
  return {static_cast<char>(v >> 24U), static_cast<char>(v >> 16U), static_cast<char>(v >> 8U), static_cast<char>(v)};
}
inline std::string frame(uint8_t type, uint8_t flags, uint32_t stream, std::string_view payload = {}) {
  std::string f = u32(static_cast<uint32_t>(payload.size())).substr(1);
  f += static_cast<char>(type);
  f += static_cast<char>(flags);
  f += u32(stream);
  return f += payload;
}
inline std::string setting(uint16_t id, uint32_t value) {
  return std::string{static_cast<char>(id >> 8U), static_cast<char>(id)} + u32(value);
}
using Fields = std::vector<std::pair<std::string, std::string>>;
inline std::string block(const Fields &fields) {
  std::string b;
  for (const auto &[n, v] : fields) {
    // By hand: HpackEncoder would make the names lower-case.
    b += '\0';
    b += static_cast<char>(n.size());
    b += n;
    if (v.size() < 127) {
      b += static_cast<char>(v.size());
    } else {
      size_t rest = v.size() - 127;
      b += '\x7f';
      for (; rest >= 128; rest >>= 7U) b += static_cast<char>(0x80U | (rest & 0x7FU));
      b += static_cast<char>(rest);
    }
    b += v;
  }
  return b;
}
inline Fields get(const std::string &path, const std::string &method = "GET") {
  return {{":method", method}, {":scheme", "http"}, {":path", path}, {":authority", "test"}};
}
inline Fields with(Fields f, const Fields &more) {
  f.insert(f.end(), more.begin(), more.end());
  return f;
}
inline const std::string kHello = std::string(Http2Session::kPreface) + frame(kSettings, 0, 0);

struct Frame {
  uint8_t type;
  uint8_t flags;
  uint32_t stream;
  std::string payload;
};
/// Take a frame off the front of `in`.
inline bool take(std::string &in, Frame &f) {
  const auto at = [&](size_t i) { return static_cast<uint32_t>(static_cast<uint8_t>(in[i])); };
  if (in.size() < 9) return false;
  const size_t n = at(0) << 16U | at(1) << 8U | at(2);
  if (in.size() < 9 + n) return false;
  f = {static_cast<uint8_t>(at(3)), static_cast<uint8_t>(at(4)), at(5) << 24U | at(6) << 16U | at(7) << 8U | at(8), in.substr(9, n)};
  in.erase(0, 9 + n);
  return true;
}
inline std::vector<Frame> frames(std::string bytes) {
  std::vector<Frame> all;
  for (Frame f; take(bytes, f);) all.push_back(f);
  EXPECT_TRUE(bytes.empty());
  return all;
}
inline uint32_t code_of(const Frame &f) {
  const size_t at = f.type == kGoAway ? 4 : 0;
  uint32_t v = 0;
  for (size_t i = 0; i < 4; ++i) v = v << 8U | static_cast<uint8_t>(f.payload[at + i]);
  return v;
}

struct Answer {
  Fields fields;
  Fields trailers;
  std::string body;
  int64_t reset = -1;
  bool ended = false;
  [[nodiscard]] std::string operator[](std::string_view name) const {
    for (const auto &[n, v] : fields)
      if (n == name) return v;
    return {};
  }
};

class Client {
public:
  /// @param in_parts Send the preface in small pieces, with a pause of so many milliseconds in between.
  explicit Client(uint16_t port, uint32_t window = 65535, int receive_buffer = 0, int in_parts = 0) {
    fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
    if (receive_buffer > 0) setsockopt(fd_, SOL_SOCKET, SO_RCVBUF, &receive_buffer, sizeof(receive_buffer));
    const int one = 1;
    setsockopt(fd_, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
#ifdef SO_NOSIGPIPE
    setsockopt(fd_, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
    const timeval tv{10, 0};
    setsockopt(fd_, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = htons(port);
    EXPECT_EQ(::connect(fd_, reinterpret_cast<sockaddr *>(&a), sizeof(a)), 0);
    std::string_view preface = Http2Session::kPreface;
    for (; in_parts > 0 && !preface.empty(); preface.remove_prefix(std::min<size_t>(preface.size(), 5))) {
      put(preface.substr(0, 5));
      ::usleep(static_cast<useconds_t>(in_parts) * 1000);
    }
    put(std::string(preface) + frame(kSettings, 0, 0, setting(4, window)));
  }
  ~Client() { close(); }
  Client(const Client &) = delete;
  Client &operator=(const Client &) = delete;
  void close() { if (fd_ >= 0) ::close(std::exchange(fd_, -1)); }

  void put(std::string_view s) {
    while (!s.empty()) {
      const ssize_t n = blocking_write(fd_, s.data(), s.size());
      if (n < 0 && errno == EINTR) continue;
      if (n <= 0) return;
      s.remove_prefix(static_cast<size_t>(n));
    }
  }
  /// The header of a request whose body follows, not sent.
  std::string request(const Fields &f, uint32_t &id) {
    id = std::exchange(next_, next_ + 2);
    return frame(kHeaders, kEndHeaders, id, block(f));
  }
  uint32_t send(const Fields &f, bool end = true) {
    const uint32_t id = std::exchange(next_, next_ + 2);
    put(frame(kHeaders, kEndHeaders | (end ? kEnd : 0), id, block(f)));
    return id;
  }
  /// Reads a frame and files it. False at the end of the connection.
  bool step() {
    Frame f;
    while (!take(in_, f)) {
      std::array<char, 65536> buf; // NOLINT
      const ssize_t n = blocking_read(fd_, buf.data(), buf.size());
      if (n < 0 && errno == EINTR) continue;
      if (n <= 0) {
        end_ = n == 0 ? "closed" : std::strerror(errno);
        end_ += " after " + std::to_string((std::chrono::steady_clock::now() - begun_) / std::chrono::milliseconds(1)) + " ms";
        return false;
      }
      in_.append(buf.data(), static_cast<size_t>(n));
    }
    Answer &a = answers[f.stream];
    switch (f.type) {
    case kHeaders: {
      std::string_view n;
      std::string_view v;
      decoder_.start({reinterpret_cast<const uint8_t *>(f.payload.data()), f.payload.size()});
      Fields fields;
      while (decoder_.next(n, v) == HpackDecoder::Step::Field) fields.emplace_back(n, v);
      (a.fields.empty() ? a.fields : a.trailers) = fields;
      break;
    }
    case kData:
      a.body += f.payload;
      if (!f.payload.empty() && give_back) {
        put(frame(kWindow, 0, 0, u32(static_cast<uint32_t>(f.payload.size()))));
        if ((f.flags & kEnd) == 0) put(frame(kWindow, 0, f.stream, u32(static_cast<uint32_t>(f.payload.size()))));
      }
      break;
    case kReset: a.reset = code_of(f); a.ended = true; break;
    case kPing:
      if ((f.flags & kAck) == 0) {
        ++pings;
        if (answer_pings) put(frame(kPing, kAck, 0, f.payload));
      }
      return true;
    case kGoAway: went_away = code_of(f); break;
    case kSettings: if ((f.flags & kAck) == 0) put(frame(kSettings, kAck, 0)); return true;
    default: return true;
    }
    if (f.type != kReset && (f.flags & kEnd) != 0) a.ended = true;
    return true;
  }
  Answer wait(uint32_t id) {
    while (!answers[id].ended && step()) {}
    EXPECT_TRUE(answers[id].ended || age() >= patience) << "stream " << id << ", GOAWAY " << went_away << ", " << end_;
    return answers[id];
  }
  Answer ask(const Fields &f, const std::string &body = {}) {
    const uint32_t id = send(f, body.empty());
    for (size_t at = 0; at < body.size(); at += 16384)
      put(frame(kData, at + 16384 >= body.size() ? kEnd : 0, id, std::string_view(body).substr(at, 16384)));
    return wait(id);
  }

  [[nodiscard]] std::chrono::milliseconds age() const {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - begun_);
  }

  std::map<uint32_t, Answer> answers;
  int64_t went_away = -1;
  bool give_back = true;
  std::chrono::milliseconds patience = std::chrono::hours(1); ///< Of the server. Later it may end the connection.
  bool answer_pings = false;
  int pings = 0;

private:
  std::chrono::steady_clock::time_point begun_ = std::chrono::steady_clock::now();
  std::string end_ = "open"; ///< How the connection ended.
  int fd_ = -1;
  uint32_t next_ = 1;
  std::string in_;
  HpackDecoder decoder_;
};

} // namespace h2test
