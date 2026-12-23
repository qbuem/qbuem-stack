// ReadBuf, WriteBuf, IOVec and the slices: what io_buf_test and io_buffers_test leave out.

#include <gtest/gtest.h>

#include <qbuem/io/io_slice.hpp>
#include <qbuem/io/iovec.hpp>
#include <qbuem/io/read_buf.hpp>
#include <qbuem/io/scattered_span.hpp>
#include <qbuem/io/write_buf.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>

using namespace qbuem;

// ─── ReadBuf additional edge cases ────────────────────────────────────────────

TEST(ReadBufExtraTest, CompactIsNoOpWhenReadPosZero) {
  ReadBuf<16> buf;
  std::memcpy(buf.write_head(), "abcd", 4);
  buf.commit(4);
  // read_pos still 0 -> compact() is a no-op, data untouched.
  buf.compact();
  EXPECT_EQ(buf.size(), 4u);
  EXPECT_EQ(buf.read_pos, 0u);
  EXPECT_EQ(buf.write_pos, 4u);
  auto v = buf.readable();
  EXPECT_EQ(std::memcmp(v.data(), "abcd", 4), 0);
}

TEST(ReadBufExtraTest, CompactReclaimsAfterPartialConsume) {
  ReadBuf<8> buf;
  std::memcpy(buf.write_head(), "12345678", 8);
  buf.commit(8);
  EXPECT_TRUE(buf.full());
  buf.consume(5);                 // 3 bytes remain: "678"
  EXPECT_EQ(buf.size(), 3u);
  buf.compact();                  // move "678" to the front
  EXPECT_EQ(buf.read_pos, 0u);
  EXPECT_EQ(buf.write_pos, 3u);
  EXPECT_EQ(buf.writable_size(), 5u);
  auto v = buf.readable();
  EXPECT_EQ(std::memcmp(v.data(), "678", 3), 0);
}

TEST(ReadBufExtraTest, FullConsumeThenEmpty) {
  ReadBuf<4> buf;
  std::memcpy(buf.write_head(), "wxyz", 4);
  buf.commit(4);
  buf.consume(4);
  EXPECT_TRUE(buf.empty());
  EXPECT_EQ(buf.size(), 0u);
  // readable() now spans zero bytes from read_pos == write_pos.
  EXPECT_EQ(buf.readable().size(), 0u);
}

TEST(ReadBufExtraTest, WriteHeadAdvancesWithWritePos) {
  ReadBuf<32> buf;
  std::byte* base = buf.write_head();
  buf.commit(10);
  EXPECT_EQ(buf.write_head(), base + 10);
  EXPECT_EQ(buf.writable_size(), 22u);
}

// ─── WriteBuf additional edge cases ───────────────────────────────────────────

TEST(WriteBufExtraTest, AppendRawPointerThenIovecPointsAtSame) {
  WriteBuf wb(64);
  const char* msg = "hello-raw";
  wb.append(static_cast<const void*>(msg), 9);
  EXPECT_EQ(wb.size(), 9u);
  auto iov = wb.as_iovec();
  ASSERT_EQ(iov.count, 1u);
  EXPECT_EQ(iov.vecs[0].iov_len, 9u);
  EXPECT_EQ(std::memcmp(iov.vecs[0].iov_base, msg, 9), 0);
}

TEST(WriteBufExtraTest, ClearKeepsBufferReusable) {
  WriteBuf wb;
  wb.append(std::string_view{"first"});
  EXPECT_FALSE(wb.empty());
  wb.clear();
  EXPECT_TRUE(wb.empty());
  EXPECT_EQ(wb.size(), 0u);
  EXPECT_TRUE(wb.as_iovec().empty());
  // Reusable after clear.
  wb.append(std::string_view{"second-longer"});
  EXPECT_EQ(wb.size(), 13u);
}

TEST(WriteBufExtraTest, MixedAppendOverloadsConcatenate) {
  WriteBuf wb;
  std::array<uint8_t, 3> bytes{{0xAA, 0xBB, 0xCC}};
  wb.append(BufferView{bytes.data(), bytes.size()});
  wb.append(std::string_view{"X"});
  const char raw[2] = {'Y', 'Z'};
  wb.append(static_cast<const void*>(raw), 2);
  EXPECT_EQ(wb.size(), 6u);
  auto iov = wb.as_iovec();
  ASSERT_EQ(iov.count, 1u);
  const auto* p = static_cast<const uint8_t*>(iov.vecs[0].iov_base);
  EXPECT_EQ(p[0], 0xAA);
  EXPECT_EQ(p[3], static_cast<uint8_t>('X'));
  EXPECT_EQ(p[5], static_cast<uint8_t>('Z'));
}

// ─── IOVec additional edge cases ──────────────────────────────────────────────

TEST(IOVecExtraTest, TotalBytesIsZeroAfterClear) {
  IOVec<4> vec;
  int a = 0, b = 0;
  vec.push(&a, sizeof(a));
  vec.push(&b, sizeof(b));
  EXPECT_EQ(vec.total_bytes(), 2 * sizeof(int));
  vec.clear();
  EXPECT_TRUE(vec.empty());
  EXPECT_EQ(vec.total_bytes(), 0u);
  EXPECT_FALSE(vec.full());
}

TEST(IOVecExtraTest, AsConstSpanMatchesCount) {
  IOVec<3> vec;
  char x = 'x';
  vec.push(&x, 1);
  auto cspan = vec.as_const_span();
  EXPECT_EQ(cspan.size(), 1u);
  EXPECT_EQ(cspan[0].iov_len, 1u);
  EXPECT_EQ(cspan[0].iov_base, &x);
}

TEST(IOVecExtraTest, AsScatteredReflectsEntries) {
  IOVec<2> vec;
  const char h[] = "HEAD";
  const char b[] = "BODY!!";
  vec.push(h, 4);
  vec.push(b, 6);
  auto scatter = vec.as_scattered();
  EXPECT_EQ(scatter.size(), 2u);
  EXPECT_EQ(scatter.iov_count(), 2);
  EXPECT_EQ(scatter.total_bytes(), 10u);
  EXPECT_EQ(scatter.front().size(), 4u);
  EXPECT_EQ(scatter.back().size(), 6u);
}

// ─── IOSlice / MutableIOSlice additional edge cases ───────────────────────────

TEST(IOSliceExtraTest, EmptySliceConvertsCleanly) {
  IOSlice s{nullptr, 0};
  auto bv = s.to_buffer_view();
  EXPECT_EQ(bv.size(), 0u);
  auto iov = s.to_iovec();
  EXPECT_EQ(iov.iov_len, 0u);
}

TEST(IOSliceExtraTest, MutableSliceWriteThenReadThroughView) {
  std::array<std::byte, 8> storage{};
  MutableIOSlice ms{storage.data(), storage.size()};
  auto wv = ms.to_buffer_view();    // span<uint8_t>
  ASSERT_EQ(wv.size(), 8u);
  wv[0] = 0x42;
  wv[7] = 0x99;
  // Read back through a const slice over the same storage.
  IOSlice cs = ms.as_const();
  auto rv = cs.to_buffer_view();
  EXPECT_EQ(rv[0], 0x42);
  EXPECT_EQ(rv[7], 0x99);
}

TEST(IOSliceExtraTest, IovecBaseRoundTripsToOriginalPointer) {
  std::array<std::byte, 4> storage{};
  MutableIOSlice ms{storage.data(), storage.size()};
  iovec iv = ms.to_iovec();
  EXPECT_EQ(iv.iov_base, storage.data());
  EXPECT_EQ(iv.iov_len, 4u);
}
