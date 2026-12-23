// The server's side of HTTP/2 with a client that sends anything. The input is a list of frames,
// so that the fuzzer does not have to find out about lengths, or raw bytes.
#include <qbuem/http/http2.hpp>

#include <cstdlib>
#include <map>
#include <set>
#include <string>

using namespace qbuem;

namespace {

struct Server : Http2Events {
  Http2Session *session = nullptr;
  uint8_t mood = 0;
  std::map<Http2Stream *, std::string> open; // and what is being sent
  std::set<Http2Stream *> last; // that have got all of their data
  size_t held = 0;

  void require(bool ok) { if (!ok) std::abort(); }
  void on_header(Http2Stream &s) override {
    require(!open.contains(&s) && !s.closed);
    open[&s];
    size_t n = 0;
    for (const auto &f : s.fields) n += s.name(f).size() + s.value(f).size();
    if (!s.too_large && s.value(s.method) != "CONNECT") require(!s.value(s.path).empty());
    if (n % 7 == 3) return session->reset(s, Http2Error::Cancel);
    if (s.complete || mood % 5 == 0) answer(s);
  }
  void on_data(Http2Stream &s, std::span<const uint8_t> d) override {
    require(open.contains(&s) && !s.closed && !last.contains(&s) && !d.empty());
    if (s.complete) last.insert(&s);
    if (mood % 3 != 0) session->consumed(s, d.size());
    if (d[0] == 'R') session->reset(s, Http2Error::InternalError);
    else if (d[0] == 'A' && !answered(s)) answer(s); // as soon as it has the last, or before
  }
  void on_complete(Http2Stream &s) override {
    require(open.contains(&s) && !s.closed && s.complete);
    if (!answered(s)) answer(s);
  }
  void on_sent(Http2Stream &s) override {
    require(open.contains(&s) && !s.closed && !s.is_sending());
    if (s.is_ended()) return;
    if (++held % 4 == 0) return; // sent later, or never
    session->send(s, open[&s], held % 3 == 0);
  }
  void on_closed(Http2Stream &s) override {
    require(open.erase(&s) == 1 && s.closed);
    last.erase(&s);
    session->release(s);
  }
  static bool answered(const Http2Stream &s) { return s.user != nullptr; }
  void answer(Http2Stream &s) {
    s.user = this;
    open[&s].assign(size_t{mood} * 300, 'x');
    std::string b;
    HpackEncoder::status(b, 200);
    const bool only_header = mood % 4 == 1;
    session->send_header(s, b, only_header);
    if (only_header) return;
    std::string trailers;
    if (mood % 2 == 0) HpackEncoder::field(trailers, "a", "b");
    const bool end = mood % 6 != 0;
    session->send(s, open[&s], end, end ? trailers : std::string());
  }
};

// What a client would say about the output: whole frames, none too long.
void check(std::string_view out) {
  while (!out.empty()) {
    if (out.size() < 9) std::abort();
    const auto at = [&](size_t i) { return size_t{static_cast<uint8_t>(out[i])}; };
    const size_t n = at(0) << 16U | at(1) << 8U | at(2);
    if (n > 16384 || out.size() < 9 + n) std::abort();
    out.remove_prefix(9 + n);
  }
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
  if (size < 2) return 0;
  Server server;
  server.mood = data[0];
  const bool raw = (data[1] & 1U) != 0;
  Http2Session session(server, {.max_streams = 5, .max_header_bytes = 2000, .stream_window = 3000, .connection_window = 70'000});
  server.session = &session;
  std::string wire(Http2Session::kPreface);
  wire.append("\0\0\0\4\0\0\0\0\0", 9);
  data += 2;
  size -= 2;
  if (raw) {
    wire.append(reinterpret_cast<const char *>(data), size);
  } else {
    while (size >= 4) { // type, flags, stream, size
      const size_t n = std::min<size_t>(data[3], size - 4);
      const char head[9] = {0, 0, static_cast<char>(n), static_cast<char>(data[0] % 11), static_cast<char>(data[1]), 0, 0, 0, static_cast<char>(data[2] % 32)};
      wire.append(head, 9);
      wire.append(reinterpret_cast<const char *>(data) + 4, n);
      data += 4 + n;
      size -= 4 + n;
    }
  }
  // In pieces, and with a fill in between now and then.
  const size_t piece = 1 + size_t{server.mood} * 5;
  bool ok = true;
  std::string out;
  for (size_t at = 0; at < wire.size() && ok; at += piece) {
    const std::string part = wire.substr(at, piece); // so that reading beyond it is noticed
    ok = session.receive({reinterpret_cast<const uint8_t *>(part.data()), part.size()});
    if (at / piece % 3 == 0) session.fill(20'000);
    out += session.output();
    session.output().clear();
  }
  session.fill();
  out += session.output();
  check(out);
  session.abort();
  if (session.stream_count() != 0 || !server.open.empty()) std::abort();
  return 0;
}
