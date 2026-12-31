// The small parts of which many others are made: what they promise, against the plain way to do the same.

#include "test.hpp"

#include <qbuem/config/config_manager.hpp>
#include <qbuem/core/bytes.hpp>
#include <qbuem/core/error.hpp>
#include <qbuem/core/fd.hpp>
#include <qbuem/core/growing_pause.hpp>
#include <qbuem/core/text.hpp>
#include <qbuem/shm/shm_wait.hpp>
#include <qbuem/tracing/trace_context.hpp>

#include <array>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <limits>
#include <string>
#include <unistd.h>

using namespace qbuem;
using namespace std::chrono_literals;

namespace {

bool is_open(int fd) { return ::fcntl(fd, F_GETFD) != -1; }
int new_file() { return ::open("/dev/null", O_RDONLY | O_CLOEXEC); }

TEST(Fd, ClosesOnce) {
  const int a = new_file();
  const int b = new_file();
  {
    detail::Fd one(a);
    detail::Fd two(std::move(one));
    EXPECT_EQ(two.get(), a);
    EXPECT_TRUE(is_open(a));
    two = detail::Fd(b); // the one before is gone at once
    EXPECT_FALSE(is_open(a));
    EXPECT_EQ(two.get(), b);
  }
  EXPECT_FALSE(is_open(b));
}

TEST(Fd, ReleaseKeepsItOpen) {
  int c = -1;
  {
    detail::Fd one(new_file());
    c = one.release();
    EXPECT_EQ(one.get(), -1);
  }
  EXPECT_TRUE(is_open(c));
  ::close(c);
}

TEST(Errors, SayWhatTheSystemSaid) {
  errno = ENOSPC;
  const Result<int> r = detail::system_failure();
  EXPECT_EQ(r.error(), std::errc::no_space_on_device);
  EXPECT_EQ(r.error().category(), std::system_category());
  const Result<int> s = detail::failed(std::errc::timed_out);
  EXPECT_EQ(s.error(), std::errc::timed_out);
}

TEST(Bytes, OrderAndNoAlignment) {
  for (size_t at = 0; at < 8; ++at) {
    std::array<uint8_t, 16> b{};
    detail::store<std::endian::big>(&b[at], uint32_t{0x01020304});
    EXPECT_EQ(b[at], 1);
    EXPECT_EQ(b[at + 3], 4);
    EXPECT_EQ((detail::load<uint32_t, std::endian::big>(&b[at])), 0x01020304U);
    EXPECT_EQ((detail::load<uint32_t, std::endian::little>(&b[at])), 0x04030201U);
    detail::store<std::endian::little>(&b[at], uint64_t{0x0102030405060708});
    EXPECT_EQ(b[at], 8);
    EXPECT_EQ((detail::load<uint64_t, std::endian::little>(&b[at])), 0x0102030405060708U);
  }
}

TEST(Bytes, HexOfEveryByte) {
  for (int i = 0; i < 256; ++i) {
    std::array<char, 3> plain{};
    std::snprintf(plain.data(), plain.size(), "%02x", static_cast<unsigned>(i));
    std::string s;
    detail::append_hex(s, static_cast<uint8_t>(i));
    EXPECT_EQ(s, plain.data());
    const auto c = static_cast<char>(i);
    const bool is_digit = i < 128 && std::isxdigit(i) != 0;
    EXPECT_EQ(detail::hex_digit(c) >= 0, is_digit);
    if (is_digit) EXPECT_EQ(detail::hex_digit(c), static_cast<int>(std::strtol(std::string(1, c).c_str(), nullptr, 16)));
  }
}

// W3C: a traceparent has small letters only. The shared hex_digit() takes both.
TEST(Bytes, TraceIdsHaveNoCapitals) {
  tracing::TraceId id;
  EXPECT_TRUE(id.from_hex("0af7651916cd43dd8448eb211c80319c"));
  EXPECT_FALSE(id.from_hex("0AF7651916cd43dd8448eb211c80319c"));
}

TEST(Text, TrimLowerDate) {
  EXPECT_EQ(detail::trim(" \t a b\t "), "a b");
  EXPECT_EQ(detail::trim(" \t "), "");
  EXPECT_EQ(detail::trim(""), "");
  EXPECT_EQ(detail::trim("a\r"), "a\r") << "only if asked to";
  EXPECT_EQ(detail::trim("a\r", " \r"), "a");
  for (int i = 0; i < 256; ++i) {
    const auto c = static_cast<char>(i);
    EXPECT_EQ(detail::ascii_lower(c), c >= 'A' && c <= 'Z' ? static_cast<char>(c + 32) : c);
  }
  std::array<char, detail::kHttpDateSize + 1> d{};
  ASSERT_TRUE(detail::put_http_date(d.data(), 784111777));
  EXPECT_STREQ(d.data(), "Sun, 06 Nov 1994 08:49:37 GMT");
  EXPECT_FALSE(detail::put_http_date(d.data(), std::time_t{1} << 40)) << "a year with five digits";
}

TEST(Text, SettingsWithLinesOfWindows) {
  config::ConfigManager cm;
  ASSERT_TRUE(cm.load_text("a = 1\r\n# no\r\n\r\nb=two words \r\n"));
  EXPECT_EQ(cm.get<std::string>("a").value_or("?"), "1");
  EXPECT_EQ(cm.get<std::string>("b").value_or("?"), "two words");
}

TEST(GrowingPause, DoublesLikeALoop) {
  for (const int64_t first : {-5, 0, 1, 3, 100, 30000})
    for (const int64_t longest : {0, 1, 7, 100, 30000}) {
      int64_t plain = std::clamp<int64_t>(first, 0, longest);
      for (int times = 0; times < 80; ++times) {
        EXPECT_EQ(detail::doubled(std::chrono::milliseconds(first), times, std::chrono::milliseconds(longest)).count(), plain);
        plain = std::min(plain * 2, longest);
      }
    }
  constexpr auto kMost = std::chrono::nanoseconds::max();
  EXPECT_EQ(detail::doubled(kMost, 1, kMost), kMost);
  EXPECT_EQ(detail::doubled(1ns, 61, kMost).count(), int64_t{1} << 61);
}

TEST(GrowingPause, BetweenHalfAndWhole) {
  detail::GrowingPause p(10ms, 100ms);
  for (int round = 0; round < 200; ++round) {
    for (const auto whole : {10ms, 20ms, 40ms, 80ms, 100ms, 100ms}) {
      const auto n = p.next();
      EXPECT_GE(n, whole / 2);
      EXPECT_LE(n, whole);
    }
    p.reset();
  }
  detail::GrowingPause none(-1ms, -1ms);
  EXPECT_EQ(none.next(), 0ns);
  detail::GrowingPause odd(10ms, 1ms); // the first one counts
  EXPECT_GE(odd.next(), 5ms);
  detail::GrowingPause huge(std::chrono::nanoseconds::max(), std::chrono::nanoseconds::max());
  for (int i = 0; i < 100; ++i) {
    const auto n = huge.next();
    EXPECT_GE(n, 30min);
    EXPECT_LE(n, 1h);
  }
}

TEST(SharedMemory, WhichRingsFit) {
  using shm::detail::ring_fits;
  EXPECT_TRUE(ring_fits(8, 2, 64, 256, 256 + 8 * 64));
  EXPECT_FALSE(ring_fits(8, 2, 64, 256, 255 + 8 * 64)) << "one byte short";
  EXPECT_FALSE(ring_fits(6, 2, 64, 256, 1 << 20)) << "no power of two";
  EXPECT_FALSE(ring_fits(1, 2, 64, 256, 1 << 20));
  EXPECT_FALSE(ring_fits(0, 0, 64, 256, 1 << 20));
  EXPECT_FALSE(ring_fits(8, 2, 64, 256, 100)) << "not even the beginning";
  EXPECT_FALSE(ring_fits(uint64_t{1} << 63, 2, 64, 256, SIZE_MAX)) << "the product would overflow";
}

TEST(SharedMemory, WithoutAName) {
  detail::Fd fd;
  auto a = shm::SHMSegment::create_unnamed(10000, fd);
  ASSERT_TRUE(a);
  auto b = shm::SHMSegment::map(fd.get(), 10000);
  ASSERT_TRUE(b);
  EXPECT_NE(::fcntl(fd.get(), F_GETFD) & FD_CLOEXEC, 0);
  fd = detail::Fd(); // the memory stays
  std::memcpy(static_cast<char *>(a->base()) + 9990, "hello", 6);
  EXPECT_STREQ(static_cast<const char *>(b->base()) + 9990, "hello");
  a->touch(a->size());
  EXPECT_FALSE(shm::SHMSegment::map(-1, 10000));
}

} // namespace
