/**
 * @file wrong_bit_test.cpp
 * @brief One wrong bit in what the library says for itself: each of them, one after the other.
 *
 * TCP finds almost all wrong bits, and not all. One in a length must not make a connection wait for bytes that nobody sends,
 * and one in the number of a question must not give the answer to somebody else.
 */

#include "msg_link_test.hpp"

#include <arpa/inet.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <csignal>
#include <cstdio>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

using namespace link_test;

namespace bits {
struct Turn {
  using Answer = std::string;
  std::string text;
};
struct Picture {
  using Answer = Blob;
  Blob bytes;
};
using Api = Protocol<Turn, Picture>;
} // namespace bits

namespace {
struct Back {
  static std::string on(bits::Turn &m) { return std::move(m.text); }
  static Blob on(bits::Picture &m) { return m.bytes; }
};

#ifdef MSG_NOSIGNAL
constexpr int kNoSignal = MSG_NOSIGNAL;
#else
constexpr int kNoSignal = 0; // see SIGPIPE below
#endif
/// Between a client and a server at 127.0.0.1. Changes one bit, once.
class OneBit {
public:
  explicit OneBit(uint16_t server) : server_(server) {
#ifdef __APPLE__
    std::signal(SIGPIPE, SIG_IGN);
#endif
    listener_ = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in a = here(0);
    EXPECT_EQ(::bind(listener_, reinterpret_cast<sockaddr *>(&a), sizeof(a)), 0);
    EXPECT_EQ(::listen(listener_, 16), 0);
    socklen_t n = sizeof(a);
    (void)::getsockname(listener_, reinterpret_cast<sockaddr *>(&a), &n);
    port = ntohs(a.sin_port);
    thread_ = std::thread([this] { run(); });
  }
  OneBit(const OneBit &) = delete;
  OneBit &operator=(const OneBit &) = delete;
  ~OneBit() {
    is_over_ = true;
    thread_.join();
    ::close(listener_);
  }
  /// Of the next bytes in that direction. A read begins with a frame if nothing is under way.
  void change(bool to_server, int bit, bool in_a_lane = false) {
    in_a_lane_ = in_a_lane;
    to_server_ = to_server;
    bit_ = bit;
  }
  [[nodiscard]] bool has_changed() const { return bit_ < 0; }
  uint16_t port = 0;
  std::atomic<int> connections{0};

private:
  static sockaddr_in here(uint16_t port) {
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = htons(port);
    return a;
  }
  void run() {
    std::vector<pollfd> fds{{.fd = listener_, .events = POLLIN, .revents = 0}}; // and then pairs
    std::vector<int> kinds; // of the pairs. -1: nothing has come yet
    std::array<char, 16384> bytes{};
    while (!is_over_) {
      if (::poll(fds.data(), static_cast<nfds_t>(fds.size()), 10) <= 0) continue;
      for (size_t i = 1; i < fds.size(); ++i) {
        if (fds[i].revents == 0) continue;
        const size_t other = ((i - 1) ^ 1U) + 1;
        const ssize_t n = ::recv(fds[i].fd, bytes.data(), bytes.size(), 0);
        if (n < 0 && errno == EINTR) continue;
        const int bit = bit_;
        const size_t pair = (i - 1) / 2;
        const bool is_first = i % 2 == 1 && kinds[pair] < 0;
        if (is_first && n > 12) kinds[pair] = bytes[12]; // Hello::kind
        if (n > 0 && bit >= 0 && (kinds[pair] == 2 && !is_first) == in_a_lane_ && (i % 2 == 1) == to_server_ && n > bit / 8) {
          bytes[static_cast<size_t>(bit) / 8] = static_cast<char>(bytes[static_cast<size_t>(bit) / 8] ^ (1 << (bit % 8)));
          bit_ = -1;
        }
        if (n > 0 && ::send(fds[other].fd, bytes.data(), static_cast<size_t>(n), kNoSignal) == n) continue;
        const size_t first = std::min(i, other);
        ::close(fds[first].fd);
        ::close(fds[first + 1].fd);
        fds.erase(fds.begin() + static_cast<ptrdiff_t>(first), fds.begin() + static_cast<ptrdiff_t>(first) + 2);
        kinds.erase(kinds.begin() + static_cast<ptrdiff_t>(pair));
        break;
      }
      if (fds[0].revents == 0) continue;
      const int client = ::accept(listener_, nullptr, nullptr);
      if (client < 0) continue;
      const int server = ::socket(AF_INET, SOCK_STREAM, 0);
      const sockaddr_in a = here(server_);
      EXPECT_EQ(::connect(server, reinterpret_cast<const sockaddr *>(&a), sizeof(a)), 0);
      const int on = 1;
      for (const int fd : {client, server}) {
        (void)::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &on, sizeof(on));
        fds.push_back({.fd = fd, .events = POLLIN, .revents = 0});
      }
      kinds.push_back(-1);
      ++connections;
    }
    for (size_t i = 1; i < fds.size(); ++i) ::close(fds[i].fd);
  }

  uint16_t server_;
  int listener_ = -1;
  std::atomic<bool> is_over_{false}, to_server_{false}, in_a_lane_{false};
  std::atomic<int> bit_{-1};
  std::thread thread_;
};
} // namespace

class WrongBit : public testing::TestWithParam<int> {};
INSTANTIATE_TEST_SUITE_P(ToServer, WrongBit, testing::Values(1, 0));

namespace {
using Clock = std::chrono::steady_clock;
/// Much longer than what is allowed here, so that it cannot be what has helped.
const LinkOptions kOptions{.dead_after = 20s, .on_change = [](LinkChange, std::string_view) {}};
constexpr auto kLimit = 5s; // pauses before the link connects again are up to 1 s, because here it is lost all the time

struct Found {
  std::atomic<int> wrong{0}, unnoticed{0}, slow{0};
};
/// Each bit of so many, some at the same time, each part with a server, a network and a client of its own.
template <typename F>
void each_bit(int bits, F one) {
  constexpr int kParts = 8;
  std::vector<std::jthread> all;
  for (int part = 0; part < kParts; ++part)
    all.emplace_back([=] {
      ServerOf<bits::Api, Back> server("tcp:127.0.0.1:0", kOptions);
      OneBit network(static_cast<uint16_t>(server.door->port()));
      ClientOf<bits::Api> client("tcp:127.0.0.1:" + std::to_string(network.port), kOptions);
      for (int bit = part; bit < bits; bit += kParts) one(bit, network, client);
    });
}
template <typename Q>
bool works(ClientOf<bits::Api> &client, const Q &question, Clock::time_point until) {
  while (Clock::now() < until)
    if (client.to.ask_blocking(question, 200ms)) return true;
  return false;
}
} // namespace

TEST_P(WrongBit, InAHeader) {
  Found found;
  each_bit(128, [&](int bit, OneBit &network, ClientOf<bits::Api> &client) {
    if (!works(client, bits::Turn{"before"}, Clock::now() + 20s)) ++found.slow;
    const int before = network.connections;
    const auto begin = Clock::now();
    network.change(GetParam() == 1, bit);
    const std::string text = "of bit " + std::to_string(bit);
    const auto r = client.to.ask_blocking(bits::Turn{text}, 1s); // an error is right
    if (r && *r != text) ++found.wrong;
    if (!works(client, bits::Turn{"after"}, begin + kLimit)) ++found.slow;
    if (!network.has_changed() || network.connections == before) ++found.unnoticed;
  });
  EXPECT_EQ(found.wrong, 0);
  EXPECT_EQ(found.unnoticed, 0);
  EXPECT_EQ(found.slow, 0);
}

TEST_P(WrongBit, WhenAConnectionBegins) {
  Found found;
  each_bit(static_cast<int>(8 * sizeof(msg::detail::Hello)), [&](int bit, OneBit &network, ClientOf<bits::Api> & /*unused*/) {
    const int before = network.connections;
    network.change(GetParam() == 1, bit);
    ClientOf<bits::Api> client("tcp:127.0.0.1:" + std::to_string(network.port), kOptions);
    if (!works(client, bits::Turn{std::string(5000, 'x')}, Clock::now() + kLimit)) ++found.slow;
    if (!network.has_changed() || network.connections == before + 1) ++found.unnoticed;
  });
  EXPECT_EQ(found.unnoticed, 0);
  EXPECT_EQ(found.slow, 0);
}

TEST_P(WrongBit, InTheSizeOfABlob) {
  Found found;
  const Blob picture(std::vector<std::byte>(40'000, std::byte{7})); // small ones do not go through the lane
  each_bit(64, [&](int bit, OneBit &network, ClientOf<bits::Api> &client) {
    if (!works(client, bits::Picture{picture}, Clock::now() + 20s)) ++found.slow;
    const auto begin = Clock::now();
    network.change(GetParam() == 1, bit, true);
    const auto r = client.to.ask_blocking(bits::Picture{picture}, 1s);
    if (r && !std::ranges::equal(r->bytes(), picture.bytes())) ++found.wrong;
    if (!works(client, bits::Picture{picture}, begin + kLimit)) ++found.slow;
    if (!network.has_changed()) ++found.unnoticed;
  });
  EXPECT_EQ(found.wrong, 0);
  EXPECT_EQ(found.unnoticed, 0);
  EXPECT_EQ(found.slow, 0);
}

TEST(HeaderCheck, FindsOneWrongBitAndNearlyAllPairs) {
  using msg::detail::Frame;
  const Frame f{.size = 12345, .type = 0x0203, .kind = msg::detail::FrameKind::Ask, .priority = msg::detail::kWithBlobs | 2, .call = 77, .value = 1'000'000};
  using Words = std::array<uint64_t, 2>;
  Frame back = msg::detail::sealed(f);
  const Words good = std::bit_cast<Words>(back);
  ASSERT_TRUE(msg::detail::unseal(back));
  EXPECT_TRUE(std::bit_cast<Words>(back) == std::bit_cast<Words>(f));
  int not_found = 0;
  for (size_t a = 0; a < 128; ++a)
    for (size_t b = a; b < 128; ++b) {
      Words w = good;
      w[a / 64] ^= uint64_t{1} << a % 64;
      if (b != a) w[b / 64] ^= uint64_t{1} << b % 64;
      Frame g = std::bit_cast<Frame>(w);
      if (!msg::detail::unseal(g)) continue;
      EXPECT_TRUE(a != b);
      ++not_found;
    }
  EXPECT_LE(not_found, 1); // of 8128 pairs
  Frame zeros{};
  EXPECT_FALSE(msg::detail::unseal(zeros));
  for (const uint64_t size : {uint64_t{1}, uint64_t{1000}, uint64_t{1} << 30U, uint64_t{1} << 55U}) {
    const uint64_t s = msg::detail::sealed_size(size);
    EXPECT_EQ(msg::detail::unsealed_size(s), size);
    for (unsigned a = 0; a < 64; ++a) EXPECT_EQ(msg::detail::unsealed_size(s ^ uint64_t{1} << a), 0U);
  }
}
